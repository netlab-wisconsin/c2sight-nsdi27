#!/usr/bin/env python3
"""plot_ws_merged -- the section-4 opener as ONE panel: latency on the left
axis, achieved bandwidth on the right axis, against working-set size.

File:        doc/writing/plots/overview/ws_hierarchy/plot_ws_merged.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    A CANDIDATE merge of the ws_hierarchy pair (author 2026-09-06: "这两张图你
    尝试合在一起。左边是latency 轴，右边是achieved bw轴").  It reads the same
    frozen data/ as plot_ws_hierarchy.py and draws the same eight series; only
    the layout differs, so the two scripts can be compared point for point.

    Encoding, and this is the whole difficulty of the merge:
      requester  = colour + marker, the registered §C2 set, unchanged
                   (IntraC blue o, InterC brown s, InterD green ^, InterC/D
                   gold X)
      quantity   = LINE STYLE: latency solid, bandwidth dashed
    The pair used the dash as a per-series channel (InterC and InterC/D
    dashed); merged, the dash has to carry the quantity instead, because a
    reader must know which axis a curve belongs to before anything else.
    Identity survives on colour + marker, which is the pairing the palette
    validator signed off (log.md §3: the green/brown protan ΔE 8.0 is legal
    "靠 marker").

    The two y axes are TICK-ALIGNED on purpose: the left log10 ticks
    1/10/100/1000 and the right log2 ticks 8/64/512/4096 land on the same four
    fractions of the box, so ONE horizontal grid serves both axes.  Without
    that a twin-axis figure needs two sets of gridlines at different heights,
    which is unreadable.  F_LO/F_HI below set those fractions and the limits
    are back-solved from them; assert_aligned() re-checks it at render time.

    Two legend variants, because the merge has no corner big enough for the
    design block's 22 pt legend:
      "above"  6 entries in one row ABOVE the plot box (4 requesters + the
               two quantity cues).  Costs 0.45 in of canvas height.
      "inset"  4 requester entries as a 2x2 box in the lower-right window,
               at a reduced size; the solid/dashed cue lives in the caption.
    Rendered side by side for the author to choose; see log.md.

    Reads ONLY data/.  Style: PLOT_STYLE.md via paperstyle.py, design block
    (apply_design_rc / frame_axes_design / frame_legend_design, FS_D_*, D_*).

Usage:
    python3 doc/writing/plots/overview/ws_hierarchy/plot_ws_merged.py
"""
from __future__ import annotations

import csv
import math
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
                        LEGEND_KW, INK, FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS, FS_D_LEGEND,
                        FS_D_INPLOT, D_TOP_PAD_IN, D_BOTTOM_PAD_IN,
                        D_DATA_LW, D_MARKER_SIZE)

# -- the palette (PLOT_STYLE.md §C2, registered; do not re-pick) ----------------
STYLE = {
    # label      (colour,    marker, source table)
    "IntraC":   ("#236292", "o", "host"),
    "InterC":   ("#924239", "s", "host"),
    "InterD":   ("#468f63", "^", "device"),
    "InterC/D": ("#bd8a20", "X", "device"),
}
ORDER = ["IntraC", "InterC", "InterD", "InterC/D"]

# quantity channel: the dash pattern, in POINTS on the design canvas (prints
# halved).  Latency is the solid one because it is the panel the section reads
# first (§4.1 is a latency breakdown).
DASH_LAT = None
DASH_BW = (6.0, 2.6)
# matplotlib scales a dash pattern by the LINE WIDTH, so DASH_BW is drawn as
# (12.0, 5.2) pt at D_DATA_LW 2.0.  A legend handle is handlelength x fontsize
# long, so at 20 pt type the handle has to be >= 1.2 font units before a second
# dash even starts -- below that the "BW" key prints as ONE solid rule and is
# indistinguishable from the "Latency" key, which kills the figure's whole
# quantity encoding (PLOT_STYLE.md §5b names this trap).  The compact variant
# cannot afford a 1.2 handle (it would run past the plot box), so its two
# quantity handles get their own SHORTER dash, in the same 2.3:1 dash:gap ratio
# as the data: drawn (7.2, 3.2) pt, which shows two full dashes in a 19 pt
# handle.  Texture, not length, is what the reader matches.
DASH_BW_HANDLE = (3.6, 1.6)
# A marker at every rung hides the line, and the line is what carries the
# quantity here.  Measured on the first render (log.md sM2): with 23-25 rungs
# per series and ms 8.5 the dash never shows.  So the two families mark
# alternate rungs -- latency the even ones, bandwidth the odd ones -- which
# also stops the four curves from stacking markers on one x.  A rung whose
# gate failed is ALWAYS marked, subsample or not: the hollow marker is a
# data-quality flag, not decoration.
MARK_LAT = (0, 2)
MARK_BW = (1, 2)

# -- axes ----------------------------------------------------------------------
X_LO, X_HI = 2400.0, 6.5e8
X_TICKS = [4096, 65536, 1048576, 16 * 1024 ** 2, 256 * 1024 ** 2]
X_TICK_LABELS = ["4K", "64K", "1M", "16M", "256M"]

# The tick fractions both axes are pinned to.  0.075 / 0.925 measured: the
# lowest datum (host L1D 1.25 ns, device clamp 8.13 GB/s) then sits at ~0.08
# and the highest (device far miss 914 ns, 32-core L1D 4229 GB/s) at ~0.93, so
# the data fills the box and no tick label touches a spine.
F_LO, F_HI = 0.075, 0.925       # the "above" variant; "compact" overrides F_HI
LAT_TICKS = [1.0, 10.0, 100.0, 1000.0]          # log10, one decade apart
LAT_TICK_LABELS = ["1", "10", "100", "1000"]
BW_TICKS = [8.0, 64.0, 512.0, 4096.0]           # log2, three octaves apart
BW_TICK_LABELS = ["8", "64", "512", "4096"]


def solve_lim(t_lo, t_hi, base, f_hi=None):
    """Limits that put t_lo at F_LO and t_hi at f_hi of the box (log `base`)."""
    f_hi = F_HI if f_hi is None else f_hi
    a, b = math.log(t_lo, base), math.log(t_hi, base)
    span = (b - a) / (f_hi - F_LO)
    lo = a - F_LO * span
    return base ** lo, base ** (lo + span)


def limits(f_hi):
    return (solve_lim(LAT_TICKS[0], LAT_TICKS[-1], 10.0, f_hi),
            solve_lim(BW_TICKS[0], BW_TICKS[-1], 2.0, f_hi))

MS = D_MARKER_SIZE
MEW_X = 2.0
BAND_ALPHA = 0.28
FIG_W = FIG_W_DESIGN

# variant -> (canvas height in, legend spec)
LEGEND_ABOVE_H_IN = 0.80        # two rows at FS_D_LEGEND; measured on every render
# Three layouts were drawn and two survive; the numbers are in log.md sM2.
#   above    the legend in its own strip ABOVE the box.  Data keeps the full
#            box (F_HI 0.925) and the canvas pays 0.80 in for the strip.
#   compact  the frozen 3.55 in canvas: the axes are pushed down (F_HI 0.64)
#            so the legend fits INSIDE the box's top strip.  Costs 23 % of the
#            data height, saves 0.40 in of printed page.
#   inset    REJECTED, kept only as the measurement: the merge's one free
#            window (ws >= 4M, between the 8.1 GB/s device clamp and the host
#            lines) is 2.07 x 0.80 in, and a six-entry two-column legend needs
#            2.48 in at 14 pt -- and PLOT_STYLE.md §2 (2026-09-08) forbids the
#            shrink that was its only escape.  At the shared 20 pt it covers 66
#            points; it writes no PDF, so nothing can \include it.
VARIANTS = {
    "above": dict(height=FIG_H_PAIR + LEGEND_ABOVE_H_IN, legend="above",
                  fs=FS_D_LEGEND, f_hi=0.925,
                  pack=dict(handlelength=1.4, columnspacing=1.1,
                            handletextpad=0.3)),
    # packed down from 1.5 / 0.4 / 0.3 when the legend went 16 -> 20 pt
    # (PLOT_STYLE.md §2, 2026-09-08): at 20 pt the old packing ran 40 px
    # wider than the plot box.  Measured, log.md §9 -- the column gap is
    # the one number that must NOT go with it, or "InterC/D" butts into the
    # BW handle.
    # 2026-09-08 repair (log.md §10): handlelength 0.7 was too short to draw a
    # dash at all, and borderpad/borderaxespad 0.3/0.45 pushed the frame down
    # onto the InterC BW marker.  The handle is bought back out of the two
    # paddings, NOT out of the column gap; the dash is bought with
    # DASH_BW_HANDLE.
    "compact": dict(height=FIG_H_PAIR, legend="incanvas", fs=FS_D_LEGEND, f_hi=0.64,
                    handle_dash=DASH_BW_HANDLE,
                    pack=dict(handlelength=0.95, columnspacing=0.3,
                              handletextpad=0.15, borderpad=0.15,
                              borderaxespad=0.22)),
    "inset": dict(height=FIG_H_PAIR, legend="inset", fs=FS_D_LEGEND, f_hi=0.925,
                  pack=dict(handlelength=1.4, columnspacing=0.9,
                            handletextpad=0.3)),
}

LEVELS_HOST = [("L1D", 4096, 48 * 1024), ("L2", 64 * 1024, 2 * 1024 ** 2),
               ("LLC", 3 * 1024 ** 2, 48 * 1024 ** 2),
               ("DRAM", 96 * 1024 ** 2, 512 * 1024 ** 2)]
LEVELS_DEV = [("HMC", 4096, 256 * 1024), ("DRAM", 384 * 1024, 512 * 1024 ** 2)]

FOOT = ("Solid = latency (left axis): host = one RS core, random pointer ring, median of 3 "
        "reps x 16 chunks of 1M hops, p25-p75 band; device = RdShared, one outstanding request, "
        "one port.  Dashed = achieved bandwidth (right axis): host = 32 RS cores, hot re-read, "
        "AVX2 sequential, shared window <= 64M and private copies >= 96M; device = RdShared open "
        "loop, two AXI ports.  Prefetchers off throughout.  Hollow device marker: duty < 0.99.  "
        "The two y axes are tick-aligned, so the one grid reads on both.")


def read(name):
    with open(os.path.join(DATA, name), newline="") as f:
        return list(csv.DictReader(f))


def series_lat(rows, label):
    pts = sorted((r for r in rows if r["label"] == label), key=lambda r: int(r["ws_bytes"]))
    return ([int(r["ws_bytes"]) for r in pts], [float(r["ns_median"]) for r in pts],
            [float(r["ns_p25"]) for r in pts], [float(r["ns_p75"]) for r in pts],
            [r["gate"] != "ok" for r in pts])


def series_host_bw(rows, label):
    pts = sorted((r for r in rows if r["label"] == label), key=lambda r: int(r["ws_bytes"]))
    return ([int(r["ws_bytes"]) for r in pts], [float(r["gbs_median"]) for r in pts],
            [r["gate"] != "ok" for r in pts])


def series_dev_bw(rows, label):
    arm = {"InterD": "inter-device", "InterC/D": "inter-socket-device"}[label]
    pts = [r for r in rows if r["arm"] == arm and int(r.get("ports") or 1) == 2]
    pts.sort(key=lambda r: int(r["ws_bytes"]))
    return ([int(r["ws_bytes"]) for r in pts],
            [float(r["mops_median"]) * 64.0 / 1e9 * 1e6 for r in pts],
            [r.get("generator_limited", "0") == "1" for r in pts])


def draw_line(ax, label, xs, ys, hollow, dashes, mark, band=None):
    color, marker, _ = STYLE[label]
    ls = {} if dashes is None else {"dashes": dashes}
    if band is not None and xs:
        lo, hi = band
        ax.fill_between(xs, lo, hi, color=color, alpha=BAND_ALPHA, lw=0, zorder=3)
    ax.plot(xs, ys, color=color, lw=D_DATA_LW, zorder=4, **ls)
    mew = MEW_X if marker == "X" else 0.0
    off, step = mark
    sx = [x for i, (x, h) in enumerate(zip(xs, hollow))
          if not h and i % step == off]
    sy = [y for i, (y, h) in enumerate(zip(ys, hollow))
          if not h and i % step == off]
    hx = [x for x, h in zip(xs, hollow) if h]
    hy = [y for y, h in zip(ys, hollow) if h]
    ax.plot(sx, sy, marker, color=color, ms=MS, lw=0, mew=mew,
            mec=color if marker == "X" else "none", zorder=5)
    ax.plot(hx, hy, marker, mfc="white", mec=color, ms=MS, lw=0, mew=2.0, zorder=5)


def requester_handles():
    hs = []
    for label in ORDER:
        color, marker, _ = STYLE[label]
        hs.append(Line2D([], [], color=color, marker=marker, ms=7.5,
                         lw=D_DATA_LW, mew=MEW_X if marker == "X" else 0.0,
                         mec=color, label=label))
    return hs


def quantity_handles(dash=DASH_BW):
    return [Line2D([], [], color=INK, lw=D_DATA_LW, label="Latency"),
            Line2D([], [], color=INK, lw=D_DATA_LW, dashes=dash, label="BW")]


def legend_handles(ncol, dash=DASH_BW):
    """Six entries, ordered so the ROWS read
         IntraC  InterD  Latency        (ncol 3)
         InterC  InterC/D  BW
    matplotlib fills a legend column-major, so the order depends on ncol."""
    r = requester_handles()
    q = quantity_handles(dash)
    if ncol == 3:
        return r + q                       # cols [0,1] [2,3] [4,5]
    return [r[0], r[1], q[0], r[2], r[3], q[1]]   # cols [0,1,2] [3,4,5]


def assert_aligned(ax, ax2):
    """The two axes' ticks must land on the same fractions of the box."""
    def frac(a, ticks):
        lo, hi = a.get_ylim()
        b = 10.0 if a is ax else 2.0
        s = math.log(hi / lo, b)
        return [(math.log(t / lo, b)) / s for t in ticks]
    fa, fb = frac(ax, LAT_TICKS), frac(ax2, BW_TICKS)
    worst = max(abs(x - y) for x, y in zip(fa, fb))
    print("tick alignment: left %s vs right %s -> worst %.5f"
          % (["%.4f" % v for v in fa], ["%.4f" % v for v in fb], worst))
    if worst > 1e-6:
        raise SystemExit("the two y axes are not tick-aligned")


def fit_right_margin(fig, ax2, pad_in=0.06):
    """fit_left_margin's mirror: back-solve subplots_adjust(right=)."""
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    items = [t for t in ax2.get_yticklabels() if t.get_text()]
    if ax2.yaxis.label.get_text():
        items.append(ax2.yaxis.label)
    x1 = max(i.get_window_extent(r).x1 for i in items)
    w = fig.get_figwidth() * fig.dpi
    shift = (w - pad_in * fig.dpi - x1) / w
    right = fig.subplotpars.right + shift
    fig.subplots_adjust(right=right)
    return right


# the daylight floor the saturation set uses (PLOT_STYLE.md §5b), in inches on
# the design canvas.  "0 points inside" is not enough: a marker parked one pixel
# under the frame passes that test and still reads as a collision.
DAYLIGHT_FLOOR_IN = 0.055


def check_daylight(fig, leg, pts_display):
    """Refuse a legend box that covers a data point (PLOT_STYLE: measured)."""
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    bb = leg.get_window_extent(r)
    inside = [(x, y) for x, y in pts_display
              if bb.x0 <= x <= bb.x1 and bb.y0 <= y <= bb.y1]
    print("legend box %.0f..%.0f x %.0f..%.0f px: %d data points inside"
          % (bb.x0, bb.x1, bb.y0, bb.y1, len(inside)))
    # vertical white under the frame, marker RADIUS subtracted, in design inches
    rad = 0.5 * MS * fig.dpi / 72.0 + 0.5 * D_DATA_LW * fig.dpi / 72.0
    below = [bb.y0 - y - rad for x, y in pts_display
             if bb.x0 <= x <= bb.x1 and y < bb.y0]
    if below:
        d = min(below)
        print("daylight under the legend: %.1f px = %.4f design in (floor %.3f)%s"
              % (d, d / fig.dpi, DAYLIGHT_FLOOR_IN,
                 "" if d / fig.dpi >= DAYLIGHT_FLOOR_IN else "   <-- BELOW FLOOR"))
    return inside


def level_labels(xs, ys, levels, factor, ymax):
    out = []
    for name, lo, hi in levels:
        sel = [(x, y) for x, y in zip(xs, ys) if lo <= x <= hi]
        if not sel:
            continue
        gx = 2 ** (sum(math.log2(x) for x, _ in sel) / len(sel))
        gy = sorted(y for _, y in sel)[len(sel) // 2]
        if gy * factor > ymax * 0.55:
            out.append((name, gx, gy / (factor * 1.6), "top"))
        else:
            out.append((name, gx, gy * factor, "bottom"))
    return out


def draw(variant, annotated):
    spec = VARIANTS[variant]
    H = spec["height"]
    host_l, dev_l = read("host_lat.csv"), read("device_lat.csv")
    host_b, dev_b = read("host_bw.csv"), read("device_bw.csv")

    lat_ylim, bw_ylim = limits(spec["f_hi"])
    fig, ax = new_figure("design", height=H)
    ax2 = ax.twinx()
    top_pad = D_TOP_PAD_IN + (LEGEND_ABOVE_H_IN if spec["legend"] == "above" else 0.0)
    fig.subplots_adjust(left=0.115, right=0.90,
                        top=1 - top_pad / H, bottom=D_BOTTOM_PAD_IN / H)

    ax.set_xscale("log", base=2)
    ax.set_yscale("log", base=10)
    ax2.set_yscale("log", base=2)
    ax.set_xlim(X_LO, X_HI)
    ax.set_ylim(*lat_ylim)
    ax2.set_ylim(*bw_ylim)

    labels = []
    for label in ORDER:
        rows = host_l if STYLE[label][2] == "host" else dev_l
        xs, med, lo, hi, hollow = series_lat(rows, label)
        draw_line(ax, label, xs, med, hollow, DASH_LAT, MARK_LAT, band=(lo, hi))
        if annotated and label == "IntraC":
            labels += [(t, x, y, va, ax) for t, x, y, va in
                       level_labels(xs, med, LEVELS_HOST, 1.5, lat_ylim[1])]
        if annotated and label == "InterD":
            labels += [(t, x, y, va, ax) for t, x, y, va in
                       level_labels(xs, med, LEVELS_DEV, 1.5, lat_ylim[1])]
    for label in ORDER:
        if STYLE[label][2] == "host":
            xs, med, hollow = series_host_bw(host_b, label)
        else:
            xs, med, hollow = series_dev_bw(dev_b, label)
        draw_line(ax2, label, xs, med, hollow, DASH_BW, MARK_BW)

    ax.set_xticks(X_TICKS)
    ax.set_xticklabels(X_TICK_LABELS, fontsize=FS_D_TICK)
    ax.set_yticks(LAT_TICKS)
    ax.set_yticklabels(LAT_TICK_LABELS, fontsize=FS_D_TICK, ha="right", va="center")
    ax2.set_yticks(BW_TICKS)
    ax2.set_yticklabels(BW_TICK_LABELS, fontsize=FS_D_TICK, ha="left", va="center")
    ax.minorticks_off()
    ax2.minorticks_off()
    ax.set_xlabel("Working Set (B)", fontsize=FS_D_X_AXIS, color=INK, labelpad=3)
    ax.set_ylabel("Latency (ns)", fontsize=FS_D_Y_AXIS, color=INK, labelpad=3)
    ax2.set_ylabel("Achieved BW (GB/s)", fontsize=FS_D_Y_AXIS, color=INK, labelpad=6)
    assert_aligned(ax, ax2)

    # the grid comes from ax ONLY: ax2's ticks sit on the same four heights,
    # so a second set would draw four more lines in the same places.
    ax2.grid(False)

    # the shared shell first, then the variant's own packing ON TOP of it --
    # a duplicate keyword in the legend() call itself is a TypeError, so a
    # variant that wants its own borderpad/borderaxespad has to override here.
    dash = spec.get("handle_dash", DASH_BW)
    kw = dict(LEGEND_KW)
    kw.update(labelspacing=0.25, borderpad=0.3,
              borderaxespad=0.45 if spec["legend"] == "incanvas" else 0.0)
    kw.update(spec["pack"])
    if spec["legend"] in ("above", "incanvas"):
        # three columns x two rows: six entries in one row measured 8.78 in
        # wide at 20 pt, and the box is 5.6 -- see log.md sM2
        leg = ax2.legend(handles=legend_handles(3, dash), fontsize=spec["fs"],
                         ncol=3,
                         loc="lower center" if spec["legend"] == "above" else "upper center",
                         bbox_to_anchor=(0.5, 1.01) if spec["legend"] == "above" else None,
                         **kw)
    else:
        # the ONE window the merge leaves: ws >= 4M, between the device
        # bandwidth clamp (8.1 GB/s) and the host LLC/DRAM lines.  Anchored,
        # not loc="lower right" -- that corner is the clamp line.
        leg = ax2.legend(handles=legend_handles(2, dash), fontsize=spec["fs"],
                         ncol=2, loc="center right", bbox_to_anchor=(0.99, 0.245),
                         **kw)
    frame_legend_design(leg)

    if annotated:
        foot_lines = textwrap.wrap(FOOT, 100)
        foot_h = len(foot_lines) * 8.5 * 1.45 / 72.0 + 0.16
        title_h = 0.34
        fig.set_figheight(H + foot_h + title_h)
        fig.subplots_adjust(top=1 - (title_h + top_pad) / fig.get_figheight(),
                            bottom=(foot_h + D_BOTTOM_PAD_IN) / fig.get_figheight())
        fig.text(0.03, 1 - 0.10 / fig.get_figheight(),
                 "Latency and hot re-read bandwidth vs working set (merged, %s legend)" % variant,
                 fontsize=12.0, color=INK, fontweight="semibold", ha="left", va="top")
        fig.text(0.03, 0.012, "\n".join(foot_lines), fontsize=8.5, color="#555555",
                 ha="left", va="bottom", linespacing=1.45)
        for text, x, y, va, owner in labels:
            owner.annotate(text, (x, y), fontsize=FS_D_INPLOT, color=INK, ha="center",
                           va=va, zorder=6, bbox=dict(fc="white", ec="none", pad=0.4))

    frame_axes_design(ax, secondary=(ax2,))
    fit_left_margin(fig, ax, pad_in=0.06)
    fit_right_margin(fig, ax2, pad_in=0.06)

    # daylight, measured in display space so both axes' points count
    pts = []
    fig.canvas.draw()
    for a, series in ((ax, "lat"), (ax2, "bw")):
        for label in ORDER:
            if series == "lat":
                rows = host_l if STYLE[label][2] == "host" else dev_l
                xs, med = series_lat(rows, label)[0:2]
            elif STYLE[label][2] == "host":
                xs, med = series_host_bw(host_b, label)[0:2]
            else:
                xs, med = series_dev_bw(dev_b, label)[0:2]
            pts += [tuple(a.transData.transform((x, y))) for x, y in zip(xs, med)]
    covered = check_daylight(fig, leg, pts)
    if spec["legend"] != "above":
        bb, ab = leg.get_window_extent(fig.canvas.get_renderer()), ax.get_window_extent(
            fig.canvas.get_renderer())
        out = round(max(ab.x0 - bb.x0, bb.x1 - ab.x1, ab.y0 - bb.y0, bb.y1 - ab.y1), 1)
        print("legend %.1f x %.1f px in a %.1f x %.1f px plot box; slack L%.1f R%.1f T%.1f"
              % (bb.width, bb.height, ab.width, ab.height,
                 bb.x0 - ab.x0, ab.x1 - bb.x1, ab.y1 - bb.y1))
        print("legend vs plot box: overhangs by %.1f px (<=0 fits)" % out)
        if out > 0:
            print("WARNING: the in-box legend is wider/taller than the plot box")

    over = ink_overflow(fig)
    if over:
        print("INK OVERFLOW:", over)
    stem = "ws_merged_" + variant
    if annotated:
        p = os.path.join(HERE, stem + "_annotated.png")
        fig.savefig(p, dpi=300)
        print("wrote", p)
    else:
        # the rejected variant leaves no PDF -- nothing that could be \included
        for ext in (("png",) if variant == "inset" else ("pdf", "png")):
            p = os.path.join(HERE, "%s.%s" % (stem, ext))
            fig.savefig(p, dpi=300)
            print("wrote", p)
        print("canvas %.3f x %.3f in" % (fig.get_figwidth(), fig.get_figheight()))
        if covered:
            print("WARNING: legend covers %d points" % len(covered))
    plt.close(fig)


def main():
    apply_design_rc()
    for f_hi in (0.925, 0.64):
        (a, b), (c, d) = limits(f_hi)
        print("F_HI %.3f -> LAT_YLIM (%.4f, %.1f)  BW_YLIM (%.4f, %.1f)"
              % (f_hi, a, b, c, d))
    for variant in VARIANTS:
        for annotated in (False, True):
            draw(variant, annotated)


if __name__ == "__main__":
    main()
