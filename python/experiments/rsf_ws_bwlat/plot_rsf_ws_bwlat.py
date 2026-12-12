#!/usr/bin/env python3
"""Draw the `rsf_ws_bwlat` figures from one or two run directories under `log/`.

Design spec:    doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md section 10.2 (the figure contract)
Execution plan: doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md Task 8
Results owner:  doc/opened_issues/rsf_ws_bwlat/README.md

THIS WRITES INTO THE RUN'S OWN `analysis/`, UNDER `log/`. It never touches
`doc/writing/plots/path2/rsf_ws_lat/`: that directory holds the
PREDECESSOR study's frozen figure (renamed from `a5_remote_hdm_cap`, data of
2026-08-15), and the ds forbids overwriting it until a formal run has been
picked by hand and promoted. Promotion is a separate, human step.

It is written against `paperstyle.py` anyway -- same canvas, same frame, same
grid, same legend shell -- so a promoted run needs no re-styling and the colours
do not change between the quicklook and the paper.

TWO FIGURES, exactly as the ds's figure contract specifies.

  fig_ws     the main 2x2. Columns are read | write; the top row is sweep A's
             sampled latency against working set and the bottom row is sweep
             C's unpaced achieved LINE bandwidth. Four paths per panel, one
             colour per path across all four panels, the preregistered
             16--24 MB band shaded in every panel. Points are the cross-rep
             MEDIAN and the I-bar is the cross-rep IQR -- never mean +/- std,
             which describes a distribution this machine does not produce.

  fig_queue  the offered-load figure, drawn separately rather than as eight
             more lines on the main panel. Read and write in two columns;
             `s0_hdm` at 12 / 20 / 28 MB, x = achieved line bandwidth,
             y = sampled latency; a mechanism row beside it carrying BI/op and
             the IPQ/RRQ residency.

THE PALETTE IS VALIDATED, NOT EYEBALLED (PLOT_STYLE.md sC1 rule 2). It is a NEW set,
not the registered per-requester-path set: those four hues mean `IntraC` /
`InterC` / `InterD` / `InterC/D`, and PLOT_STYLE.md sC1 rule 3 keeps a hue meaning one
thing. Run and result, 2026-08-28:

  node scripts/validate_palette.js "#1a5fa0,#a83a2e,#3d8f5c,#c99418" \
       --mode light --pairs all

  lightness band      PASS   all 4 inside L 0.43-0.77
  chroma floor        PASS   all 4 >= 0.1
  CVD separation      PASS   worst all-pairs #3d8f5c<->#a83a2e dE 8.1 deutan, 9.7 tritan
  normal-vision floor PASS   worst all-pairs #c99418<->#3d8f5c dE 18.8
  contrast vs surface WARN   #c99418 at 2.65 (below 3:1)

  Rejected on the way: "#2f7095,#7d4f9e,#c23b22,#4f8f4a" (blue<->purple dE 1.8
  deutan, and 13.3 normal -- a hard fail), and three attempts to darken the
  amber past the contrast WARN ("#9c7a12", "#8f6f10", plus a darker green),
  every one of which collided the amber with the green instead. The WARN is
  the same one the repo's own registered set carries (`#bd8a20` at 3.00), and
  this set's CVD and normal-vision margins are wider than that set's
  (8.1 vs 8.0, 18.8 vs 16.0). Its obligation -- "visible labels or a table
  view" -- is met three times over: every panel carries a legend, identity is
  carried by colour AND marker AND dash (PLOT_STYLE.md sC1 rule 1), and `result.csv`
  is the table.

ONLY `perf_admitted` ROWS ARE PLOTTED, and a counter-fed panel additionally
drops `counter_blind` rows. ds section 5.4 keeps those two verdicts apart on
purpose: a latency point whose uncore witness drowned in ambient is still a
latency point, but it is not evidence about a queue.
"""

import argparse
import csv
import math
import os
import statistics
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "doc", "writing", "plots"))

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                   # noqa: E402
from matplotlib.lines import Line2D                               # noqa: E402

from paperstyle import (apply_paper_rc, frame_axes, FIG_W_FULL_IN,  # noqa: E402
                        FS_AXIS, GRID, INK, LEGEND_KW_TIGHT)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import reduce as R                                                # noqa: E402

# --- the validated palette, plus the secondary encoding it obliges ---------
STYLE = {
    #  path          colour      marker  dash
    "s0_s0dram": ("#1a5fa0", "o", (None, None)),
    "s0_s1dram": ("#c99418", "s", (3.2, 1.4)),
    "s0_hdm":    ("#a83a2e", "D", (None, None)),   # the treatment
    "s1_hdm":    ("#3d8f5c", "^", (5.0, 1.4, 1.0, 1.4)),
}
ORDER = ["s0_s0dram", "s0_s1dram", "s0_hdm", "s1_hdm"]
BAND_FACE = "#e8e8e8"

QCOL = {12: "#1a5fa0", 20: "#c99418", 28: "#a83a2e"}
QMARK = {12: "o", 20: "s", 28: "D"}


def med_iqr(vals):
    v = sorted(x for x in vals if x is not None and math.isfinite(x))
    if not v:
        return (None, None, None)
    if len(v) < 4:
        return (statistics.median(v), min(v), max(v))
    q = statistics.quantiles(v, n=4, method="inclusive")
    return (statistics.median(v), q[0], q[2])


def curve(rows, path, mode, key, need_counter=False):
    """{ws_mb: (median, q1, q3)} over the admitted repetitions."""
    acc = {}
    for r in rows:
        if r["path_id"] != path or r["mode"] != mode or r["pass_id"] != "primary":
            continue
        if not R.perf_admitted(r["gate_mask"]):
            continue
        if need_counter and (r["counter_blind"] or not R.counter_admitted(r["gate_mask"])):
            continue
        v = r.get(key)
        if v is None:
            continue
        acc.setdefault(int(r["ws_display_mb"]), []).append(v)
    return {k: med_iqr(v) for k, v in sorted(acc.items())}


#: The frozen 13-point ladder, so a LADDER POINT WITH NO ADMITTED CELL can be
#: drawn as a gap rather than interpolated over. That distinction is the whole
#: story in the transition band: `s0_hdm` has no admitted unpaced cell at 16,
#: 18 or 22 MB because the pool SPLITS there (worker_balance up to 35x) and
#: G_TOPOLOGY rejects it. A line drawn straight across those points would show
#: a smooth decline that was never measured.
LADDER = [1, 2, 4, 8, 12, 14, 16, 18, 20, 22, 24, 28, 32]


def draw_paths(ax, rows, mode, key, need_counter=False):
    drawn = 0
    for p in ORDER:
        c = curve(rows, p, mode, key, need_counter)
        if not c:
            continue
        col, mk, dash = STYLE[p]
        # Walk the FULL ladder and insert NaN where nothing was admitted:
        # matplotlib breaks the line at a NaN, so the gap stays a gap.
        span = [w for w in LADDER if min(c) <= w <= max(c)]
        xs = span
        ys = [c[x][0] if x in c else float("nan") for x in xs]
        lo = [c[x][0] - c[x][1] if x in c else 0.0 for x in xs]
        hi = [c[x][2] - c[x][0] if x in c else 0.0 for x in xs]
        ax.errorbar(xs, ys, yerr=[lo, hi], color=col, marker=mk, markersize=3.0,
                    linewidth=1.0, dashes=dash, elinewidth=0.7, capsize=1.6,
                    markeredgewidth=0.0, zorder=3)
        drawn += 1
    return drawn


def band(ax):
    """The preregistered 16--24 MB prior band. It is COPIED from the closed
    issue, not measured here -- the caption must say so."""
    ax.axvspan(R.PRIOR_BAND_MB[0], R.PRIOR_BAND_MB[1], color=BAND_FACE,
               zorder=0, linewidth=0)


def fig_ws(by_op, out_stem):
    """The main 2x2 (ds section 10.2)."""
    apply_paper_rc()
    fig, axes = plt.subplots(2, 2, figsize=(FIG_W_FULL_IN * 2.4, 3.30),
                             sharex=True)
    fig.subplots_adjust(left=0.075, right=0.995, top=0.925, bottom=0.105,
                        wspace=0.20, hspace=0.30)

    # ds section 10.2: if the latency dynamic range exceeds one decade, BOTH
    # latency panels go log together. Never rescale only the treatment.
    lat_vals = [v[0] for op in by_op
                for p in ORDER
                for v in curve(by_op[op], p, "lowrate", "sample_p50_ns").values()
                if v[0]]
    log_lat = bool(lat_vals) and max(lat_vals) / max(min(lat_vals), 1e-9) > 10.0

    for col, op in enumerate(("read", "write")):
        rows = by_op.get(op, [])
        # ds section 3.5 FREEZES the two latency names, and ds 10.2 wants them
        # on the figure. They are 35+ characters, which does not fit a rotated
        # y title on a 1.6 in panel -- so the frozen name is the PANEL TITLE,
        # where it is horizontal and fits, and the y axis carries the unit.
        # The name still appears verbatim; only its position moved.
        for row, (mode, key, ylab, title) in enumerate((
                ("lowrate", "sample_p50_ns", "latency (ns)",
                 "Sampled Serialized Read Latency" if op == "read"
                 else "Sampled Store-Completion Latency"),
                ("unpaced", "achieved_line_gbps", "line BW (GB/s)",
                 f"{op}: unpaced achieved line bandwidth"))):
            ax = axes[row][col]
            band(ax)
            n = draw_paths(ax, rows, mode, key)
            if row == 0 and log_lat:
                ax.set_yscale("log")
            else:
                ax.set_ylim(bottom=0)          # anchor at zero (axis convention)
            ax.set_xlim(0, 33)
            ax.set_xticks([0, 8, 16, 24, 32])
            if row == 1:
                ax.set_xlabel("working set (MB)", fontsize=FS_AXIS)
            ax.set_ylabel(ylab, fontsize=FS_AXIS)
            ax.set_title(title, fontsize=FS_AXIS, color=INK, pad=2.5)
            if not n:
                ax.text(0.5, 0.5, f"no admitted {op} cells", ha="center",
                        va="center", transform=ax.transAxes, fontsize=FS_AXIS,
                        color=GRID, zorder=5)
                ax.set_yticks([])
            frame_axes(ax)

    handles = [Line2D([], [], color=STYLE[p][0], marker=STYLE[p][1],
                      markersize=3.0, linewidth=1.0,
                      dashes=STYLE[p][2], markeredgewidth=0.0,
                      label=R.DISPLAY[p]) for p in ORDER]
    handles.append(plt.Rectangle((0, 0), 1, 1, color=BAND_FACE,
                                 label=f"{R.PRIOR_BAND_MB[0]}-{R.PRIOR_BAND_MB[1]} MB prior band"))
    axes[0][0].legend(handles=handles, loc="upper left", ncol=1,
                      fontsize=5.6, **LEGEND_KW_TIGHT)

    fig.savefig(out_stem + ".pdf")
    fig.savefig(out_stem + ".png", dpi=300)
    plt.close(fig)
    return out_stem + ".png"


def fig_queue(by_op, out_stem):
    """The offered-load figure, drawn apart from the main panel (ds 10.2)."""
    apply_paper_rc()
    fig, axes = plt.subplots(2, 2, figsize=(FIG_W_FULL_IN * 2.4, 3.30))
    fig.subplots_adjust(left=0.075, right=0.995, top=0.925, bottom=0.105,
                        wspace=0.20, hspace=0.45)

    for col, op in enumerate(("read", "write")):
        # SCHEMA 4: THE `B-relative` ROWS DO NOT BELONG ON THIS PANEL.
        # Their x is a fraction of each row's OWN ceiling; this panel's x is
        # an absolute achieved bandwidth shared by all six rows. Putting them
        # here would redraw exactly the conflation the 2026-08-29 queue-load
        # patch replaced -- they have their own figure,
        # plot_relative_queue.py, written by the reducer into the same
        # analysis/ directory.
        rows = [r for r in by_op.get(op, [])
                if r["mode"] == "queue" and r["path_id"] == R.TREATMENT
                and not R.is_relative(r)]

        ax = axes[0][col]
        for ws in (12, 20, 28):
            pts = {}
            for r in rows:
                if int(r["ws_display_mb"]) != ws or r["pass_id"] != "primary":
                    continue
                if not R.perf_admitted(r["gate_mask"]):
                    continue
                if r["achieved_line_gbps"] is None or r["sample_p50_ns"] is None:
                    continue
                pts.setdefault(round(r["target_ops_s"] or -1, 3), []).append(
                    (r["achieved_line_gbps"], r["sample_p50_ns"]))
            if not pts:
                continue
            xy = sorted((statistics.median(a for a, _ in v),
                         statistics.median(b for _, b in v))
                        for v in pts.values())
            ax.plot([a for a, _ in xy], [b for _, b in xy], color=QCOL[ws],
                    marker=QMARK[ws], markersize=3.0, linewidth=1.0,
                    markeredgewidth=0.0, label=f"{ws} MB", zorder=3)
        ax.set_ylim(bottom=0)
        ax.set_xlim(left=0)
        ax.set_xlabel("achieved line BW (GB/s)", fontsize=FS_AXIS)
        ax.set_ylabel("latency (ns)", fontsize=FS_AXIS)
        ax.set_title(f"{op} - RS->HDM offered load", fontsize=FS_AXIS,
                     color=INK, pad=2)
        frame_axes(ax)
        # Only ask for a legend when something was actually drawn: an empty
        # panel otherwise emits a matplotlib warning and an empty box.
        if col == 0 and ax.get_legend_handles_labels()[0]:
            ax.legend(loc="upper left", ncol=1, fontsize=5.6, **LEGEND_KW_TIGHT)

        # The mechanism row: BI/op, counter-fed, so blind rows are dropped.
        ax = axes[1][col]
        drew = False
        for ws in (12, 20, 28):
            pts = {}
            for r in rows:
                if int(r["ws_display_mb"]) != ws or r["pass_id"] != "primary":
                    continue
                if not R.counter_admitted(r["gate_mask"]) or r["counter_blind"]:
                    continue
                if not r.get("completed_ops") or r.get("s0_tor_ipq") is None:
                    continue
                if r["achieved_line_gbps"] is None:
                    continue
                pts.setdefault(round(r["target_ops_s"] or -1, 3), []).append(
                    (r["achieved_line_gbps"], r["s0_tor_ipq"] / r["completed_ops"]))
            if not pts:
                continue
            xy = sorted((statistics.median(a for a, _ in v),
                         statistics.median(b for _, b in v))
                        for v in pts.values())
            ax.plot([a for a, _ in xy], [b for _, b in xy], color=QCOL[ws],
                    marker=QMARK[ws], markersize=3.0, linewidth=1.0,
                    markeredgewidth=0.0, label=f"{ws} MB", zorder=3)
            drew = True
        ax.set_ylim(bottom=0)
        ax.set_xlim(left=0)
        ax.set_xlabel("achieved line BW (GB/s)", fontsize=FS_AXIS)
        ax.set_ylabel("IPQ inserts / op", fontsize=FS_AXIS)
        if not drew:
            ax.text(0.5, 0.5, "no counter-admitted cells", ha="center",
                    va="center", transform=ax.transAxes, fontsize=FS_AXIS,
                    color=GRID)
        frame_axes(ax)

    fig.savefig(out_stem + ".pdf")
    fig.savefig(out_stem + ".png", dpi=300)
    plt.close(fig)
    return out_stem + ".png"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--read", required=True, help="the read campaign run dir")
    ap.add_argument("--write", default=None, help="the write campaign run dir")
    ap.add_argument("--out", default=None,
                    help="output directory (default: <read run>/analysis)")
    a = ap.parse_args()

    by_op = {"read": R.load(a.read)}
    if a.write:
        by_op["write"] = R.load(a.write)

    out = a.out or os.path.join(a.read, "analysis")
    os.makedirs(out, exist_ok=True)

    p1 = fig_ws(by_op, os.path.join(out, "fig_ws"))
    p2 = fig_queue(by_op, os.path.join(out, "fig_queue"))
    if any(R.is_relative(r) for rows in by_op.values() for r in rows):
        print("[plot] NOTE: this run carries B-relative rows. fig_queue "
              "SKIPS them -- their figure is fig_relative_queue, drawn by "
              "reduce.py (plot_relative_queue.py).")
    for op, rows in by_op.items():
        ok = sum(1 for r in rows if R.perf_admitted(r["gate_mask"]))
        print(f"[plot] {op}: {len(rows)} rows, {ok} perf_admitted")
    print(f"[plot] {p1}\n[plot] {p2}")
    if not a.write:
        print("[plot] NOTE: no --write run, so the write column is empty. "
              "ds 4.4 opens the write half only after the read gates are "
              "reviewed.")
    print("[plot] NOTE: this writes under log/ only. Promoting a figure into "
          "doc/writing/plots/path2/rsf_ws_lat/ is a separate, human step "
          "-- that directory currently holds the PREDECESSOR study's frozen "
          "figure.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
