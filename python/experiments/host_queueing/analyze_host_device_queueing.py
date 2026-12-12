#!/usr/bin/env python3
"""analyze_host_device_queueing - matched-BW summary + the residency-vs-BW plot.

File:        python/experiments/host_queueing/analyze_host_device_queueing.py
Plan:        doc/closed_issues/host_device_queueing_effect_plan.md (sections 4.2, 5.3, 8.3)
Scope:       MILESTONE 1.  The one headline figure:

    x = host threads (1..32)
    y = mean host TOR residency = TOR_OCCUPANCY.IA / TOR_INSERTS.IA
        (WORK minus IDLE net, summed over both sockets, uncore cycles/request)
    series   = 8 curves: the 4 target combos (marker shape: o ^ s x for
        H0-D0, H0-D1, H1-D0, H1-D1) x device off/on (solid blue / dashed orange)

The matched-bandwidth summary pairs every co row with the host_solo row of the
same host_target whose achieved GiB/s is closest (plan section 4.2): the pair
is accepted at 5%, widened to 10% if nothing is within 5% (recorded), and
excluded from the main deltas otherwise.  A co row whose device background did
not cover >= 98% of the foreground window is listed as partial and excluded
from the main conclusions (plan section 5.3).

Usage:
    python3 python/experiments/host_queueing/analyze_host_device_queueing.py \
        --csv log/host_queueing_<ts>/host_device_queueing_raw.csv \
        --manifest log/host_queueing_<ts>/manifest.json \
        --out-dir log/host_queueing_<ts>/analysis
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import sys
import statistics

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "bandwidth"))
from bw_sweep import parse_bw_csv, parse_notes  # noqa: E402

# Dataviz palette (reference instance), categorical slots 1 and 2 - validated
# all-pairs in both modes (validate_palette.js, series cap: 3).
COLOR_OFF = "#2a78d6"   # slot 1 blue  : device off
COLOR_ON  = "#eb6834"   # slot 2 orange: device full issue
INK        = "#0b0b0b"
INK2       = "#52514e"
MUTED      = "#898781"
GRID       = "#e1e0d9"
SURFACE    = "#fcfcfb"

MATCH_TOL = 0.05
MATCH_TOL_WIDE = 0.10
OVERLAP_MIN = 0.98


def cell_notes(r):
    """The wrapper's per-arm keys (arm=, host_target=, ...) ride inside bw_run's
    single `note=` field; bw_run's own keys (err, pm_*, tag) are top-level.
    Merge the two views — wrapper keys win on collision."""
    n = dict(r.get("notes_kv", {}))
    inner = n.get("note", "")
    for k, v in parse_notes(inner).items():
        n[k] = v
    return n


def cell_key(r):
    n = cell_notes(r)
    return (n.get("arm"), n.get("host_target"), n.get("device_target"),
            n.get("threads"), n.get("rep"))


def is_failed(r):
    """A bw_run row deliberately survives a failed stream: err= in the notes is
    the evidence.  Also drop non-positive rates (a failed cell can still emit a
    partial rate)."""
    err = r.get("notes_kv", {}).get("err")
    if err not in (None, "", "0"):
        return True
    mops = r.get("complete_mops")
    return mops is None or mops <= 0


def host_rows(rows):
    """Host-actor rows that carried real PMON and a real stream.  arm in
    {host_solo, co}; excludes the device_solo/device_bg rows."""
    out = []
    for r in rows:
        n = cell_notes(r)
        if n.get("arm") not in ("host_solo", "co"):
            continue
        if is_failed(r):
            continue
        if n.get("pmon_group") not in ("torq", "torq_remote") or n.get("err") == "1":
            continue
        out.append(r)
    return out


def cpi(r):
    """Mean TOR residency in uncore cycles per request (plan section 3.1).
    Socket-summed NET values from the named CSV slots (bw_pmon_map, torq)."""
    occ, ins = r.get("cha_tor_occupancy"), r.get("cha_tor_inserts")
    if occ is None or ins is None or ins <= 0 or occ < 0:
        return None
    return occ / ins


def load_overlap(manifest_path):
    """tag -> overlap_fraction, from the wrapper manifest (the wrapper is the
    only thing that knows the background timestamps)."""
    ov = {}
    try:
        with open(manifest_path) as f:
            man = json.load(f)
    except (OSError, ValueError) as exc:
        print("[analyze] cannot read manifest %s: %s" % (manifest_path, exc))
        return ov
    for a in man.get("arms", []):
        if a.get("arm") == "co" and a.get("tag"):
            ov[a["tag"]] = a.get("overlap", 0.0)
    return ov


def avg(vals):
    """Mean over reps.  Each rep is one 3 s WORK-IDLE aggregate (an occupancy
    ratio, not a latency sample), so the heavy-tail argument for medians does
    not apply the way it does to per-op latency bars; 16 reps per cell."""
    return None if not vals else statistics.fmean(vals)


# Per-row metric extractors.  tor_ia_cpi comes from the named CSV slots
# (bw_pmon_map, torq group); tor_rrq_cpi from the per-slot notes (torq_remote
# group); the iMC and core metrics are bw_run-derived notes.
NOTE_METRIC_KEYS = {"imc_rpq_cpi": "imc_rpq_cpi",
                    "core_offc_out_avg": "core_offc_out_avg",
                    "core_l1d_pend_avg": "core_l1d_pend_avg",
                    "core_stall_l3m_frac": "core_stall_l3m_frac"}
# The version-2 localization metrics, each emitted as <m>_solo/<m>_corun/
# <m>_delta_pct columns in the summary CSV.  tor_rrq_cpi only exists in the
# torq_remote pass's rows; the others only in the torq+imc+core pass.
V2_METRICS = ["imc_rpq_cpi", "core_offc_out_avg", "core_l1d_pend_avg",
              "core_stall_l3m_frac", "tor_rrq_cpi"]


def metric_of(r, key):
    if key == "tor_ia_cpi":
        return cpi(r)
    if key == "tor_rrq_cpi":
        n = r.get("notes_kv", {})
        try:
            occ, ins = float(n.get("pm_TOR_OCCUPANCY.RRQ")), \
                       float(n.get("pm_TOR_INSERTS.RRQ"))
        except (TypeError, ValueError):
            return None
        return occ / ins if ins > 0 and occ >= 0 else None
    v = r.get("notes_kv", {}).get(NOTE_METRIC_KEYS.get(key, ""))
    if v in (None, ""):
        return None
    try:
        return float(v)
    except ValueError:
        return None


def summarize(rows, overlap, out_dir):
    """The matched-BW comparison, one row per co row (plan section 4.2)."""
    solo = [r for r in rows if cell_notes(r).get("arm") == "host_solo"]
    co   = [r for r in rows if cell_notes(r).get("arm") == "co"]
    by_host = {}
    for r in solo:
        by_host.setdefault(cell_notes(r).get("host_target"), []).append(r)

    header = ["host_target", "device_target", "threads", "rep",
              "solo_host_gibs", "corun_host_gibs", "bw_delta_pct",
              "tor_ia_cpi_solo", "tor_ia_cpi_corun", "tor_ia_cpi_delta_pct",
              "imc_rpq_cpi_solo", "imc_rpq_cpi_corun", "imc_rpq_cpi_delta_pct",
              "core_offc_out_avg_solo", "core_offc_out_avg_corun",
              "core_offc_out_avg_delta_pct",
              "core_l1d_pend_avg_solo", "core_l1d_pend_avg_corun",
              "core_l1d_pend_avg_delta_pct",
              "core_stall_l3m_frac_solo", "core_stall_l3m_frac_corun",
              "core_stall_l3m_frac_delta_pct",
              "tor_io_ins_corun", "tor_io_cpi_corun",
              "overlap_fraction", "match_ok", "tolerance_used"]
    out = []
    partial, unmatched = [], []
    for r in co:
        n = cell_notes(r)
        h, d, t = n.get("host_target"), n.get("device_target"), n.get("threads")
        tag = n.get("tag", "")
        ov = overlap.get(tag, 1.0)
        bw_co = r.get("equiv_gibs")
        c_co = cpi(r)
        pool = by_host.get(h, [])
        row = {"host_target": h, "device_target": d, "threads": t,
               "rep": n.get("rep"), "corun_host_gibs": bw_co,
               "tor_ia_cpi_corun": c_co,
               "tor_io_ins_corun": r.get("notes_kv", {}).get(
                   "pm_TOR_INSERTS.PRQ_NON_IOSF"),
               "overlap_fraction": ov}
        for m in V2_METRICS:
            row[m + "_corun"] = metric_of(r, m)
        if ov < OVERLAP_MIN:
            partial.append(row)
            row.update({"match_ok": 0, "tolerance_used": ""})
            out.append(row)
            continue
        if not pool or bw_co is None:
            unmatched.append(row)
            row.update({"match_ok": 0, "tolerance_used": ""})
            out.append(row)
            continue
        best = min(pool, key=lambda s: abs(s.get("equiv_gibs", 1e18) - bw_co))
        bw_s = best.get("equiv_gibs")
        rel = abs(bw_s - bw_co) / bw_s if bw_s else float("inf")
        tol, ok = MATCH_TOL, rel <= MATCH_TOL
        if not ok and rel <= MATCH_TOL_WIDE:
            tol, ok = MATCH_TOL_WIDE, True
        if not ok:
            unmatched.append(row)
        row.update({"solo_host_gibs": bw_s,
                    "bw_delta_pct": round(100.0 * (bw_co - bw_s) / bw_s, 2) if bw_s else None,
                    "tor_ia_cpi_solo": cpi(best),
                    "tor_ia_cpi_delta_pct":
                        (round(100.0 * (c_co - cpi(best)) / cpi(best), 2)
                         if c_co is not None and cpi(best) else None),
                    "tor_io_cpi_corun": None,
                    "match_ok": 1 if ok else 0,
                    "tolerance_used": tol if ok else ""})
        for m in V2_METRICS:
            m_s, m_c = metric_of(best, m), metric_of(r, m)
            row[m + "_solo"] = m_s
            row[m + "_delta_pct"] = (
                round(100.0 * (m_c - m_s) / m_s, 2)
                if m_s is not None and m_c is not None and m_s != 0 else None)
        if ok:
            # device residency during the host WORK window: same-window PRQ pair
            io_occ = r.get("notes_kv", {}).get("pm_TOR_OCCUPANCY.IO")
            io_ins = r.get("notes_kv", {}).get("pm_TOR_INSERTS.PRQ_NON_IOSF")
            if io_occ not in (None, "") and io_ins not in (None, ""):
                try:
                    if float(io_ins) > 0:
                        row["tor_io_cpi_corun"] = round(float(io_occ) / float(io_ins), 2)
                except ValueError:
                    pass
        out.append(row)

    with open(os.path.join(out_dir, "host_device_queueing_summary.csv"),
              "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=header, extrasaction="ignore")
        w.writeheader()
        for row in out:
            w.writerow(row)
    return out, partial, unmatched


# One figure, eight series: 4 target combos x device off/on.
# Combo identity is the MARKER SHAPE, device state is color + line style:
#   (dram:0,dram:0) 'o'   (dram:0,dram:1) '^'
#   (dram:1,dram:0) 's'   (dram:1,dram:1) 'x'
#   device off  = solid blue   device on = dashed orange
COMBO_SHAPE = {("dram:0", "dram:0"): "o",
               ("dram:0", "dram:1"): "^",
               ("dram:1", "dram:0"): "s",
               ("dram:1", "dram:1"): "x"}
COMBO_ORDER = [("dram:0", "dram:0"), ("dram:0", "dram:1"),
               ("dram:1", "dram:0"), ("dram:1", "dram:1")]


def plot_metric(rows, overlap, out_dir, key, ylabel, fname, title_line,
                xmode="threads"):
    """One metric, ONE panel, 8 series: the four target combos encoded by
    marker shape (o ^ s x), device off = solid blue, device on = dashed
    orange.  Skips (no file) when no row carries the metric.

    xmode="threads"  -> x = thread count (the controlled variable; the two
                        series at one x sit at DIFFERENT achieved BW - the
                        collapse is the effect, visible as the off/on gap in y
                        plus the report's BW tables).
    xmode="bw"       -> x = host achieved GiB/s (points sort by BW, so a series
                        can fold back where the ladder rolls over past the
                        saturation knee).  Saved as <fname>_bw.png/pdf."""
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.lines import Line2D

    solo = [r for r in rows if cell_notes(r).get("arm") == "host_solo"]
    co   = [r for r in rows if cell_notes(r).get("arm") == "co"]
    by_host = {}
    for r in solo:
        by_host.setdefault(cell_notes(r).get("host_target"), []).append(r)

    def series_points(pool):
        pts = []
        for r in pool:
            m = metric_of(r, key)
            if m is None:
                continue
            if xmode == "bw":
                x = r.get("equiv_gibs")
                if x is None:
                    continue
            else:
                try:
                    x = int(cell_notes(r).get("threads"))
                except (TypeError, ValueError):
                    continue
            pts.append((x, m))
        return pts

    def ladder_means(pool, threads):
        line = []
        for t in threads:
            pts = series_points([r for r in pool
                                 if cell_notes(r).get("threads") == str(t)])
            if pts:
                line.append((avg([p[0] for p in pts]), avg([p[1] for p in pts])))
        return line

    thread_order = [1, 2, 4, 8, 16, 24, 32]

    fig, ax = plt.subplots(figsize=(9, 6.5))
    fig.patch.set_facecolor(SURFACE)
    ax.set_facecolor(SURFACE)
    xword = "achieved bandwidth" if xmode == "bw" else "host threads"
    ax.set_title(
        "%s vs %s\n" % (title_line, xword)
        + "WORK−IDLE net, host socket 1, device hint nc",
        fontsize=10, color=INK)

    handles, labels = [], []
    any_point = False
    for (h, d) in COMBO_ORDER:
        mk = COMBO_SHAPE[(h, d)]
        pool_s = by_host.get(h, [])
        pool_c = [r for r in co
                  if cell_notes(r).get("host_target") == h
                  and cell_notes(r).get("device_target") == d
                  and overlap.get(cell_notes(r).get("tag", ""), 1.0)
                  >= OVERLAP_MIN]
        for pool, state in ((pool_s, "off"), (pool_c, "on")):
            color = COLOR_OFF if state == "off" else COLOR_ON
            lstyle = "-" if state == "off" else "--"
            ln = ladder_means(pool, thread_order)
            if ln:
                any_point = True
                ax.plot([p[0] for p in ln], [p[1] for p in ln],
                        color=color, lw=2, linestyle=lstyle, marker=mk,
                        markersize=5, markerfacecolor=SURFACE,
                        markeredgecolor=color, markeredgewidth=1.5, zorder=4)
            handles.append(Line2D([], [], color=color, lw=2, linestyle=lstyle,
                                  marker=mk, markersize=5,
                                  markerfacecolor=SURFACE,
                                  markeredgecolor=color, markeredgewidth=1.5))
            labels.append("H%s-D%s, device %s"
                          % (h[-1], d[-1], "off" if state == "off" else "on"))

    if not any_point:
        plt.close(fig)
        print("[analyze] %s: no row carries metric '%s' - figure skipped"
              % (fname, key))
        return

    ax.grid(True, which="both", color=GRID, linewidth=0.6)
    ax.tick_params(colors=MUTED, labelsize=9)
    for sp in ax.spines.values():
        sp.set_color(GRID)
    if xmode == "bw":
        ax.set_xlabel("host achieved GiB/s", fontsize=10, color=INK2)
    else:
        ax.set_xticks(thread_order)
        ax.set_xlabel("host threads", fontsize=10, color=INK2)
    ax.set_ylabel(ylabel, fontsize=10, color=INK2)
    ax.legend(handles=handles, labels=labels, loc="best", ncol=2, fontsize=8,
              frameon=True, facecolor=SURFACE, edgecolor=GRID,
              labelcolor=INK, handlelength=1.8, columnspacing=0.9)
    fig.tight_layout(rect=(0, 0, 1, 0.96))
    save_name = fname if xmode == "threads" else fname + "_bw"
    for ext in ("png", "pdf"):
        fig.savefig(os.path.join(out_dir, "%s.%s" % (save_name, ext)), dpi=150)
    plt.close(fig)


def device_sanity(rows):
    """Plan section 8.1: the device-only stream must land in TOR's IO queue,
    and the host-only stream must not."""
    report = []
    for r in rows:
        n = cell_notes(r)
        if n.get("arm") != "device_solo":
            continue
        io_ins = n.get("pm_TOR_INSERTS.PRQ_NON_IOSF")
        ia_ins = n.get("pm_TOR_INSERTS.IA")
        report.append({"device_target": n.get("device_target"),
                       "rep": n.get("rep"), "tor_io_ins": io_ins,
                       "tor_ia_ins": ia_ins,
                       "rate_gibs": r.get("equiv_gibs")})
    return report


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter, description=__doc__)
    ap.add_argument("--csv", required=True)
    ap.add_argument("--manifest", default=None)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--match-tolerance", type=float, default=MATCH_TOL)
    args = ap.parse_args(argv)

    os.makedirs(args.out_dir, exist_ok=True)
    rows = parse_bw_csv(args.csv)
    overlap = load_overlap(args.manifest) if args.manifest else {}

    dropped = [(r.get("case"), r.get("notes_kv", {}).get("err"),
                r.get("complete_mops")) for r in rows if is_failed(r)]
    hrows = host_rows(rows)
    summary, partial, unmatched = summarize(hrows, overlap, args.out_dir)
    sanity = device_sanity(rows)

    def plot_both(key, ylabel, fname, title):
        """Each metric gets BOTH x-axes: threads (the controlled variable) and
        achieved bandwidth (the matched-BW view, may fold back at the knee)."""
        plot_metric(hrows, overlap, args.out_dir, key, ylabel, fname, title,
                    xmode="threads")
        plot_metric(hrows, overlap, args.out_dir, key, ylabel, fname, title,
                    xmode="bw")

    plot_both("tor_ia_cpi",
              "mean TOR residency (uncore cycles/request)",
              "host_tor_residency",
              "Mean host TOR residency (TOR_OCCUPANCY.IA / TOR_INSERTS.IA)")
    plot_both("imc_rpq_cpi",
              "mean RPQ residency (iMC cycles/insert)",
              "imc_rpq_residency",
              "Mean iMC read-pending-queue residency (RPQ occ/ins)")
    plot_both("core_offc_out_avg",
              "outstanding demand reads per core (net/CLK)",
              "core_offc_outstanding",
              "Outstanding offcore demand reads per worker core")
    plot_both("core_l1d_pend_avg",
              "pending L1D misses per core (net/CLK)",
              "core_l1d_pending",
              "Pending L1D misses per worker core")
    plot_both("core_stall_l3m_frac",
              "L3-miss stall cycles / busy cycles (thread-summed)",
              "core_stall_l3m",
              "L3-miss stall fraction on worker cores")
    plot_both("tor_rrq_cpi",
              "mean RRQ residency (uncore cycles/insert)",
              "tor_rrq_residency",
              "Mean home-side RRQ residency (OCC.RRQ / INS.RRQ)")

    def pct(a, b):
        return round(100.0 * (b - a) / a, 1) if a else float("nan")

    lines = [
        "host_device_queueing - milestone 2 summary (TORQ + iMC RPQ/WPQ + core)",
        "metric: mean host TOR residency = TOR_OCCUPANCY.IA / TOR_INSERTS.IA",
        "        (WORK-IDLE net, both sockets, uncore cycles/request)",
    ]
    okrows = [s for s in summary if s.get("match_ok") == 1]

    def matched_table(metric, solo_col, corun_col, head):
        """The per-(H,D,T) matched means for one metric; rows appear only
        where BOTH sides carry a value."""
        tbl = ["", head, "H D  threads  solo GiB/s  co GiB/s  solo  co  d%    n"]
        for (h, d) in [("dram:0", "dram:0"), ("dram:0", "dram:1"),
                       ("dram:1", "dram:0"), ("dram:1", "dram:1")]:
            for t in (1, 2, 4, 8, 16, 24, 32):
                grp = [s for s in okrows
                       if s["host_target"] == h and s["device_target"] == d
                       and s["threads"] == str(t)
                       and s.get(solo_col) is not None
                       and s.get(corun_col) is not None]
                if not grp:
                    continue
                bw_s = avg([s["solo_host_gibs"] for s in grp])
                bw_c = avg([s["corun_host_gibs"] for s in grp])
                cs = avg([s[solo_col] for s in grp])
                cc = avg([s[corun_col] for s in grp])
                tbl.append("%s %s  T%-2d     %7.2f    %7.2f  %6.2f %6.2f  %+5.1f  %2d"
                           % (h[-1], d[-1], t, bw_s, bw_c, cs, cc, pct(cs, cc),
                              len(grp)))
        return tbl

    lines += matched_table("tor_ia_cpi", "tor_ia_cpi_solo", "tor_ia_cpi_corun",
                           "matched-BW deltas, TOR IA residency (cycles/insert):")
    lines += matched_table("imc_rpq_cpi", "imc_rpq_cpi_solo", "imc_rpq_cpi_corun",
                           "matched-BW deltas, iMC RPQ residency (cycles/insert):")
    lines += matched_table("core_offc_out_avg", "core_offc_out_avg_solo",
                           "core_offc_out_avg_corun",
                           "matched-BW deltas, core offcore outstanding (per core):")
    lines += matched_table("core_l1d_pend_avg", "core_l1d_pend_avg_solo",
                           "core_l1d_pend_avg_corun",
                           "matched-BW deltas, core L1D pending (per core):")
    lines += matched_table("core_stall_l3m_frac", "core_stall_l3m_frac_solo",
                           "core_stall_l3m_frac_corun",
                           "matched-BW deltas, core L3-miss stall frac (thread-summed):")
    lines += matched_table("tor_rrq_cpi", "tor_rrq_cpi_solo", "tor_rrq_cpi_corun",
                           "matched-BW deltas, home-side RRQ residency (cycles/insert):")
    # Achieved-BW deltas per cell (mean over reps), INCLUDING the cells whose
    # BW moved so far that no matched pair exists - the collapse itself is the
    # headline for the same-target combos.
    lines += [
        "",
        "achieved host BW per cell (mean over reps; co = host with device):",
        "H D  threads  solo GiB/s  co GiB/s  d%",
    ]
    for (h, d) in [("dram:0", "dram:0"), ("dram:0", "dram:1"),
                   ("dram:1", "dram:0"), ("dram:1", "dram:1")]:
        for t in (1, 2, 4, 8, 16, 24, 32):
            bs = avg([r.get("equiv_gibs") for r in hrows
                      if cell_notes(r).get("arm") == "host_solo"
                      and cell_notes(r).get("host_target") == h
                      and cell_notes(r).get("threads") == str(t)])
            bc = avg([r.get("equiv_gibs") for r in hrows
                      if cell_notes(r).get("arm") == "co"
                      and cell_notes(r).get("host_target") == h
                      and cell_notes(r).get("device_target") == d
                      and cell_notes(r).get("threads") == str(t)
                      and overlap.get(cell_notes(r).get("tag", ""), 1.0)
                      >= OVERLAP_MIN])
            if bs is None and bc is None:
                continue
            lines.append("%s %s  T%-2d     %7.2f    %7.2f  %+5.1f"
                         % (h[-1], d[-1], t, bs or 0.0, bc or 0.0,
                            pct(bs, bc) if bs and bc else float("nan")))
    # Device-side witness per co cell: net IO occupancy (device TOR residency
    # summed over both sockets) and net PRQ insertions.  The insertions net is
    # work-minus-idle, so with the device at full rate in BOTH windows it
    # isolates re-insertions (TOR retries under congestion) rather than the
    # device's op count - do not read it as the device rate.
    lines += [
        "",
        "device-side witness per co cell (mean over reps, work-idle net):",
        "H D  threads  IO_occ_net    PRQ_ins_net",
    ]
    for (h, d) in [("dram:0", "dram:0"), ("dram:0", "dram:1"),
                   ("dram:1", "dram:0"), ("dram:1", "dram:1")]:
        for t in (1, 2, 4, 8, 16, 24, 32):
            pool = [r for r in hrows
                    if cell_notes(r).get("arm") == "co"
                    and cell_notes(r).get("host_target") == h
                    and cell_notes(r).get("device_target") == d
                    and cell_notes(r).get("threads") == str(t)
                    and overlap.get(cell_notes(r).get("tag", ""), 1.0)
                    >= OVERLAP_MIN]
            if not pool:
                continue
            occ = avg([float(r["notes_kv"].get("pm_TOR_OCCUPANCY.IO", 0) or 0)
                       for r in pool])
            ins = avg([float(r["notes_kv"].get("pm_TOR_INSERTS.PRQ_NON_IOSF", 0) or 0)
                       for r in pool])
            lines.append("%s %s  T%-2d  %11.4g  %11.4g"
                         % (h[-1], d[-1], t, occ, ins))
    lines += [
        "",
        "device full-issue sanity (plan 8.1: device_solo must show PRQ inserts",
        "> 0 and host traffic must not land in the device queue):",
    ]
    for s in sanity:
        lines.append("  dev->%s rep%s  TOR_INSERTS.PRQ_NON_IOSF=%s  IA=%s  rate=%.1f GiB/s"
                     % (s["device_target"], s["rep"], s["tor_io_ins"],
                        s["tor_ia_ins"], s["rate_gibs"] or 0.0))
    lines += [
        "",
        "excluded: %d failed cells, %d partial-overlap co rows, %d unmatched-BW rows"
        % (len(dropped), len(partial), len(unmatched)),
    ]
    for p in partial:
        lines.append("  PARTIAL  %s T%s rep%s overlap=%.2f"
                     % (p["host_target"], p["threads"], p["rep"],
                        p["overlap_fraction"]))
    for u in unmatched:
        lines.append("  UNMATCHED %s->%s T%s rep%s (co %.2f GiB/s)"
                     % (u["host_target"], u["device_target"], u["threads"],
                        u["rep"], u.get("corun_host_gibs") or 0.0))
    for c, err, m in dropped:
        lines.append("  FAILED   %-30s err=%s mops=%s" % (c, err, m))
    lines += [
        "",
        "VERSION-2 INSTRUMENTS AND THEIR LIMITS:",
        "- iMC RPQ/WPQ counters are requester-blind: in a co window they see",
        "  host+device together, and only the WORK-IDLE net separates them.  The",
        "  TOR IA/PRQ split is the requester-aware twin; read them together.",
        "- RPQ residency spans allocation -> CAS issue only (uncore guide 2-134);",
        "  it does not include the data-return leg.",
        "- WPQ OCCUPANCY is not opened (the box's 4 counters are full and these",
        "  streams are read-only); imc_wpq_ins is the ~zero witness instead.",
        "- Core counters are summed over the worker cores; core_stall_l3m_frac is",
        "  thread-summed, so it can exceed 1.0 (SMT).",
        "",
        "figures (marker shape = target combo o H0-D0, ^ H0-D1, s H1-D0,",
        "        x H1-D1; solid blue = device off, dashed orange = device on):",
        "  x = host threads (1..32): <name>.png/pdf",
        "  x = host achieved GiB/s:  <name>_bw.png/pdf (may fold back at the knee)",
        "  host_tor_residency.png  y = mean host TOR residency (cycles/insert)",
        "  imc_rpq_residency.png   y = mean iMC RPQ residency (cycles/insert)",
        "  core_offc_outstanding.png  y = outstanding offcore reads per core",
        "  core_l1d_pending.png    y = pending L1D misses per core",
        "  core_stall_l3m.png      y = L3-miss stall frac (thread-summed)",
        "  tor_rrq_residency.png   y = home-side RRQ residency (cycles/insert)",
    ]
    text = "\n".join(lines)
    print("\n" + text)
    with open(os.path.join(args.out_dir, "report.txt"), "w") as f:
        f.write(text + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
