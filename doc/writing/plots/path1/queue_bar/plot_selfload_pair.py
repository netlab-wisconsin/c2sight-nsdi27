#!/usr/bin/env python3
"""selfload_pair -- the bw-lat curve and the queue split of the SAME ladder,
side by side on one canvas, with a leader from each decomposed point to its bar.

    selfload_pair_path2.pdf   Path 2, near home
    selfload_pair_path4.pdf   Path 4, home across UPI

WHY ONE CANVAS AND NOT TWO PANELS (author, 2026-09-06: "去掉 queue split 的 y
轴的坐标 ... 然后你直接在左边的图上圈一下你 breakdown 的点，拉一条线到右图的
y 轴").  The queue split no longer names its rows, so what identifies a bar is
the LINE back to the point it decomposes.  A line cannot cross two separate
PDFs, so the two panels that used to be (d) and (e) of the group float are one
drawing here: 13.2 x 3.80 in, the two frozen design canvases side by side, the
same shape as path24_bwlat.pdf.  The standalone path{2,4}_bwlat.pdf and
queue_bar_path{2,4}_threads.pdf are still rendered by their own scripts and are
unchanged; this figure adds a third render, it replaces neither.

NEITHER PANEL IS REDRAWN HERE.  The left panel calls plot_gdir_bwlat's own
`_plot_curve`, `x_window`, `y_window`, `place_legend` and `corner_zero`; the
right panel calls plot_queue_bar_knees' own `draw(ax=...)`.  This file owns the
LAYOUT (two boxes on one canvas) and the LEADERS, and nothing else -- so a
colour, a marker or a segment rule changed in either script shows up here
without being copied.

Path 4's Figure 10(a) cut (2026-09-12) omits Host W and labels the maximum
bandwidth of Host R and Host NT W. The other path and frozen data are unchanged.

THE LEADERS CROSS, AND THAT IS THE DATA.  The left panel's y is latency, so a
point climbs as the load grows; the right panel's rows are at a fixed pitch in
ladder order, and its two groups (read above, NT store below) do not interleave
by latency.  So the bundle fans across the gap instead of running parallel.
Each leader is drawn in ITS OWN CURVE'S COLOUR and is thinner than any data
line, which is what keeps six of them readable; the ring around the point is
near-black, a different visual class from the hollow markers this figure family
uses for "discount this point".

    python3 doc/writing/plots/path1/queue_bar/plot_selfload_pair.py
    python3 doc/writing/plots/path1/queue_bar/plot_selfload_pair.py --path 4
"""
from __future__ import annotations

import argparse
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.patches import ConnectionPatch                     # noqa: E402
from matplotlib.text import Text                                  # noqa: E402
from matplotlib.ticker import FixedLocator, FuncFormatter, NullLocator  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
PLOTS = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, PLOTS)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(PLOTS, "path2", "bwlat"))
from paperstyle import (apply_design_rc, frame_axes_design,             # noqa: E402
                        frame_legend_design, ink_overflow, INK,
                        FIG_W_DESIGN, FIG_H_PAIR, FS_D_X_AXIS,
                        FS_D_Y_AXIS, FS_D_TICK, D_SPINE_LW, D_DATA_LW,
                        D_MARKER_SIZE)
import plot_gdir_bwlat as B                                         # noqa: E402
import plot_queue_bar_knees as K                                    # noqa: E402

# ── the canvas: two frozen design canvases side by side ─────────────────────
FIG_W = FIG_W_DESIGN * 2.0        # 13.2 in
FIG_H = FIG_H_PAIR                # 3.55 in

# ── the two boxes, in figure fractions, MEASURED on this canvas ─────────────
# Both share TOP and BOTTOM so the leaders land level with the rows and the two
# frames read as one strip.  BOTTOM holds a FS_D_TICK tick row over a
# FS_D_TICK x title; TOP is PLOT_STYLE.md s1's 0.04 in plus the ring's overshoot.
# BOTTOM re-measured 2026-09-18 for the 26 pt type (0.64 in at 20 pt spilled
# 0.28 in): 0.976 in, the same row as RSF_PAIR_MARGIN_IN. [C1]
TOP = 1.0 - 0.06 / FIG_H
BOTTOM = 0.976 / FIG_H
# LEFT panel.  L_LEFT has to clear the y title plus the tick labels, both at
# FS_D_TICK: MEASURED by ink_overflow(), 0.082 spilled 0.36 in at 26 pt. [C1]
# L_RIGHT stops the box short of the half-way line so the leaders have
# room; the curve's own data ends well before it.
L_LEFT, L_RIGHT = 0.116, 0.455
# RIGHT panel.  No row labels, so its left margin only holds the "0" tick;
# R_RIGHT is 0.995 because the threads sheets draw no total beside the bar.
R_LEFT, R_RIGHT = 0.560, 0.995
# The gap the leaders cross: 0.105 of 13.2 in = 1.39 in.

# ALL THREE RAISED 2026-09-06 (author: "线加粗一些").  This canvas is included
# at 0.2527, not the 0.505 of a full-column figure (measured at 300 dpi off a
# test compile, log.md s17.5), so the first cut printed the leaders at 0.28 pt
# -- UNDER the 0.4 pt press floor -- and the ring at 0.45.
RING_MS = 19.0          # ring diameter, pt, on the design canvas
RING_LW = 2.6           # -> 0.66 pt printed; the ring is furniture, not data
LEADER_LW = 2.0         # -> 0.51 pt.  Still thinner than P_DATA_LW, which went
                        # 2.0 -> 2.8 on the same day, so a leader can never be
                        # read as a curve; six of them cross and must stay
                        # quieter than the data.
LEADER_ALPHA = 0.95
# The curve prints at the Path 1 weight (HOST_LW = D_DATA_LW, marker one step
# under the family size), not plot_gdir_bwlat's x 1.4 standalone cut. [C2]
CURVE_LW = D_DATA_LW
CURVE_MS = D_MARKER_SIZE / 1.3
# Path 4's key goes upper left (author, 2026-09-18), not the standalone
# sheet's lower right; Path 2 keeps the family corner search. [C3]
PAIR_LEGEND_ORDER = {4: ("upper left",)}


def select(path):
    """Point plot_queue_bar_knees at this path's threads freeze.

    Its module globals ARE its arguments -- that is how its own __main__ drives
    it -- so a composing caller sets them the same way.
    """
    K.DATA_CSV = "segments_path%d_threads.csv" % path
    K.STEM = "selfload_pair_path%d" % path
    B.P_DATA_LW, B.P_MS = CURVE_LW, CURVE_MS   # read at call time by _plot_curve
    if path == 4:
        # Both source columns measure TOR residency, filtered by RRQ/WBQ
        # request class. They are not RxC ingress-queue measurements.
        remote_tor = ("Remote TOR", K.SEG["home_rrq"][1], None, "white")
        for key in ("home_rrq", "home_wbq"):
            K.SEG[key] = remote_tor
    # THICKER BARS, HELD HOME BLOCKS, 2026-09-10 (author: "bar 都粗一点,
    # Home RRQ Home WBQ 不变, 这样能体现出后面几个 queue 的时间在 tor 时间
    # 之内").  Both knobs are plot_queue_bar_knees globals that default to
    # no-op, and they are set HERE rather than there so the five standalone
    # sheets keep the geometry they were signed off with -- the author named
    # these two PDFs.  The reasoning and the measured heights are in that
    # module, beside the globals.
    K.BAR_ROW_MIN = K.BAR_CEIL              # the bar takes the whole row
    K.NESTED_HOLD_ROWS = 0.72               # what the bar took before
    K.NESTED_HOLD_KEYS = ("home_rrq", "home_wbq")


def cross_check(rows, series, tkey):
    """The bar's rung must be ON the curve it points at, or the leader lies.

    The two `data/` freezes are separate files from one run; if one is
    re-extracted and the other is not, this is where it shows.
    """
    by_label = {}
    for spec, pts in series:
        by_label[spec["label"]] = pts
    for label, rec in rows:
        m = rec["meta"]
        x, y = float(m["load_gb_s"]), float(m[tkey])
        pts = by_label.get(label)
        assert pts is not None, (
            "the queue split has a `%s` bar and the bw-lat panel draws no such "
            "curve -- one of the two freezes moved" % label)
        near = min(pts, key=lambda p: abs(p[0] - x))
        # 0.15 ns, not 0: the bw-lat freeze rounds `y_mean_ns` to one decimal
        # (509.4) where the segments freeze keeps two (509.45).  Anything past
        # that rounding is two different runs, which is what this catches.
        assert abs(near[0] - x) < 0.05 and abs(near[1] - y) < 0.15, (
            "bar `%s` at %.2f GB/s / %.2f ns is not on the drawn curve "
            "(nearest point %.2f / %.2f): the segments CSV and the bw-lat CSV "
            "are not the same freeze" % (label, x, y, near[0], near[1]))


PEAK_OFFSETS = {"host_rd": (4, 41), "host_nt": (-46, -25)}


def draw(path, out_png=True):
    apply_design_rc()
    select(path)
    bars = K.load()
    tkey = K.tick_key(bars)
    fig = plt.figure(figsize=(FIG_W, FIG_H))
    axL = fig.add_axes([L_LEFT, BOTTOM, L_RIGHT - L_LEFT, TOP - BOTTOM])
    axR = fig.add_axes([R_LEFT, BOTTOM, R_RIGHT - R_LEFT, TOP - BOTTOM])

    # ── left: the bw-lat panel, drawn by its own script's primitives ────────
    note = {}
    series = B.load_path(path, note)
    if path == 4:
        series = [(spec, pts) for spec, pts in series if spec["key"] != "host_wr"]
    all_y = [v for _s, pts in series for pt in pts for v in (pt[2], pt[3])]
    ylo, yhi, yt = B.y_window(all_y)
    handles, drawn, xs_all = [], [], []
    for spec, pts in series:
        handles.append(B._plot_curve(axL, spec, pts))
        drawn += B._ink_samples(pts)
        xs_all += [pt[0] for pt in pts]
    xlo, xhi, xt = B.x_window(xs_all, "load")
    if path == 4:
        # 0..120, 2026-09-18 (author: "x轴改成0-120 这样图就和 path2 类似了"):
        # the fitted window is 0..150 and the 96 GB/s knee sat in the middle;
        # at 0..120 it sits near the right spine, as Path 2's 135 does in 0..150.
        xlo, xhi, xt = 0.0, 120.0, [0.0, 40.0, 80.0, 120.0]
    axL.set_xlim(xlo, xhi)
    axL.xaxis.set_major_locator(FixedLocator(xt))
    axL.xaxis.set_major_formatter(FuncFormatter(B.fmt_tick))
    axL.set_yscale("log", base=2)
    axL.set_ylim(ylo, yhi)
    axL.yaxis.set_major_locator(FixedLocator(yt))
    axL.yaxis.set_minor_locator(NullLocator())
    axL.yaxis.set_major_formatter(FuncFormatter(B.fmt_tick))
    axL.set_xlabel("Self-Load BW (GB/s)", fontsize=FS_D_X_AXIS)
    axL.set_ylabel("Latency (ns)", fontsize=FS_D_Y_AXIS)
    frame_axes_design(axL)

    # ── right: the queue split, drawn by its own script ─────────────────────
    rows = K.draw(ax=axR, no_labels=True)
    frame_axes_design(axR, grid_axis="x")

    # ── the rings and the leaders ───────────────────────────────────────────
    cross_check(bars, series, tkey)
    colour = {spec["label"]: spec["color"] for spec, _ in series}
    connectors = []
    for label, row_y, meta in rows:
        x, y = float(meta["load_gb_s"]), float(meta[tkey])
        c = colour.get(label, INK)
        axL.plot([x], [y], marker="o", ms=RING_MS, mfc="none", mec=INK,
                 mew=RING_LW, ls="none", zorder=9, clip_on=False)
        cp = ConnectionPatch(xyA=(x, y), coordsA=axL.transData,
                             xyB=(0.0, row_y), coordsB=axR.transData,
                             color=c, lw=LEADER_LW, alpha=LEADER_ALPHA,
                             zorder=1, clip_on=False,
                             shrinkA=RING_MS * 0.5 + 1.0, shrinkB=0.0)
        fig.add_artist(cp)
        connectors.append(cp)

    # The legend is placed AFTER the boxes are final, as in the standalone
    # panel: place_legend() searches the corners against the ink it was given.
    # THE COLUMN COUNT IS SEARCHED TOO SINCE 2026-09-08 (place_legend_shape).
    # It was min(3, n); at PLOT_STYLE.md s2's shared 20.0 pt a three-column
    # block is wider than THIS panel -- 4.92 in against the standalone sheet's
    # 6.6 -- so it hung past the left panel's right spine and into the gap the
    # leaders cross.  The shape is move 1 and costs nothing; the size is not
    # available to spend.
    B.place_legend_shape(fig, axL, handles, drawn, (3, 2, 1),
                         kw=B.LEGEND_KW_PATH_D,
                         order=PAIR_LEGEND_ORDER.get(path, B.LEGEND_CORNERS),
                         pad_pt=8.0, frame=frame_legend_design)
    B.corner_zero(fig, axL, *axL.get_ylim(), first_tick=yt[0], scale=2.0,
                  lw=D_SPINE_LW)

    if path == 4:
        # Maximize the bandwidth (x), not the latency (y). Both maxima are
        # already ringed queue-breakdown points, so retain those rings and
        # use short leaders for the new values. Offsets are in design points.
        offsets = PEAK_OFFSETS
        peak_labels = []
        for spec, pts in series:
            x, y, _lo, _hi = max(pts, key=lambda point: point[0])
            annotation = axL.annotate(
                f"{x:.1f}", (x, y), xytext=offsets[spec["key"]],
                textcoords="offset points",
                ha="left" if offsets[spec["key"]][0] > 0 else "right", va="center",
                fontsize=FS_D_TICK, color=spec["color"], zorder=10,
                arrowprops=dict(arrowstyle="-", color=spec["color"],
                                lw=1.5, shrinkA=2, shrinkB=RING_MS / 2 + 1))
            peak_labels.append(annotation)
            print(f"  {spec['label']}: max BW {x:.4f} GB/s at {y:.1f} ns")
        fig.canvas.draw()
        renderer = fig.canvas.get_renderer()
        boxes = [Text.get_window_extent(a, renderer) for a in peak_labels]
        frame = axL.get_window_extent(renderer)
        legend = axL.get_legend().get_window_extent(renderer)
        for annotation, box in zip(peak_labels, boxes):
            assert frame.contains(box.x0, box.y0) and frame.contains(box.x1, box.y1)
            assert not box.overlaps(legend), "Peak BW label overlaps legend"
            for connector in connectors:
                line = connector.get_transform().transform_path(connector.get_path())
                assert not line.intersects_bbox(box, filled=False), f"Peak BW label {annotation.get_text()} crosses queue connector"
            assert not any(box.contains(px, py) for px, py in axL.transData.transform(drawn)), "Peak BW label covers curve"
        assert not boxes[0].overlaps(boxes[1]), "Peak BW labels overlap"

    bad = ink_overflow(fig)
    if bad:
        print("  INK OVERFLOW: %s" % bad)
    out = os.path.join(HERE, "selfload_pair_path%d.pdf" % path)
    fig.savefig(out)
    if out_png:
        fig.savefig(out.replace(".pdf", ".png"), dpi=200)
    plt.close(fig)
    w, h = fig.get_size_inches()
    assert (round(w, 3), round(h, 3)) == (round(FIG_W, 3), round(FIG_H, 3))
    print("wrote %s (%d leaders, %.2f x %.2f in, overflow=%d)"
          % (os.path.relpath(out, PLOTS), len(rows), w, h, len(bad)))
    return len(bad)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--path", type=int, choices=[2, 4], default=None)
    a = ap.parse_args()
    bad = 0
    for p in ([a.path] if a.path else [2, 4]):
        bad += draw(p)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
