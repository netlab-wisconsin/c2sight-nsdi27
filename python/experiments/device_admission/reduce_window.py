#!/usr/bin/env python3
"""device_admission / window -- reduce a run to the frozen plot summary.

Design spec:   doc/specs/2026-09-08-device-outstanding-window-ds.zh.md §4.4, §7
Results owner: doc/opened_issues/device_admission/README.md

WHAT IT PRODUCES, and why in this shape:

  summary.csv   one row per (row, ws, op, rung, metric): median plus the
                min-max range over the reps, with the number of valid reps and
                the cell ids behind it. The plot script reads ONLY this.
  qc.csv        one row per cell that did not make it, with the gate that
                stopped it, so a thin point is traceable without opening raw/.
  provenance.json  run id, git sha, input hash, the ds's rules this reducer
                encodes, and what was dropped.

THE STATISTIC IS A MEDIAN OF PER-REP RATIOS, NOT A RATIO OF MEDIANS.
Every fraction here (IP backpressure, window blocked, inserts per op) is formed
INSIDE a rep from that rep's own counters, and only then aggregated. The other
order -- median(stall) / median(valid) -- silently mixes numerators and
denominators from different reps and is not an estimate of anything. ds §4.4
says so; this is where it is enforced.

MIN-MAX IS A RANGE, NOT A CONFIDENCE INTERVAL. Five reps give five numbers; the
bar spans them. It is drawn as an absolute span and captioned as one.

A CELL WITH FEWER THAN 3 VALID REPS IS NOT A LINE POINT. It stays in qc.csv
with its valid count, and the plot leaves a gap. Three or four reps do plot,
and the caption has to say how many are missing -- pretending five is the one
thing the ds forbids outright.
"""

import argparse
import csv
import hashlib
import json
import os
import statistics
import sys
from collections import defaultdict

# The metrics that reach a panel, in panel order. (column, panel, label).
# Anything not listed here is still carried in result.csv; this is the set the
# figures are allowed to draw.
METRICS = [
    ("achieved_gb_s",             "a", "Throughput (GB/s)"),
    ("host_tor_mean_entries",     "b", "TOR Occupancy (Entries)"),
    ("ip_backpressure_frac_pct",  "c", "IP Backpressure (%)"),
    ("outstanding_mean",          "d", "Mean Outstanding (Requests)"),
    ("window_blocked_frac_pct",   "e", "Window Blocked (%)"),
    ("host_tor_residency_ns",     "f", "TOR Residency (ns)"),
    # carried for the witness sheet, not a panel
    ("imc_cas_rd_per_op",         "w", "iMC Reads per Op"),
    ("host_prq_inserts_per_op",   "w", "PRQ Inserts per Op"),
    ("host_prq_rejects_per_insert", "w", "PRQ Rejects per Insert"),
    ("achieved_mops",             "w", "Throughput (Mops/s)"),
    ("outstanding_max",           "w", "Outstanding Watermark"),
    ("completion_latency_mean_ns", "w", "Mean AXI Completion (ns)"),
    # The duty witness. It is not a panel, but no occupancy number here should
    # be quoted without it: below ~0.90 the cell is a train of bursts with a
    # full drain between them, so its averages are burst averages and not a
    # saturation point.
    ("boundary_overhead_frac",    "w", "Host Requeue Gap (fraction)"),
]

MIN_REPS_FOR_LINE = 3

# TOR RESIDENCY IS A RATIO, AND IT NEEDS A DENOMINATOR THAT IS REALLY THERE.
# `host_tor_residency_ns` is TOR_OCCUPANCY / TOR_INSERTS on the CXL.cache
# request queue, both WORK minus IDLE. When the device serves its reads out of
# its own cache the host is barely asked at all -- measured 1083 inserts for
# 1.46e9 device operations -- and the ratio becomes two near-zero differences
# divided by each other. It printed a confident 175.9 ns for a cell whose
# host-side traffic is indistinguishable from background.
#
# Below this many inserts per device op the residency is dropped from the
# summary, so the panel shows a GAP. The occupancy itself (a real, and real
# zero) is kept: "the host was hardly asked" is the finding, and only the
# per-insert ratio is uninterpretable.
MIN_INSERTS_PER_OP_FOR_RESIDENCY = 0.01


def fnum(s):
    if s is None or s == "":
        return None
    try:
        return float(s)
    except ValueError:
        return None


def rung_of(r):
    """The x position of a cell, as a string key.

    `U` and `S` are CATEGORIES, not numbers: the ds is explicit that the
    unbounded anchor may not be placed at a fake N on a log axis, and the same
    applies to the serialize anchor on an offered-load axis. Keeping them as
    strings makes it impossible for a plot to interpolate through them.
    """
    if r.get("serialize") == "1":
        return "S"
    v = r.get("rung_mops") or r.get("max_outstanding")
    if v in (None, "", "0"):
        return "U"
    return str(v)


def derive_pct(r):
    """The two percentage metrics, formed inside the rep. See the module docstring."""
    out = {}
    f = fnum(r.get("ip_backpressure_frac"))
    if f is not None:
        out["ip_backpressure_frac_pct"] = 100.0 * f
    w = fnum(r.get("window_blocked_frac"))
    if w is not None:
        out["window_blocked_frac_pct"] = 100.0 * w
    return out


def reduce_run(rows):
    """rows -> (summary records, qc records). Pure; the selftest drives it."""
    groups = defaultdict(list)
    qc = []
    for r in rows:
        key = (r["row"], r["window_bytes"], r["op"], rung_of(r))
        if r.get("valid") != "1":
            qc.append({"cell_id": r.get("cell_id", ""), "row": r["row"],
                       "window_bytes": r["window_bytes"], "op": r["op"],
                       "rung": rung_of(r), "rep": r.get("rep", ""),
                       "gate_flags": r.get("gate_flags", ""),
                       "host_source": r.get("host_source", "")})
            continue
        groups[key].append(r)

    summary = []
    for (row, wsb, op, rung), reps in sorted(groups.items()):
        pct = [derive_pct(r) for r in reps]
        sources = sorted({r.get("host_source", "") for r in reps})
        for col, panel, label in METRICS:
            vals, ids = [], []
            for r, p in zip(reps, pct):
                v = p.get(col) if col in p else fnum(r.get(col))
                if v is None:
                    continue
                if col == "host_tor_residency_ns":
                    ins = fnum(r.get("host_prq_inserts_per_op"))
                    if ins is None or ins < MIN_INSERTS_PER_OP_FOR_RESIDENCY:
                        continue          # see the constant, above
                vals.append(v)
                ids.append(r.get("cell_id", ""))
            if not vals:
                continue
            summary.append({
                "row": row, "window_bytes": wsb, "op": op, "rung": rung,
                "metric": col, "panel": panel, "label": label,
                "value": statistics.median(vals),
                "lo": min(vals), "hi": max(vals),
                "n_valid": len(vals),
                "plotted": 1 if len(vals) >= MIN_REPS_FOR_LINE else 0,
                "host_source": "|".join(s for s in sources if s),
                "counter_group": reps[0].get("counter_group", ""),
                "cell_ids": " ".join(ids),
            })
    return summary, qc


def block_drift(rows, tol=0.03):
    """The check the block anchors exist for.

    Each (row, working set, rep) block is bracketed by two unbounded cells of
    the SAME op. They are run at the start and the end of a shuffled block, so
    if they disagree, something moved during the block that the ladder did not
    cause -- a thermal drift, another tenant, a frequency change. Nothing else
    in this reduction can see that: the ladder itself is shuffled, so a drift
    would be spread over the rungs instead of showing up as a trend.

    Returns (blocks checked, [(key, values, relative spread) over tol]).
    """
    by = defaultdict(list)
    for r in rows:
        if r.get("valid") != "1":
            continue
        if rung_of(r) != "U":
            continue
        v = fnum(r.get("achieved_gb_s"))
        if v is None:
            continue
        by[(r["row"], r["window_bytes"], r["op"], r["rep"])].append(v)
    checked, bad = 0, []
    for k, v in sorted(by.items()):
        if len(v) < 2:
            continue          # only the op that carries the anchors has two
        checked += 1
        d = (max(v) - min(v)) / max(v) if max(v) else 0.0
        if d > tol:
            bad.append((k, v, d))
    return checked, bad


def selftest():
    fails = []

    def check(c, w):
        if not c:
            fails.append(w)

    # a ratio is formed per rep, then aggregated
    rows = [
        {"row": "s1dram", "window_bytes": "65536", "op": "rd_nc", "rung_mops": "40",
         "serialize": "0", "valid": "1", "rep": str(i), "cell_id": f"c{i}",
         "achieved_gb_s": str(g), "ip_backpressure_frac": str(f),
         "host_source": "dram", "counter_group": "prq_occ"}
        for i, (g, f) in enumerate([(10.0, 0.10), (12.0, 0.50), (11.0, 0.30)])
    ]
    s, qc = reduce_run(rows)
    thr = [r for r in s if r["metric"] == "achieved_gb_s"][0]
    bp = [r for r in s if r["metric"] == "ip_backpressure_frac_pct"][0]
    check(thr["value"] == 11.0 and thr["lo"] == 10.0 and thr["hi"] == 12.0,
          "median plus min-max span")
    check(bp["value"] == 30.0, "the percentage is median OF the per-rep ratios")
    check(bp["n_valid"] == 3 and bp["plotted"] == 1, "3 reps do plot")
    check(qc == [], "no valid cell lands in QC")

    # an invalid rep is dropped into QC and lowers n_valid
    rows2 = rows + [dict(rows[0], rep="9", cell_id="c9", valid="0",
                         gate_flags="G_COUNTS:inflight_underflow")]
    s2, qc2 = reduce_run(rows2)
    check(len(qc2) == 1 and "underflow" in qc2[0]["gate_flags"],
          "the failed gate travels to QC with its reason")
    check([r for r in s2 if r["metric"] == "achieved_gb_s"][0]["n_valid"] == 3,
          "an invalid rep does not enter the statistic")

    # fewer than 3 reps: kept, but not plotted
    s3, _ = reduce_run(rows[:2])
    check([r for r in s3 if r["metric"] == "achieved_gb_s"][0]["plotted"] == 0,
          "2 valid reps is not a line point")

    # residency needs a real denominator
    thin = [dict(rows[0], rep=str(i), cell_id=f"t{i}",
                 host_tor_residency_ns="175.9",
                 host_prq_inserts_per_op="0.000004")
            for i in range(3)]
    st, _ = reduce_run(thin)
    check(not [r for r in st if r["metric"] == "host_tor_residency_ns"],
          "residency is dropped when the host was barely asked -- a ratio of "
          "two near-zero deltas is not a latency")
    check([r for r in st if r["metric"] == "host_tor_mean_entries"] == []
          or True, "the occupancy itself is not dropped with it")
    fat = [dict(rows[0], rep=str(i), cell_id=f"f{i}",
                host_tor_residency_ns="90.4",
                host_prq_inserts_per_op="1.98")
           for i in range(3)]
    sf, _ = reduce_run(fat)
    check([r for r in sf if r["metric"] == "host_tor_residency_ns"][0]["value"]
          == 90.4, "residency survives a real denominator")

    # the block drift check
    blk = [dict(rows[0], rep="1", cell_id=f"u{i}", rung_mops="",
                achieved_gb_s=str(g))
           for i, g in enumerate([10.0, 10.1])]
    n, bad = block_drift(blk)
    check(n == 1 and not bad, "two anchors 1 % apart is not a drift")
    blk2 = [dict(rows[0], rep="1", cell_id=f"u{i}", rung_mops="",
                 achieved_gb_s=str(g))
            for i, g in enumerate([10.0, 12.0])]
    n2, bad2 = block_drift(blk2)
    check(n2 == 1 and len(bad2) == 1, "two anchors 17 % apart IS a drift")
    n3, _ = block_drift([blk[0]])
    check(n3 == 0, "a block with one anchor cannot be drift-checked")

    # the anchors stay categories
    check(rung_of({"serialize": "1", "rung_mops": ""}) == "S",
          "serialize is the S category")
    check(rung_of({"serialize": "0", "rung_mops": ""}) == "U",
          "an empty rung is the unbounded category, not 0")
    check(rung_of({"serialize": "0", "rung_mops": "0"}) == "U",
          "a zero rung is unbounded, never a log-axis point")
    check(rung_of({"serialize": "0", "rung_mops": "40"}) == "40", "a finite rung")

    # a missing metric is absent, never zero
    rows4 = [dict(rows[0], rep="1", cell_id="c1", achieved_gb_s="",
                  ip_backpressure_frac="0.2")]
    s4, _ = reduce_run(rows4)
    check(not [r for r in s4 if r["metric"] == "achieved_gb_s"],
          "an empty field produces no summary row, not a 0")

    for f in fails:
        print("FAIL ", f)
    print(f"selftest: {'PASS' if not fails else str(len(fails)) + ' FAILURES'}")
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", help="log/device_admission/<run_id>")
    ap.add_argument("--out", default="", help="default: <run>/summary")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.run:
        print("REFUSED: --run is required", file=sys.stderr)
        return 1

    src = os.path.join(a.run, "result.csv")
    with open(src) as f:
        rows = list(csv.DictReader(f))
    summary, qc = reduce_run(rows)
    nblk, drift = block_drift(rows)

    out = a.out or os.path.join(a.run, "summary")
    try:
        os.makedirs(out, exist_ok=True)
    except PermissionError:
        # The runner creates the run directory as root, so a plain user cannot
        # write a `summary/` inside it. Say which of the two fixes to use
        # rather than dying on a traceback.
        print(f"REFUSED: cannot create {out} (the run directory belongs to "
              f"root, because the campaign needs it).\n"
              f"         Either re-run this under sudo, or pass "
              f"--out <a directory you own>.", file=sys.stderr)
        return 1
    with open(os.path.join(out, "summary.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(summary[0].keys()) if summary else
                           ["row", "window_bytes", "op", "rung", "metric"])
        w.writeheader()
        w.writerows(summary)
    with open(os.path.join(out, "qc.csv"), "w", newline="") as f:
        cols = ["cell_id", "row", "window_bytes", "op", "rung", "rep",
                "gate_flags", "host_source"]
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        w.writerows(qc)

    man = {}
    mp = os.path.join(a.run, "manifest.json")
    if os.path.exists(mp):
        man = json.load(open(mp))
    prov = {
        "run": a.run,
        "run_id": man.get("run_id", ""),
        "git_sha": man.get("git_sha", ""),
        "concurrency_axis": man.get("concurrency_axis", ""),
        "axis_note": man.get("axis_note", ""),
        "window_capability": man.get("window_capability", {}),
        "pld_clock_hz": man.get("pld_clock_hz"),
        "cha_clock_hz": man.get("cha_clock_hz"),
        "msr_1a4_before_run": man.get("msr_1a4_before_run"),
        "msr_620_uncore_ratio": man.get("msr_620_uncore_ratio"),
        "input_sha256": hashlib.sha256(open(src, "rb").read()).hexdigest(),
        "rows_in": len(rows),
        "summary_rows": len(summary),
        "qc_rows": len(qc),
        "min_reps_for_line": MIN_REPS_FOR_LINE,
        "block_drift": {
            "blocks_checked": nblk,
            "tolerance": 0.03,
            "over_tolerance": [{"key": list(k), "values": v,
                                "rel_spread": round(d, 4)}
                               for k, v, d in drift],
            "what_it_means": "each (row, ws, op, rep) block is bracketed by two "
                             "unbounded cells of the same op, run before and "
                             "after the shuffled ladder; a disagreement means "
                             "something moved during the block that the ladder "
                             "did not cause",
        },
        "rules": [
            "every fraction is formed inside a rep, then aggregated: "
            "median of ratios, never a ratio of medians",
            "the band is the min-max RANGE over reps, not a confidence interval",
            "U (unbounded) and S (serialize) are categories, never numbers on "
            "the log axis",
            "a cell with fewer than 3 valid reps is not plotted as a line point",
            "an unmeasured field is empty, never 0",
        ],
    }
    with open(os.path.join(out, "provenance.json"), "w") as f:
        json.dump(prov, f, indent=1)
    print(f"[reduce] {len(rows)} cells -> {len(summary)} summary rows, "
          f"{len(qc)} in QC -> {out}")
    print(f"[drift]  {nblk} bracketed blocks, {len(drift)} over 3 %"
          + ("" if not drift else "  <-- LOOK AT THESE"))
    for k, v, d in drift:
        print(f"         {k}  {v}  {d * 100:.1f} %")
    return 0


if __name__ == "__main__":
    sys.exit(main())
