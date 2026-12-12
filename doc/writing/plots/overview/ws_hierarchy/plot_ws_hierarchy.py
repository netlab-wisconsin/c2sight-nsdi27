#!/usr/bin/env python3
"""plot_ws_hierarchy -- the section-4 opener: latency (left) and bandwidth
(right) against working-set size, one x axis, four requester x target lines.

File:        doc/writing/plots/overview/ws_hierarchy/plot_ws_hierarchy.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Two figures on the paper's 6.6 x 3.55 in DESIGN canvas (FIG_W_DESIGN x
    FIG_H_PAIR -- the canvas every other section-4 figure and the old
    ws_residency use; user 2026-09-03: "画布大小 配色要和之前的老图一样").
    ws_bw.pdf alone is 5.66 x 3.55 in since 2026-09-11 (FIG_W_BW): the opener
    float includes it at 0.42\\linewidth beside tor_queues.pdf at 0.56, so the
    two print at one height and ws_bw keeps its old include scale.  They share
    one x ladder, one palette and one legend:

      ws_lat.pdf   per-op latency of a dependent chase, one requester:
                   one S0 core (random ring) / the device (serialized
                   RdShared, one port).  y log10.
      ws_bw.pdf    hot re-read bandwidth: all 32 S0 cores (shared window up
                   to the LLC, private slices past it) / the device (two
                   ports, open loop).  y log2.

    Every point re-reads its working set, so the y value at a size is what
    the level that holds it delivers.  The host lines step off L1D, L2, LLC
    and DRAM; the device lines step off its 256 KiB host-memory cache (HMC)
    onto host DRAM.  The capacity edges are NOT drawn on the clean render
    (the paper's figures carry no in-plot annotation; the author adds labels
    by hand) -- the *_annotated.png variants carry level labels, a title and
    the method footnote for review.

    Each panel carries its own legend, because the paper's opener float now
    takes ws_bw.pdf alone as its (b) (understanding/log.md 2026-09-06).  The
    latency panel keeps its lower-right corner; the bandwidth panel puts the
    box on the LEFT, in the empty band between the host curves (>= 2898
    GB/s) and the device curves (<= 50 GB/s) -- no corner of that panel is
    free, but that middle band is (user 2026-09-06: "图例放到左侧,两天线中
    间").  Both are measured on every render: check_daylight() refuses a
    legend box that covers a point.  Furniture is the design block: apply_design_rc() /
    frame_axes_design() / frame_legend_design(), FS_D_* type, D_* ink,
    D_TOP_PAD_IN / D_BOTTOM_PAD_IN margins, fit_left_margin(pad_in=0.06) --
    the same calls and numbers as _archive/ws_residency/plot_ws_residency.py.

    Reads ONLY data/ (extract_ws_hierarchy_data.py owns the reduction).
    Style: doc/writing/plots/PLOT_STYLE.md via paperstyle.py; palette:
    doc/writing/plots/PLOT_STYLE.md sC2 (the registered requester-path set).

Usage:
    python3 doc/writing/plots/overview/ws_hierarchy/plot_ws_hierarchy.py
"""
from __future__ import annotations

import csv
import os
import sys
import textwrap

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
from paperstyle import (apply_design_rc, new_figure, frame_axes_design,  # noqa: E402
                        frame_legend_design, fit_left_margin, ink_overflow,
                        autosize_legend, polyline_clearance,
                        fit_bottom_margin, fit_right_margin,
                        center_title_on_canvas,
                        LEGEND_KW, INK, FIG_W_DESIGN, FIG_H_PAIR, FIG_GUTTER_IN,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS, FS_D_LEGEND,
                        FS_D_ANNOT, FS_D_INPLOT, D_TOP_PAD_IN, D_BOTTOM_PAD_IN,
                        D_DATA_LW, D_MARKER_SIZE, D_MARKER_EDGE_LW)

# -- the palette (PLOT_STYLE.md sC2, registered; do not re-pick) -----------------
# identity = colour + marker + dash, never colour alone: the green/brown pair
# sits at the validator's protan floor (dE 8.0) and is legal only with the
# marker.  node validate_palette.js "#236292,#924239,#468f63,#bd8a20"
#   --mode light --pairs all  -> PASS (re-run 2026-09-03, log.md).
STYLE = {
    # label      (colour,    marker, dashes,  source table)
    "IntraC":   ("#236292", "o",    None,    "host"),
    "InterC":   ("#924239", "s",    (3, 1.2), "host"),
    "InterD":   ("#468f63", "^",    None,    "device"),
    "InterC/D": ("#bd8a20", "X",    (3, 1.2), "device"),
}
ORDER = ["IntraC", "InterC", "InterD", "InterC/D"]

# -- axes ------------------------------------------------------------------
# x: ws_residency's range -- the first ladder point to just past 512M.  On
# the design canvas the legend's left edge lands at ~20M (measured below),
# so the extra octave the half-column draft needed is gone.  Both panels
# share the range.
X_LO, X_HI = 2400.0, 6.5e8
X_TICKS = [4096, 65536, 1048576, 16 * 1024 ** 2, 256 * 1024 ** 2]
X_TICK_LABELS = ["4K", "64K", "1M", "16M", "256M"]
# the 5.66 in bw canvas cannot seat "16M" and "256M" at 26 pt side by side
# (they touched, 2026-09-18): that panel drops the last rung's label [C6]
X_TICKS_BW = X_TICKS[:4]
X_TICK_LABELS_BW = X_TICK_LABELS[:4]
# lat: 1.25 ns (L1D hit) .. ~920 ns (device miss across UPI); 4 decades of
# ticks.  The floor is the LEGEND's: the 4-entry 22 pt box is ~1.15 in tall
# on a 2.76 in box = ~1.5 decades, and it must stay below the IntraC LLC
# plateau (~25 ns at 3M-48M).  check_daylight() measures it on every render
# and refuses a box that covers a point.  The box is 1.15 in = ~1.8 decades
# tall: floor 0.5 put its top at 25.0 ns (touching the 32M/48M markers), 0.3
# at 19.3 (an 8.5 pt marker's radius from them), 0.2 at 15.7 ns (measured).
LAT_YLIM = (0.2, 1500.0)
LAT_YTICKS = [1, 10, 100, 1000]
LAT_YTICK_LABELS = ["1", "10", "100", "1000"]
# bw: 8.1 GB/s (device clamp) .. ~4100 GB/s (32 x L1D); log2, ticks 8x apart
BW_YLIM = (5.5, 6500.0)
# ticks 4x (2^2) apart since 2026-09-18 (user: "y轴改成2的平方"); were 8x [C8]
# plain numbers, ROTATED to narrow the tick column: "2048" at 26 pt was
# too wide, 2^n was tried and dropped (user 2026-09-18: "还是改回数字，
# 数字斜一点。我的目的是为了减少数字的占的宽度") [C8]
BW_YTICKS = [8, 64, 512, 4096]
BW_YTICK_LABELS = ["8", "64", "512", "4096"]
BW_YTICK_ROT = 60
# ws_bw draws a marker on every other rung: 24 rungs of 10.8 pt markers on
# a 3.9 in axis overlap (user 2026-09-18: "少一些marker画上去").  The two
# lines of a pair (IntraC/InterC, InterD/InterC/D) sit on top of each other,
# so they take alternate rungs: the second of each pair starts one in [C9]
BW_MARK_EVERY = 3            # 2 -> 3 on the second round, same day
BW_MARK_PHASE = {"IntraC": 0, "InterC": 1, "InterD": 0, "InterC/D": 1}

# The bandwidth legend floats: it is flush against the left spine
# (borderaxespad 0, like the latency panel's corner box) and sits at this
# axes fraction, vertically centred in the gap between the two bands.  The
# gap inside the box's x reach (2.4K..113K) is 48.9 GB/s (device, 128K) ..
# 2898 GB/s (host, 64K+) = 5.89 octaves of a 10.21-octave axis; the 4-entry
# 22 pt box is 4.99 octaves tall.  0.60 left 0.20 octave of daylight above and
# 0.257 below (marker radius 0.22 octave already taken off); 0.597 splits it
# 0.228 / 0.228.  Measured 2026-09-06, log.md sec 8.
BW_LEGEND_Y = 0.597
BW_LEG_NCOL = 1

# markers: path1's family marker (D_MARKER_SIZE / 1.3, edge D_MARKER_EDGE_LW),
# the same for every symbol; the curve is D_DATA_LW (2026-09-18) [C1]
MS = D_MARKER_SIZE / 1.3
MEW = D_MARKER_EDGE_LW
# legend: path1's packing and fixed handle length; autosize_legend picks the
# shape at FS_D_LEGEND (2026-09-18) [C2]
LEG_PACK = dict(handletextpad=0.14, labelspacing=0.06,
                columnspacing=0.18, borderpad=0.08)
LEG_HANDLE_PT = 23.2
LEG_MIN_GAP_IN = 0.055
LEG_NCOLS = (1, 2, 4)
LEG_SPLIT_TOPS = [(2, 2), (3, 3)]
# the floating bw box packs its rows tighter: labelspacing 0 is what lets
# four 26 pt rows fit the band between the host and device curves [C4]
BW_LEG_PACK = dict(LEG_PACK, labelspacing=0.0, borderpad=0.05)
# the floating bw box's type is one step under the family size (user,
# 2026-09-18: "legend 字小一号"); the handle keeps its fixed pt length [C10]
BW_LEG_FS = FS_D_INPLOT
BAND_ALPHA = 0.28
# canvas: the frozen pair canvas, margins from the design block
FIG_W, FIG_H = FIG_W_DESIGN, FIG_H_PAIR
# ws_bw alone is narrower since 2026-09-11 (user: "reduce the width of
# ws_bw.pdf, so that they can still put together in harmony in one column").
# The opener float pairs it with tor_queues.pdf, redrawn that day at 570 x 268
# pt (width/height 2.127), and now gives tor_queues 0.56\linewidth and ws_bw
# 0.42\linewidth.  Equal printed height needs ws_bw's width/height = 0.42 /
# 0.56 x 2.127 = 1.595, so 1.595 x 3.55 = 5.66 in: both print 63.2 pt tall
# (63.22 / 63.25).  The include scale is 0.42 x 3.335 / 5.66 = 0.2475 against
# the old 0.49 x 3.335 / 6.6 = 0.2476, so every FS_D_* size prints as before.
# The height is not touched.  ws_lat keeps the full design width.
FIG_W_BW = 5.66
CANVAS_W = {"ws_lat": FIG_W_DESIGN, "ws_bw": FIG_W_BW}
# the design block's right margin (0.015 x 6.6 in), held in INCHES so the
# narrow canvas does not shave it
RIGHT_PAD_IN = 0.015 * FIG_W_DESIGN

# documented capacity edges, used ONLY by the annotated render's level labels
LEVELS_HOST = [("L1D", 4096, 48 * 1024), ("L2", 64 * 1024, 2 * 1024 ** 2),
               ("LLC", 3 * 1024 ** 2, 48 * 1024 ** 2), ("DRAM", 96 * 1024 ** 2, 512 * 1024 ** 2)]
LEVELS_DEV = [("HMC", 4096, 256 * 1024), ("DRAM", 384 * 1024, 512 * 1024 ** 2)]

FOOT_LAT = ("Latency: host = one RS core, random single-cycle pointer ring (2M pages, "
            "prefetchers off), median of 3 reps x 16 chunks of 1M hops, p25-p75 band; "
            "device = RdShared, one outstanding request (TGEN_MODE_SERIALIZE), one port, "
            "FPGA 400 MHz frame, median of 3 reps.  Hollow device marker: duty < 0.99.")
FOOT_BW = ("Bandwidth: host = 32 RS cores, hot re-read, AVX2 sequential, prefetchers off; "
           "<= 64M every core walks the SAME window (share), >= 96M each core its own "
           "copy (private); device = RdShared open loop, two AXI ports (dualport F3). "
           "Hollow device marker: generator duty < 0.99 (lower bound).")


def read(name):
    with open(os.path.join(DATA, name), newline="") as f:
        return list(csv.DictReader(f))


def series_lat(rows, label):
    pts = sorted((r for r in rows if r["label"] == label), key=lambda r: int(r["ws_bytes"]))
    xs = [int(r["ws_bytes"]) for r in pts]
    med = [float(r["ns_median"]) for r in pts]
    lo = [float(r["ns_p25"]) for r in pts]
    hi = [float(r["ns_p75"]) for r in pts]
    hollow = [r["gate"] != "ok" for r in pts]
    return xs, med, lo, hi, hollow


def series_host_bw(rows, label):
    pts = sorted((r for r in rows if r["label"] == label), key=lambda r: int(r["ws_bytes"]))
    xs = [int(r["ws_bytes"]) for r in pts]
    med = [float(r["gbs_median"]) for r in pts]
    hollow = [r["gate"] != "ok" for r in pts]
    return xs, med, hollow


def series_dev_bw(rows, label):
    arm = {"InterD": "inter-device", "InterC/D": "inter-socket-device"}[label]
    pts = [r for r in rows if r["arm"] == arm and int(r.get("ports") or 1) == 2]
    pts.sort(key=lambda r: int(r["ws_bytes"]))
    xs = [int(r["ws_bytes"]) for r in pts]
    med = [float(r["mops_median"]) * 64.0 / 1e9 * 1e6 for r in pts]     # GB/s
    hollow = [r.get("generator_limited", "0") == "1" for r in pts]
    return xs, med, hollow


def draw_line(ax, label, xs, ys, hollow, band=None, mark_every=1, phase=0):
    color, marker, dashes, _ = STYLE[label]
    ls = {} if dashes is None else {"dashes": dashes}
    if band is not None and xs:
        lo, hi = band
        ax.fill_between(xs, lo, hi, color=color, alpha=BAND_ALPHA, lw=0, zorder=3)
    ax.plot(xs, ys, color=color, lw=D_DATA_LW, zorder=4, **ls)
    keep = [i % mark_every == phase for i in range(len(xs))]
    sx = [x for x, h, k in zip(xs, hollow, keep) if k and not h]
    sy = [y for y, h, k in zip(ys, hollow, keep) if k and not h]
    hx = [x for x, h, k in zip(xs, hollow, keep) if k and h]
    hy = [y for y, h, k in zip(ys, hollow, keep) if k and h]
    ax.plot(sx, sy, marker, color=color, ms=MS, lw=0, mew=MEW, mec=color, zorder=5)
    ax.plot(hx, hy, marker, mfc="white", mec=color, ms=MS, lw=0, mew=MEW, zorder=5)
    return (xs, ys, MS / 2.0 + MEW / 2.0)


def legend_handles():
    hs = []
    for label in ORDER:
        color, marker, dashes, _ = STYLE[label]
        hs.append(Line2D([], [], color=color, marker=marker, ms=MS,
                         lw=D_DATA_LW, mew=MEW, mec=color,
                         dashes=dashes if dashes else (None, None), label=label))
    return hs


def settle_margins(fig, ax):
    """Every margin measured, none written: bottom (tick row + x title),
    right (the 256M label), left (y title + tick column, ws_residency's 0.06
    in pad).  Idempotent -- finish() runs it again after the frame. [C3]"""
    fit_bottom_margin(fig, ax, pad_in=0.06)
    fit_right_margin(fig, ax, pad_in=0.06)
    # a 26 pt "Achieved BW (GB/s)" is taller than the plot box: centre it on
    # the canvas like path1's, clamped 0.03 in inside the edges [C5]
    center_title_on_canvas(fig, ax, "y", pad_in=0.03)
    fit_left_margin(fig, ax, pad_in=0.06)


def place_legend(fig, ax, drawn, loc):
    """path1's measured legend: the family size, the first shape that keeps
    LEG_MIN_GAP_IN of daylight from every curve and marker.  Call AFTER the
    margins are fitted -- it measures the final axes box. [C2]"""
    arts, fs, shape, gap = autosize_legend(
        fig, ax, legend_handles(), polyline_clearance(fig, ax, drawn),
        loc=loc, ceiling=FS_D_LEGEND, ncols=LEG_NCOLS,
        split_tops=LEG_SPLIT_TOPS, min_gap_in=LEG_MIN_GAP_IN,
        handle_pt=LEG_HANDLE_PT, legend_kw=LEG_PACK,
        debug=bool(os.environ.get("LEG_DEBUG")))
    print("  legend: %.1f pt, %s, %.3f in of daylight" % (fs, shape, gap))
    if gap < LEG_MIN_GAP_IN:
        raise SystemExit("no legend shape clears the data at %s" % loc)
    return arts[0]


def check_daylight(fig, ax, leg, points):
    """Refuse a legend box that covers a data point (PLOT_STYLE: measured)."""
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    bb = leg.get_window_extent(r)
    inv = ax.transData.inverted()
    (x0, y0), (x1, y1) = inv.transform([(bb.x0, bb.y0), (bb.x1, bb.y1)])
    inside = [(x, y) for x, y in points if x0 <= x <= x1 and y0 <= y <= y1]
    print("legend box covers x %.3g..%.3g, y %.3g..%.3g: %d data points inside"
          % (x0, x1, y0, y1, len(inside)))
    if inside:
        raise SystemExit("legend covers data: %s" % inside[:4])


def finish(fig, ax, out_stem, annotated, title, foot, labels):
    """Frame, margins, checks, save (clean pdf+png, or the annotated png)."""
    if annotated:
        # 92 characters fill the 6.6 in canvas; scale the wrap with the width
        foot_lines = textwrap.wrap(foot, int(92 * fig.get_figwidth() / FIG_W_DESIGN))
        foot_h = len(foot_lines) * 8.5 * 1.45 / 72.0 + 0.16
        title_h = 0.34
        fig.set_figheight(FIG_H + foot_h + title_h)
        fig.subplots_adjust(top=1 - (title_h + D_TOP_PAD_IN) / fig.get_figheight(),
                            bottom=(foot_h + D_BOTTOM_PAD_IN) / fig.get_figheight())
        fig.text(0.03, 1 - 0.10 / fig.get_figheight(), title, fontsize=12.0,
                 color=INK, fontweight="semibold", ha="left", va="top")
        fig.text(0.03, 0.012, "\n".join(foot_lines), fontsize=8.5,
                 color="#555555", ha="left", va="bottom", linespacing=1.45)
        for text, x, y, va in labels:
            ax.annotate(text, (x, y), fontsize=FS_D_INPLOT, color=INK, ha="center",
                        va=va, zorder=6,
                        bbox=dict(fc="white", ec="none", pad=0.4))
    # the design block's ink, then the measured left margin (ws_residency's
    # 0.06 in pad: the rotated y title must not hug the canvas edge)
    frame_axes_design(ax)
    settle_margins(fig, ax)
    check_y_title_fit(fig, ax)
    over = ink_overflow(fig)
    if over:
        raise SystemExit("ink overflow on %s: %s" % (out_stem, over))
    if annotated:
        p = os.path.join(HERE, out_stem + "_annotated.png")
        fig.savefig(p, dpi=300)
        print("wrote", p)
    else:
        # PLOT_STYLE.md s1b: the height is the frozen pair height; the width
        # is the design width, except ws_bw's 5.66 in (CANVAS_W, 2026-09-11)
        assert (round(fig.get_figwidth(), 4), round(fig.get_figheight(), 4)) == \
            (CANVAS_W[out_stem], FIG_H_PAIR), "canvas drifted off CANVAS_W x FIG_H_PAIR"
        for ext in ("pdf", "png"):
            p = os.path.join(HERE, "%s.%s" % (out_stem, ext))
            fig.savefig(p, dpi=300)
            print("wrote", p)
    plt.close(fig)


def check_y_title_fit(fig, ax):
    """ws_residency's measurement: the one-line y title against the box."""
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    box = ax.get_window_extent(r)
    yl = ax.yaxis.label.get_window_extent(r)
    over = (yl.height - box.height) / 2.0 / fig.dpi
    print("y title: %.3f in tall vs a %.3f in box -> %s %.3f in per end"
          % (yl.height / fig.dpi, box.height / fig.dpi,
             "OVERHANGS" if over > 0 else "clears by", abs(over)))
    if yl.y1 > fig.bbox.y1 or yl.y0 < 0:
        print("WARNING: the y title runs off the canvas")


def dodge_labels(fig, ax, leg, labels):
    """Move an annotated-render level label out from under the legend box.

    The bandwidth legend floats in the middle of the plot, so the L1D and HMC
    labels (whose levels sit at the left end of the ladder) land inside it and
    vanish under its zorder 10.  Measured, not guessed: the legend box and the
    label's own ink are both read back in pixels, and the label is parked so
    its LEFT edge clears the box by 8 px, staying in the same empty band.
    Half a label's width is 0.74 octave here (19 pt on the design canvas is 79
    px tall at 300 dpi), so a nudge of a tenth of the box width leaves "1D"
    and "MC" still eaten -- the first two tries did exactly that (2026-09-06).
    The clean render carries no labels, so this only shapes the
    *_annotated.png.
    """
    if not labels:
        return labels
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    bb = leg.get_window_extent(r)
    inv = ax.transData.inverted()
    (x0, y0), (x1, y1) = inv.transform([(bb.x0, bb.y0), (bb.x1, bb.y1)])
    out = []
    for text, x, y, va in labels:
        if x0 <= x <= x1 and y0 <= y <= y1:
            probe = ax.text(0, 0, text, fontsize=FS_D_INPLOT)
            half = probe.get_window_extent(r).width / 2.0
            probe.remove()
            nx = inv.transform((bb.x1 + 8.0 + half, bb.y0))[0]
            print("label %r dodges the legend: x %.3g -> %.3g (half %.0f px)"
                  % (text, x, nx, half))
            x = nx
        out.append((text, x, y, va))
    return out


def level_labels(xs, ys, levels, factor, ymax):
    """One label per documented level, centred on that level's rungs, above
    the plateau -- or below it when the plateau sits in the top 15 % of the
    axis (annotated render only)."""
    import math
    out = []
    for name, lo, hi in levels:
        sel = [(x, y) for x, y in zip(xs, ys) if lo <= x <= hi]
        if not sel:
            continue
        gx = 2 ** (sum(math.log2(x) for x, _ in sel) / len(sel))
        # a 24 pt label centred on the last rung spills off the narrow bw
        # canvas: keep the label's centre two octaves inside X_HI [C7]
        gx = min(gx, X_HI / 4.0)
        gy = sorted(y for _, y in sel)[len(sel) // 2]
        if gy * factor > ymax * 0.55:
            out.append((name, gx, gy / (factor * 1.6), "top"))
        else:
            out.append((name, gx, gy * factor, "bottom"))
    return out


def draw_lat(annotated):
    host = read("host_lat.csv")
    dev = read("device_lat.csv")
    fig, ax = new_figure("design", height=FIG_H)
    # ws_residency's frame geometry: right 0.985, D_TOP_PAD_IN above the box,
    # D_BOTTOM_PAD_IN of tick row + x title below it; `left` is back-solved
    # in finish() by fit_left_margin()
    fig.subplots_adjust(left=0.115, right=0.985,
                        top=1 - D_TOP_PAD_IN / FIG_H,
                        bottom=D_BOTTOM_PAD_IN / FIG_H)
    ax.set_xscale("log", base=2)
    ax.set_yscale("log", base=10)
    ax.set_xlim(X_LO, X_HI)
    ax.set_ylim(*LAT_YLIM)
    points = []
    labels = []
    drawn = []
    for label in ORDER:
        rows = host if STYLE[label][3] == "host" else dev
        xs, med, lo, hi, hollow = series_lat(rows, label)
        drawn.append(draw_line(ax, label, xs, med, hollow, band=(lo, hi)))
        points += list(zip(xs, med))
        if annotated and label == "IntraC":
            labels += level_labels(xs, med, LEVELS_HOST, 1.7, LAT_YLIM[1])
        if annotated and label == "InterD":
            labels += level_labels(xs, med, LEVELS_DEV, 1.7, LAT_YLIM[1])
    ax.set_xticks(X_TICKS)
    ax.set_xticklabels(X_TICK_LABELS, fontsize=FS_D_TICK)
    ax.set_yticks(LAT_YTICKS)
    ax.set_yticklabels(LAT_YTICK_LABELS, fontsize=FS_D_TICK, ha="right", va="center")
    ax.minorticks_off()
    ax.set_xlabel("Working Set (B)", fontsize=FS_D_X_AXIS, color=INK, labelpad=3)
    ax.set_ylabel("Latency (ns)", fontsize=FS_D_Y_AXIS, color=INK, labelpad=3)
    # this panel's legend: lower right, shape measured by autosize_legend
    settle_margins(fig, ax)
    leg = place_legend(fig, ax, drawn, "lower right")
    check_daylight(fig, ax, leg, points)
    finish(fig, ax, "ws_lat", annotated,
           "Latency vs working set -- one requester, dependent reads", FOOT_LAT, labels)


def draw_bw(annotated):
    host = read("host_bw.csv")
    dev = read("device_bw.csv")
    fig, ax = new_figure("design", height=FIG_H)
    fig.set_figwidth(CANVAS_W["ws_bw"])
    # ws_residency's frame geometry: right RIGHT_PAD_IN, D_TOP_PAD_IN above the
    # box, D_BOTTOM_PAD_IN of tick row + x title below it; `left` is
    # back-solved in finish() by fit_left_margin()
    fig.subplots_adjust(left=0.115, right=1 - RIGHT_PAD_IN / fig.get_figwidth(),
                        top=1 - D_TOP_PAD_IN / FIG_H,
                        bottom=D_BOTTOM_PAD_IN / FIG_H)
    ax.set_xscale("log", base=2)
    ax.set_yscale("log", base=2)
    ax.set_xlim(X_LO, X_HI)
    ax.set_ylim(*BW_YLIM)
    labels = []
    points = []
    drawn = []
    for label in ORDER:
        if STYLE[label][3] == "host":
            xs, med, hollow = series_host_bw(host, label)
        else:
            xs, med, hollow = series_dev_bw(dev, label)
        drawn.append(draw_line(ax, label, xs, med, hollow,
                               mark_every=BW_MARK_EVERY,
                               phase=BW_MARK_PHASE[label]))
        points += list(zip(xs, med))
        if annotated and label == "IntraC":
            labels += level_labels(xs, med, LEVELS_HOST, 1.9, BW_YLIM[1])
        if annotated and label == "InterD":
            labels += level_labels(xs, med, LEVELS_DEV, 1.9, BW_YLIM[1])
    ax.set_xticks(X_TICKS_BW)
    ax.set_xticklabels(X_TICK_LABELS_BW, fontsize=FS_D_TICK)
    ax.set_yticks(BW_YTICKS)
    ax.set_yticklabels(BW_YTICK_LABELS, fontsize=FS_D_TICK, ha="right", va="center",
                       rotation=BW_YTICK_ROT, rotation_mode="anchor")
    ax.minorticks_off()
    ax.set_xlabel("Working Set (B)", fontsize=FS_D_X_AXIS, color=INK, labelpad=3)
    ax.set_ylabel("Achieved BW (GB/s)", fontsize=FS_D_Y_AXIS, color=INK, labelpad=3)
    # this panel's own legend: path1's packing, TWO columns (the 26 pt
    # one-column box is taller than the band), flush against the left spine
    # and floating in the band between the host curves (>= 2898 GB/s) and the
    # device curves (<= 50 GB/s) -- no `loc` corner is free.  Its y is
    # measured: place, read the box's x reach, find the band inside that
    # reach, centre the box in it, and repeat once (the reach barely moves).
    # 2026-09-18 [C4]
    settle_margins(fig, ax)
    fig.canvas.draw()
    y_frac = BW_LEGEND_Y
    for _ in range(2):
        leg = ax.legend(handles=legend_handles(), fontsize=BW_LEG_FS, ncol=BW_LEG_NCOL,
                        loc="center left", bbox_to_anchor=(0.0, y_frac),
                        handlelength=LEG_HANDLE_PT / BW_LEG_FS,
                        **dict(LEGEND_KW, borderaxespad=0.0, **BW_LEG_PACK))
        frame_legend_design(leg)
        fig.canvas.draw()
        r = fig.canvas.get_renderer()
        bb = leg.get_window_extent(r)
        axb = ax.get_window_extent(r)
        inv = ax.transData.inverted()
        x0, x1 = inv.transform([(bb.x0, 0), (bb.x1, 0)])[:, 0]
        # band edges in display px, taken at the marker's edge
        halo_px = (MS / 2.0 + MEW / 2.0) / 72.0 * fig.dpi
        reach = [(x, y) for x, y in points if x0 <= x <= x1]
        y_dev = max(y for x, y in reach if y < 500)
        y_host = min(y for x, y in reach if y >= 500)
        lo_px = ax.transData.transform((x0, y_dev))[1] + halo_px
        hi_px = ax.transData.transform((x0, y_host))[1] - halo_px
        mid_px = (lo_px + hi_px) / 2.0
        y_frac = (mid_px - axb.y0) / axb.height
        print("  bw legend: reach %.3g..%.3g, band %.3g..%.3g GB/s, box %.2f in "
              "in a %.2f in band, centre at axes y %.3f"
              % (x0, x1, y_dev, y_host, bb.height / fig.dpi,
                 (hi_px - lo_px) / fig.dpi, y_frac))
        leg.remove()
    leg = ax.legend(handles=legend_handles(), fontsize=BW_LEG_FS, ncol=BW_LEG_NCOL,
                    loc="center left", bbox_to_anchor=(0.0, y_frac),
                    handlelength=LEG_HANDLE_PT / BW_LEG_FS,
                    **dict(LEGEND_KW, borderaxespad=0.0, **BW_LEG_PACK))
    frame_legend_design(leg)
    check_daylight(fig, ax, leg, points)
    labels = dodge_labels(fig, ax, leg, labels)
    finish(fig, ax, "ws_bw", annotated,
           "Hot re-read bandwidth vs working set -- 32 cores / the device", FOOT_BW, labels)


def pair_preview():
    """ws_hierarchy_pair.png: the two clean renders side by side, paper gap."""
    from PIL import Image
    a = Image.open(os.path.join(HERE, "ws_lat.png"))
    b = Image.open(os.path.join(HERE, "ws_bw.png"))
    gap = int(round(FIG_GUTTER_IN * 300))
    out = Image.new("RGB", (a.width + gap + b.width, max(a.height, b.height)), "white")
    out.paste(a, (0, 0))
    out.paste(b, (a.width + gap, 0))
    p = os.path.join(HERE, "ws_hierarchy_pair.png")
    out.save(p, dpi=(300, 300))
    print("wrote", p)


def main():
    apply_design_rc()
    for annotated in (False, True):
        draw_lat(annotated)
        draw_bw(annotated)
    pair_preview()


if __name__ == "__main__":
    main()
