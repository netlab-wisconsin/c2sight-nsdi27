#!/usr/bin/env python3
"""Reduce a hitme_s1_batch run into the 2x2 bw-lat panel and a summary.

Design spec (methodology authority, Chinese):
doc/specs/2026-08-28-hitme-bwlat-s1-batch-ds.zh.md.  Results doc:
doc/opened_issues/hitme_bwlat_s1_batch/README.md.

WHAT THE TWO PANEL COLUMNS ARE, AND WHY THEY ARE NOT ONE AXIS.  ds section 1
forbids putting `alloc` and `lookup` on a shared x: they are different
transactions counted by different counters.  The ALLOC column's x is
`surviving_alloc_mops` -- the attempt rate scaled by the fraction of entries
the immediately following drain still finds -- and it is admitted only where
`G_ALLOC_SURVIVAL` passed.  The LOOKUP column's x is `lookup_hit_mops`, the
home CHA's net HITME_HIT rate.

y is always `delta_latency_ns`: the loaded probe latency minus the
interpolation of its own two bracketing solo windows, computed inside one
path.  The two paths' estimators are different instruments (a host TSC bracket
and the FPGA's own 400 MHz counter), so an absolute latency from one panel row
may never be compared with the other's.

Latency is summarised as MEDIAN with a p25/p75 band, never mean +- sd: the host
TSC bracket has a heavy tail and one interrupt inside one bracket moves a mean
by more than the effect under measurement.

    python3 reduce_hs.py --run log/hitme_bwlat_s1_batch/<run_id>
    python3 reduce_hs.py --selftest
"""

import argparse
import collections
import csv
import math
import os
import sys

SCHEMA_NCOL = 64


def load(path):
    """Rows of result.csv as dicts, with the column count checked."""
    with open(path, newline="") as f:
        head = f.readline().rstrip("\n")
        n = head.count(",") + 1
        if n != SCHEMA_NCOL:
            raise SystemExit(
                "result.csv has %d columns, the frozen schema has %d -- refusing "
                "to guess which column is which" % (n, SCHEMA_NCOL))
        f.seek(0)
        return list(csv.DictReader(f))


def fnum(row, key, default=float("nan")):
    try:
        return float(row[key])
    except (KeyError, TypeError, ValueError):
        return default


def median(v):
    if not v:
        return float("nan")
    s = sorted(v)
    n = len(s)
    return s[n // 2] if n % 2 else 0.5 * (s[n // 2 - 1] + s[n // 2])


def quantile(v, q):
    if not v:
        return float("nan")
    s = sorted(v)
    i = min(len(s) - 1, max(0, int(q * len(s))))
    return s[i]


def two_means(values, iters=40):
    """A 1-D two-cluster split, returned as the boundary between them.

    THE PROBE LATENCY ON THIS RIG IS BIMODAL AND THE MODE LATCHES FOR A WHOLE
    WINDOW.  Measured 2026-08-28 over 5,760 IntraC samples: 54% land in a
    160-200 ns cluster and 45% in a 280-340 ns one, with essentially nothing
    between, and a given window sits entirely in one of them.  A cell whose
    loaded window latched low and whose solo window latched high reports a
    `delta_latency` of about -140 ns that is a property of the machine's mode,
    not of the load.  So the reducer finds the boundary from the data and
    treats the mode as a label, rather than averaging across it.

    Returns None when the values do not separate -- a single cluster, or too
    few points to tell.
    """
    v = sorted(x for x in values if not math.isnan(x))
    if len(v) < 8:
        return None
    lo, hi = v[0], v[-1]
    if hi - lo < 1e-9:
        return None
    a, b = lo + 0.25 * (hi - lo), lo + 0.75 * (hi - lo)
    for _ in range(iters):
        ga = [x for x in v if abs(x - a) <= abs(x - b)]
        gb = [x for x in v if abs(x - a) > abs(x - b)]
        if not ga or not gb:
            return None
        a, b = sum(ga) / len(ga), sum(gb) / len(gb)
    if b - a < 0.20 * max(abs(a), 1.0):     # one cluster wearing two hats
        return None
    return 0.5 * (a + b)


def x_of(row):
    """The x this row belongs on, per its action.  NaN when the row carries no
    admitted x (an ALLOC row whose survival gate failed has none)."""
    if row["pressure_action"].startswith("alloc"):
        return fnum(row, "surviving_alloc_mops")
    return fnum(row, "lookup_hit_mops")


def window_medians(rows):
    """One latency per (cell_id, win): the window's own median.  The mode
    boundary is found on THESE and not on raw samples, because a handful of
    interrupted samples in the tail would otherwise drag a 2-means split up to
    a boundary no real cluster is near (measured: 2442 ns on data whose two
    clusters sit at 180 and 330 ns)."""
    by = collections.defaultdict(list)
    for r in rows:
        if r["probe_sample"] == "-1":
            continue
        v = fnum(r, "loaded_latency_ns")
        if not math.isnan(v):
            by[(r["probe_path"], r["cell_id"], r["win"])].append(v)
    out = collections.defaultdict(list)
    for k, v in by.items():
        out[k[0]].append(median(v))
    return out


def reduce_rows(rows, admitted_only=True, mode_split=None):
    """(action, path, rel, rate, position) -> dict of the reduced cell.

    @mode_split maps a probe_path to the latency boundary two_means() found.
    When one is given the cell also reports `dlat_fast`: the loaded minus solo
    difference computed on the FAST-MODE SAMPLES ONLY.

    WHY A MODE-MATCHED DELTA. The S1-local ownership write on this rig has two
    latency modes -- measured 2026-08-28 at about 180 ns and about 340 ns, with
    roughly 77% of samples in the fast one and the split unchanged by sample
    spacing over 0 to 30 microseconds. The proportion varies from window to
    window, so a plain (loaded median - solo median) can be +/-120 ns of mode
    mix and nothing else. Comparing within one mode removes that; it does not
    explain the modes, and the mix itself is reported alongside so a reader can
    see when a cell is dominated by one.
    """
    solo = collections.defaultdict(list)
    for r in rows:
        if r["win"] in ("solo_before", "solo_after") and r["probe_sample"] != "-1":
            key = (r["pressure_action"], r["probe_path"], r["cha_rel"],
                   r["rate_level"], r["probe_position"])
            v = fnum(r, "loaded_latency_ns")
            if not math.isnan(v):
                solo[key].append(v)

    cells = {}
    for r in rows:
        if r["win"] != "loaded":
            continue
        if admitted_only and r["admitted"] != "1":
            continue
        if r["probe_sample"] == "-1":          # a cell-level row, no latency
            continue
        key = (r["pressure_action"], r["probe_path"], r["cha_rel"],
               r["rate_level"], r["probe_position"])
        c = cells.setdefault(key, {"dlat": [], "x": [], "n": 0,
                                   "lat": [], "hi": 0, "lo": 0})
        d = fnum(r, "delta_latency_ns")
        if not math.isnan(d):
            c["dlat"].append(d)
        lat = fnum(r, "loaded_latency_ns")
        if not math.isnan(lat):
            c["lat"].append(lat)
            thr = (mode_split or {}).get(r["probe_path"])
            if thr is not None:
                if lat >= thr:
                    c["hi"] += 1
                else:
                    c["lo"] += 1
        xv = x_of(r)
        if not math.isnan(xv):
            c["x"].append(xv)
        c["n"] += 1
    out = {}
    for k, c in cells.items():
        tot = c["hi"] + c["lo"]
        thr = (mode_split or {}).get(k[1])
        dfast = float("nan")
        fp25 = fp75 = float("nan")
        if thr is not None:
            lf = [v for v in c["lat"] if v < thr]
            sf = [v for v in solo.get(k, []) if v < thr]
            if len(lf) >= 4 and len(sf) >= 4:
                base = median(sf)
                dfast = median(lf) - base
                # the band must describe what is PLOTTED: the spread of the
                # fast-mode loaded samples about the same baseline, not the
                # all-sample spread, which is dominated by the mode mix the
                # mode-matched statistic exists to remove
                fp25 = quantile(lf, 0.25) - base
                fp75 = quantile(lf, 0.75) - base
        out[k] = {
            "x": median(c["x"]),
            "dlat_med": median(c["dlat"]),
            "dlat_p25": quantile(c["dlat"], 0.25),
            "dlat_p75": quantile(c["dlat"], 0.75),
            "lat_med": median(c["lat"]),
            "hi_frac": (c["hi"] / tot) if tot else float("nan"),
            "dlat_fast": dfast,
            "dlat_fast_p25": fp25,
            "dlat_fast_p75": fp75,
            "n": len(c["dlat"]),
        }
    return out


def summarise(cells, out):
    lines = ["action    path      rel   rate      pos    "
             "x_Mops     lat_med    dlat_med   dlat_fast  p25       p75       "
             "hi_frac  n"]
    for k in sorted(cells):
        c = cells[k]
        lines.append("%-9s %-9s %-5s %-9s %-6s %-10.3f %-10.1f %-10.2f %-10.2f "
                     "%-9.2f %-9.2f %-8.2f %d"
                     % (k[0], k[1], k[2], k[3], k[4],
                        c["x"], c["lat_med"], c["dlat_med"], c["dlat_fast"],
                        c["dlat_p25"], c["dlat_p75"], c["hi_frac"], c["n"]))
    text = "\n".join(lines) + "\n"
    with open(out, "w") as f:
        f.write(text)
    return text


def gate_table(rows, out):
    """Every distinct reject_reason and failed-gate mask, with counts.  A run
    whose admitted rows are thin has to say WHY, or thin coverage reads as a
    result."""
    tally = {}
    for r in rows:
        if r["win"] != "loaded" or r["probe_sample"] == "-1":
            continue
        key = (r["admitted"], r["gate_mask"], r["reject_reason"])
        tally[key] = tally.get(key, 0) + 1
    with open(out, "w") as f:
        f.write("admitted,gate_mask,reject_reason,rows\n")
        for k in sorted(tally, key=lambda k: -tally[k]):
            f.write("%s,%s,%s,%d\n" % (k[0], k[1], k[2], tally[k]))
    return tally


def plot(cells, path):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return None

    fig, axes = plt.subplots(2, 2, figsize=(9.0, 6.4))
    paths = ["IntraC", "IntraCD"]
    actions = ["alloc", "lookup"]
    colors = {"same": "#2166ac", "diff": "#d6604d"}
    for i, pth in enumerate(paths):
        for j, act in enumerate(actions):
            ax = axes[i][j]
            for rel in ("same", "diff"):
                use_fast = lambda c: not math.isnan(c["dlat_fast"])
                pts = [(c["x"],
                        c["dlat_fast"] if use_fast(c) else c["dlat_med"],
                        c["dlat_fast_p25"] if use_fast(c) else c["dlat_p25"],
                        c["dlat_fast_p75"] if use_fast(c) else c["dlat_p75"])
                       for k, c in cells.items()
                       if k[0] == act and k[1] == pth and k[2] == rel
                       # x = -1 is the "no admitted x" sentinel (a parked
                       # ALLOC cell has no drain and therefore no surviving-
                       # allocation rate); it is not a rate of -1 M/s
                       and not math.isnan(c["x"]) and c["x"] >= 0.0]
                pts.sort()
                if not pts:
                    continue
                xs = [p[0] for p in pts]
                ys = [p[1] for p in pts]
                # the band is the loaded-sample IQR, drawn around whichever y
                # is plotted; clamped because the mode-matched y can sit
                # outside the all-sample quartiles 
                lo = [max(0.0, p[1] - p[2]) for p in pts]
                hi = [max(0.0, p[3] - p[1]) for p in pts]
                ax.errorbar(xs, ys, yerr=[lo, hi], marker="o", ms=3.5, lw=1.2,
                            capsize=2, color=colors[rel], label=rel)
            ax.axhline(0.0, color="#888888", lw=0.8, zorder=0)
            ax.set_title("%s / %s" % (pth, act), fontsize=9)
            ax.grid(True, lw=0.4, alpha=0.5)
            if i == 1:
                ax.set_xlabel("surviving alloc (Mops/s)" if act == "alloc"
                              else "HitMe hits (M/s)", fontsize=8)
            if j == 0:
                ax.set_ylabel("added latency (ns)", fontsize=8)
            ax.tick_params(labelsize=7)
            ax.legend(fontsize=7, frameon=False)
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    return path


def selftest():
    """The reducer's own contract: the two actions read DIFFERENT x columns,
    a rejected row never reaches a curve, and a cell-level (drain) row never
    enters the latency distribution."""
    rows = [
        {"win": "loaded", "admitted": "1", "probe_sample": "0",
         "pressure_action": "lookup", "probe_path": "IntraC", "cha_rel": "same",
         "rate_level": "unpaced", "probe_position": "0.5000",
         "lookup_hit_mops": "80", "surviving_alloc_mops": "-1",
         "delta_latency_ns": "10", "gate_mask": "1" * 19, "reject_reason": ""},
        {"win": "loaded", "admitted": "1", "probe_sample": "1",
         "pressure_action": "lookup", "probe_path": "IntraC", "cha_rel": "same",
         "rate_level": "unpaced", "probe_position": "0.5000",
         "lookup_hit_mops": "80", "surviving_alloc_mops": "-1",
         "delta_latency_ns": "30", "gate_mask": "1" * 19, "reject_reason": ""},
        {"win": "loaded", "admitted": "1", "probe_sample": "-1",
         "pressure_action": "lookup", "probe_path": "IntraC", "cha_rel": "same",
         "rate_level": "unpaced", "probe_position": "0.5000",
         "lookup_hit_mops": "80", "surviving_alloc_mops": "-1",
         "delta_latency_ns": "9999", "gate_mask": "1" * 19, "reject_reason": ""},
        {"win": "loaded", "admitted": "0", "probe_sample": "0",
         "pressure_action": "lookup", "probe_path": "IntraC", "cha_rel": "same",
         "rate_level": "unpaced", "probe_position": "0.5000",
         "lookup_hit_mops": "80", "surviving_alloc_mops": "-1",
         "delta_latency_ns": "5000", "gate_mask": "0" + "1" * 18,
         "reject_reason": "loaded_failed"},
        {"win": "loaded", "admitted": "1", "probe_sample": "0",
         "pressure_action": "alloc", "probe_path": "IntraC", "cha_rel": "diff",
         "rate_level": "unpaced", "probe_position": "0.5000",
         "lookup_hit_mops": "1", "surviving_alloc_mops": "42",
         "delta_latency_ns": "7", "gate_mask": "1" * 19, "reject_reason": ""},
    ]
    cells = reduce_rows(rows)
    k_lookup = ("lookup", "IntraC", "same", "unpaced", "0.5000")
    k_alloc = ("alloc", "IntraC", "diff", "unpaced", "0.5000")
    assert cells[k_lookup]["n"] == 2, cells[k_lookup]
    assert cells[k_lookup]["dlat_med"] == 20.0, cells[k_lookup]
    assert cells[k_lookup]["x"] == 80.0, cells[k_lookup]
    assert cells[k_alloc]["x"] == 42.0, cells[k_alloc]
    assert len(cells) == 2, cells
    both = reduce_rows(rows, admitted_only=False)
    assert both[k_lookup]["n"] == 3, both[k_lookup]
    print("reduce_hs selftest: PASS")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", help="log/hitme_bwlat_s1_batch/<run_id>")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        selftest()
        return 0
    if not a.run:
        ap.error("--run or --selftest")

    rows = load(os.path.join(a.run, "result.csv"))
    ana = os.path.join(a.run, "analysis")
    os.makedirs(ana, exist_ok=True)

    split = {}
    wm = window_medians(rows)
    for pth in sorted(wm):
        b = two_means(wm[pth])
        if b is not None:
            split[pth] = b
            print("%s: latency is bimodal, boundary at %.0f ns" % (pth, b))
        else:
            print("%s: latency does not split into two modes" % pth)
    cells = reduce_rows(rows, mode_split=split)
    text = summarise(cells, os.path.join(ana, "summary.txt"))
    tally = gate_table(rows, os.path.join(ana, "gates.csv"))
    fig = plot(cells, os.path.join(ana, "bwlat_panel.png"))

    print(text)
    print("gate tally (admitted, mask, reason, rows):")
    for k in sorted(tally, key=lambda kk: -tally[kk])[:10]:
        print("  admitted=%s mask=%s reason=%-20s rows=%d" % (k[0], k[1], k[2], tally[k]))
    print("wrote %s" % ana + (" (+ %s)" % fig if fig else " (no matplotlib)"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
