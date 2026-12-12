#!/usr/bin/env python3
"""Fig: rsf_ws_bwlat — the read half, four panels in ONE figure.

Reads only this directory's frozen `data/` (see extract_rsf_ws_bwlat.py), never
`log/`, so the figure keeps rendering after a run directory is cleaned.

  (a) sampled serialized read latency vs working set, four paths
  (b) UNIFORM line bandwidth vs working set, four paths
  (c) offered load -> sampled latency, `RS->HDM` at 12 / 20 / 28 MB
  (d) the back-invalidation consequence: S0 IPQ inserts per operation

THE DS's FIGURE CONTRACT ASKS FOR TWO FIGURES -- a 2x2 of read|write against
latency|bandwidth, and a separate offered-load figure. This is ONE figure by
the user's decision (2026-08-29), which is available because the WRITE half has
not been run: the two columns the write half would have occupied carry the
offered-load and mechanism panels instead. Everything else the contract fixes
is kept: one colour per path across every panel, the preregistered 16--24 MB
band shaded in the working-set panels, points are cross-repetition MEDIANS with
an IQR I-bar (never mean +/- std), and there is no dual y axis anywhere.

PANEL (b) IS NOT REV 1's PANEL (b), AND THE TWO MAY NOT BE COMPARED POINT BY
POINT. Rev 1 plotted `achieved_line_gbps` from the free-running `unpaced` mode:
sum(worker ops) / t. That is a real work-conserving aggregate, but when the
worker pool SPLITS -- some shards keep their tracking entry and run at
DRAM-class speed while others do not -- the sum is dominated by the fast
survivors re-reading their own shards, over a working set whose other half was
barely touched. It is not the rate at which the quantity on the x axis was
swept. Rev 2 (ds section 4.4) plots `uniform_progress_line_gbps` from the
`balanced_unpaced` mode, where an epoch-lead credit stops any worker outrunning
the pool's slowest, and

    uniform_progress = min_i(ops_i / n_i) * active_lines / t

is the rate at which the WHOLE working set advanced. On a uniform pool the two
agree; on a split one they differ by tens of times.

Rev 1's figure had GAPS at 16, 18 and 22 MB, where every repetition of
`RS->HDM` failed a gate that could not tell a co-tenant from the effect being
measured. Rev 2 gives those rungs real points and marks them: a rung whose
`unpaced` diagnostic split is drawn with a hollow marker ring, and
`data/pool_split.csv` carries the distribution behind it. A rung with no
admitted cell would still be a GAP, never an interpolation.

PALETTE. Validated 2026-08-28 with the `dataviz` skill's validate_palette.js:

  node validate_palette.js "#1a5fa0,#a83a2e,#3d8f5c,#c99418" --mode light --pairs all

  lightness band      PASS   all 4 inside L 0.43-0.77
  chroma floor        PASS   all 4 >= 0.1
  CVD separation      PASS   worst all-pairs #3d8f5c<->#a83a2e dE 8.1 deutan
  normal-vision floor PASS   worst all-pairs #c99418<->#3d8f5c dE 18.8
  contrast vs surface WARN   #c99418 at 2.65 (below 3:1)

  Rejected: "#2f7095,#7d4f9e,#c23b22,#4f8f4a" (blue<->purple dE 1.8 deutan,
  13.3 normal -- a hard fail), and three darker ambers ("#9c7a12", "#8f6f10",
  plus a darker green), each of which collided the amber with the green. The
  WARN is the same one PLOT_STYLE.md section C2's registered set carries (#bd8a20
  at 3.00) and this set's margins are wider (8.1 vs 8.0, 18.8 vs 16.0). Its
  obligation -- visible labels or a table view -- is met by the legend, by
  identity being carried by colour AND marker AND dash, and by data/.

  These are NOT the registered per-requester-path hues: those four mean
  IntraC / InterC / InterD / InterC-D, and PLOT_STYLE.md sC1 rule 3 keeps a hue
  meaning one thing.
"""

import csv
import json
import os
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.lines import Line2D                                # noqa: E402
from matplotlib.ticker import (FuncFormatter,                      # noqa: E402
                               NullFormatter)

# PRINT-SIZE rc, not the design canvas. apply_design_rc()'s type sizes
# (FS_D_* ~20 pt) are meant for ONE figure that LaTeX then shrinks by half; at
# 2x2 they overflow every axis. This figure is drawn at print size across the
# full column width, so it uses the ordinary paper rc.
from paperstyle import (apply_paper_rc, frame_axes, frame_legend,   # noqa: E402
                        FS_AXIS, FS_ANNOT, FS_LEGEND, INK, LEGEND_KW_TIGHT,
                        DATA_LW, FIG_W_FULL_IN)

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")

STYLE = {
    "s0_s0dram": ("#1a5fa0", "o", (None, None), "RS->RS DRAM"),
    "s0_s1dram": ("#c99418", "s", (3.2, 1.4), "RS->LS DRAM"),
    "s0_hdm":    ("#a83a2e", "D", (None, None), "RS->HDM"),
    "s1_hdm":    ("#3d8f5c", "^", (5.0, 1.4, 1.0, 1.4), "LS->HDM"),
}
ORDER = ["s0_s0dram", "s0_s1dram", "s0_hdm", "s1_hdm"]
LADDER = [1, 2, 4, 8, 12, 14, 16, 18, 20, 22, 24, 28, 32]
BAND = (16, 24)
BAND_FACE = "#e8e8e8"
QCOL = {12: "#1a5fa0", 20: "#c99418", 28: "#a83a2e"}
QMARK = {12: "o", 20: "s", 28: "D"}


def read(name):
    with open(os.path.join(DATA, name), newline="") as f:
        return list(csv.DictReader(f))


def series(rows, path=None):
    """{x: (median, q1, q3)} for one path, or for a pathless table."""
    out = {}
    for r in rows:
        if path is not None and r["path_id"] != path:
            continue
        out[int(r["ws_display_mb"])] = (float(r["median"]), float(r["q1"]),
                                        float(r["q3"]))
    return dict(sorted(out.items()))


def split_rungs():
    """Working sets where the `unpaced` DIAGNOSTIC saw the pool split.

    Read from `data/pool_split.csv`, which the extractor writes from the
    split-admitted diagnostic cells. Absent (a rev-1 freeze) means "not
    measured", and nothing is marked -- never "no split".
    """
    path = os.path.join(DATA, "pool_split.csv")
    if not os.path.exists(path):
        return []
    out = []
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            frac = r.get("split_fraction")
            if frac not in (None, "") and float(frac) > 0.5:
                out.append(int(r["ws_display_mb"]))
    return sorted(out)


def plain_log_ticks(ax, axis="y"):
    """Write a log axis's decades as plain digits, never as 10^n.

    A `10^{3}` tick label is ONE label drawn in TWO sizes: mathtext sets the
    exponent at 0.7x the base, so a 7.0 pt tick prints a 4.9 pt digit -- below
    PLOT_STYLE.md s2's 6.0 pt floor and outside the one size the family runs
    (2026-09-08).  Plain digits, with `1K` past a thousand, keep one size; it
    is the same substitution `plot_rsf_ws_bw_lat.py`'s panel (c) makes.
    """
    def fmt(v, _pos):
        if v <= 0:
            return ""
        return "%gK" % (v / 1000.0) if v >= 1000 else "%g" % v
    a = ax.yaxis if axis == "y" else ax.xaxis
    a.set_major_formatter(FuncFormatter(fmt))
    a.set_minor_formatter(NullFormatter())


def draw_ladder(ax, rows, logy=False):
    for p in ORDER:
        c = series(rows, p)
        if not c:
            continue
        col, mk, dash, _ = STYLE[p]
        span = [w for w in LADDER if min(c) <= w <= max(c)]
        ys = [c[x][0] if x in c else float("nan") for x in span]
        lo = [c[x][0] - c[x][1] if x in c else 0.0 for x in span]
        hi = [c[x][2] - c[x][0] if x in c else 0.0 for x in span]
        ax.errorbar(span, ys, yerr=[lo, hi], color=col, marker=mk,
                    markersize=2.9, linewidth=DATA_LW,
                    dashes=dash, elinewidth=0.6, capsize=1.5,
                    markeredgewidth=0.0, zorder=3)
    ax.axvspan(*BAND, color=BAND_FACE, zorder=0, linewidth=0)
    ax.set_xlim(0, 33)
    ax.set_xticks([0, 8, 16, 24, 32])
    if logy:
        ax.set_yscale("log")
        plain_log_ticks(ax)
    else:
        ax.set_ylim(bottom=0)


def main():
    prov = json.load(open(os.path.join(DATA, "provenance.json")))
    apply_paper_rc()
    fig, axes = plt.subplots(2, 2, figsize=(FIG_W_FULL_IN * 2.1, 3.05))
    fig.subplots_adjust(left=0.072, right=0.995, top=0.975, bottom=0.105,
                        wspace=0.21, hspace=0.44)

    # (a) sampled latency vs working set -- log y, the range is 24x
    ax = axes[0][0]
    draw_ladder(ax, read("ws_latency.csv"), logy=True)
    ax.set_ylabel("sampled read latency (ns)", fontsize=FS_AXIS)
    ax.set_xlabel("working set (MB)", fontsize=FS_AXIS)
    frame_axes(ax)
    h = [Line2D([], [], color=STYLE[p][0], marker=STYLE[p][1],
                markersize=2.9, linewidth=DATA_LW,
                dashes=STYLE[p][2], markeredgewidth=0.0, label=STYLE[p][3])
         for p in ORDER]
    h.append(plt.Rectangle((0, 0), 1, 1, color=BAND_FACE,
                           label=f"{BAND[0]}-{BAND[1]} MB prior band"))
    # ONE SIZE for the ticks, the axis titles and the legend (2026-09-08,
    # PLOT_STYLE.md s2): FS_LEGEND is FS_TICK on the print-size canvas.  Both
    # legends here drew at FS_ANNOT, the in-plot annotation size, which is
    # 0.5 pt smaller and outside the family.
    frame_legend(ax.legend(handles=h, loc="upper left", ncol=1,
                                  fontsize=FS_LEGEND, **LEGEND_KW_TIGHT))
    # bottom-RIGHT: the data sits on the bottom-left of this panel
    ax.text(0.965, 0.06, "(a)", transform=ax.transAxes, fontsize=FS_ANNOT,
            color=INK, va="bottom", ha="right")

    # (b) UNIFORM line bandwidth vs working set (ds rev 2 section 4.4)
    ax = axes[0][1]
    bw = read("ws_bandwidth.csv")
    # LOG Y, and only because rev 2 filled the gaps. Rev 1's panel had four
    # points on the treatment path and three holes, so a linear axis lost
    # nothing. The continuous rev-2 curve spans 653 to 14 GB/s -- a factor of
    # 47 -- and on a linear axis everything from 16 MB rightwards collapses
    # onto the x axis, which is exactly the part the figure is about. The ds's
    # own rule for the latency panels (log once the dynamic range passes an
    # order of magnitude) is the same rule.
    draw_ladder(ax, bw, logy=True)
    ax.set_ylabel("uniform line BW (GB/s)", fontsize=FS_AXIS)
    ax.set_xlabel("working set (MB)", fontsize=FS_AXIS)
    # RINGS, NOT A GAP. A rung where the free-running diagnostic showed the
    # pool splitting still has a real credit-bounded point; the ring says the
    # split was observed there, which is a property of the machine and not of
    # the measurement's validity. Drawn hollow and behind the point so it adds
    # a mark without changing the series' colour or shape.
    split = split_rungs()
    if split:
        c = series(bw, "s0_hdm")
        xs = [w for w in split if w in c]
        if xs:
            ax.plot(xs, [c[w][0] for w in xs], linestyle="none", marker="o",
                    markersize=6.0, markerfacecolor="none",
                    markeredgecolor=STYLE["s0_hdm"][0], markeredgewidth=0.7,
                    zorder=2)
            # Both ends in AXES fraction. Mixing a data x with an axes y
            # here put the label off the right edge and left only its leader
            # line visible.
            ax.annotate("pool splits here",
                        xy=(min(xs), c[min(xs)][0]), xycoords="data",
                        xytext=(0.30, 0.62), textcoords="axes fraction",
                        fontsize=FS_ANNOT, color=INK, ha="left",
                        arrowprops=dict(arrowstyle="-", color=INK, lw=0.6))
    frame_axes(ax)
    ax.text(0.02, 0.06, "(b)", transform=ax.transAxes, fontsize=FS_ANNOT,
            color=INK, va="bottom")

    # (c) offered load -> sampled latency, the treatment's three anchors
    ax = axes[1][0]
    q = defaultdict(list)
    for r in read("queue.csv"):
        q[int(r["ws_display_mb"])].append((float(r["achieved_line_gbps"]),
                                           float(r["sample_p50_ns"])))
    for ws in sorted(q):
        pts = sorted(q[ws])
        ax.plot([a for a, _ in pts], [b for _, b in pts], color=QCOL[ws],
                marker=QMARK[ws], markersize=2.9,
                linewidth=DATA_LW, markeredgewidth=0.0,
                label=f"{ws} MB", zorder=3)
    ax.set_yscale("log")
    plain_log_ticks(ax)
    ax.set_xlim(left=0)
    ax.set_xlabel("achieved line BW (GB/s)", fontsize=FS_AXIS)
    ax.set_ylabel("sampled read latency (ns)", fontsize=FS_AXIS)
    frame_axes(ax)
    # `title_fontsize` is explicit: a legend title left to the rcParams took
    # the FIGURE default and printed at 4.9 pt, under the 6.0 pt floor and the
    # only size on this canvas that was neither 7 nor 6.5.
    frame_legend(ax.legend(loc="center left", ncol=1,
                                  fontsize=FS_LEGEND, title="RS->HDM",
                                  title_fontsize=FS_LEGEND,
                                  **LEGEND_KW_TIGHT))
    ax.text(0.02, 0.06, "(c)", transform=ax.transAxes, fontsize=FS_ANNOT,
            color=INK, va="bottom")

    # (d) the back-invalidation consequence
    ax = axes[1][1]
    c = series(read("bi_per_op.csv"))
    xs = list(c)
    ax.errorbar(xs, [c[x][0] for x in xs],
                yerr=[[c[x][0] - c[x][1] for x in xs],
                      [c[x][2] - c[x][0] for x in xs]],
                color=STYLE["s0_hdm"][0], marker="D",
                markersize=2.9, linewidth=DATA_LW,
                elinewidth=0.6, capsize=1.5, markeredgewidth=0.0, zorder=3)
    ax.axvspan(*BAND, color=BAND_FACE, zorder=0, linewidth=0)
    ax.set_xlim(0, 33)
    ax.set_xticks([0, 8, 16, 24, 32])
    ax.set_ylim(bottom=0)
    ax.set_xlabel("working set (MB)", fontsize=FS_AXIS)
    ax.set_ylabel("RS IPQ inserts / operation", fontsize=FS_AXIS)
    frame_axes(ax)
    ax.text(0.02, 0.88, "(d)  RS->HDM", transform=ax.transAxes,
            fontsize=FS_ANNOT, color=INK, va="bottom")

    # RENAMED 2026-08-30 (user): this 4-panel render is the PREVIEW, not the
    # paper figure. Its panel (c) -- achieved_line_gbps -> sample_p50_ns -- was
    # retired by doc/specs/2026-08-29-rsf-ws-bwlat-queue-load-update-ds.zh.md
    # section 7, because on one absolute x axis a row that was never loaded and
    # a row that never queued draw the same flat line.
    for ext in ("pdf", "png"):
        out = os.path.join(HERE, f"preview.{ext}")
        fig.savefig(out, **({"dpi": 300} if ext == "png" else {}))
        print(f"  wrote {out}")
    print(f"  data from git {prov['git_sha']}, lowrate "
          f"{prov['lowrate_ops_s'] / 1e6:.2f} Mop/s")


if __name__ == "__main__":
    main()
