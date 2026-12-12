#!/usr/bin/env python3
"""
plot_gdir_bwlat -- latency of a GDir-resolved read (a line no cache holds) as
same-kind self-load drives the path to its ceiling.

THE PATH FIGURES (the paper uses path2_bwlat):
    path2_bwlat, path4_bwlat   design canvas, one panel each
    path24_bwlat               the two side by side (a layout variant)
  x = Self-Load BW (GB/s); y = the probe's MEAN latency (log2) with a
  sample-level p25-p75 I-bar.  Colour = the operation / requester, marker =
  the path, fill = host (filled) / device (hollow), dash = read / write.
  Path 2 also draws dashed guides to each curve's peak and puts the peak
  values on the axes in the curve's colour.

THE LEGACY PER-PANEL FIGURES (--legacy-panels / --panel): ten print-size
figures, gdir_<panel>_{load,dose}, superseded but still renderable.

Design doc:   doc/specs/2026-08-21-gdir-bwlat-ds.zh.md
Results:      doc/opened_issues/gdir_bw_lat/README.md
Reads ONLY the frozen CSVs under data/.

Usage:
  python3 plot_gdir_bwlat.py                       # path2, path4, path24
  python3 plot_gdir_bwlat.py --path 2              # one path figure
  python3 plot_gdir_bwlat.py --legacy-panels       # also the ten legacy figures
  python3 plot_gdir_bwlat.py --panel hdm --kind dose [C1]
"""

import argparse
import csv
import json
import math
import os
import subprocess
import sys
import textwrap

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.lines import Line2D
import matplotlib.patheffects as pe                                # noqa: E402
from matplotlib.patches import Rectangle                           # noqa: E402
from matplotlib.ticker import FixedLocator, FuncFormatter, NullLocator  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))    # doc/writing/plots
from paperstyle import (apply_paper_rc, apply_design_rc, new_figure,  # noqa: E402
                        fit_bottom_margin, FS_D_TICK,
                        frame_axes, frame_axes_design, frame_legend_design,
                        fit_left_margin, fit_right_margin, ink_overflow,
                        LEGEND_KW_TIGHT, INK,
                        FS_AXIS, FS_ANNOT, SPINE_LW, FIG_H_IN,
                        TOP_PAD_IN, DATA_LW, MARKER_SIZE, MARKER_EDGE_LW,
                        FIG_W_DESIGN, FIG_H_PAIR, FS_D_X_AXIS, FS_D_Y_AXIS,
                        FS_D_LEGEND,
                        FS_D_ANNOT, D_SPINE_LW, D_DATA_LW, D_MARKER_SIZE,
                        D_MARKER_EDGE_LW, D_TOP_PAD_IN, D_BOTTOM_PAD_IN)

DATA = os.path.join(HERE, "data")
OUT = HERE

# ════════════════════════════════════════════════════════════════════════════
# PARAMETERS: THE PATH FIGURES (edit here)
# ════════════════════════════════════════════════════════════════════════════

# ── canvas and ink: the frozen design canvas [C3] [C4]
P_FIG_W = FIG_W_DESIGN
P_FIG_H = FIG_H_PAIR
P_DATA_LW = D_DATA_LW * 1.4      # curve width (heavier ink, 2026-09-06)
P_MS = D_MARKER_SIZE
P_MEW = D_MARKER_EDGE_LW
CAP_PT = 1.2                     # I-bar cap, print size; the design canvas doubles it
P_CAP_PT = CAP_PT * 2.0
P_ELW = 3.0                      # the p25/p75 I-bar; 1.6 until 2026-09-17 (author: too thin)
P_ANN_WRAP = 54                  # annotated render: chars per 6.6 in line
PAD_IN = 0.06                    # canvas edge -> outermost ink (margin fits)

# ── line styles [C5] [C6]
WR_DASH = (0, (2.4, 1.3))        # write
NT_DASH = (0, (1.0, 1.1))        # NT write (a third host curve needs a third dash)
# White halo under a series that touches another: a legibility device. [C14] [C15]
HALO_LW = 2.0                    # extra width (pt) of the white stroke, print size
P_HALO_LW = HALO_LW * 2.0        # the same printed stroke on the design canvas

# ── legend [C7] [C8]
LEGEND_KW_PATH = dict(LEGEND_KW_TIGHT, handlelength=2.4, handletextpad=0.35)
LEG_HANDLE_PT = 38.4             # fixed physical handle length: the dashes stay readable
LEGEND_KW_PATH_D = dict(LEGEND_KW_PATH, fontsize=FS_D_LEGEND,
                        handlelength=LEG_HANDLE_PT / FS_D_LEGEND,
                        handletextpad=0.30, labelspacing=0.15,
                        columnspacing=0.70, borderpad=0.20,
                        borderaxespad=0.30)
PATH2_LEGEND_SIZE = FS_D_LEGEND  # the family size (an x 1.2 enlargement was reverted)
LEGEND_KW_PATH2_D = dict(LEGEND_KW_PATH_D, fontsize=PATH2_LEGEND_SIZE,
                         handlelength=LEG_HANDLE_PT / PATH2_LEGEND_SIZE)
LEGEND_PAD_PT = 8.0              # daylight the legend keeps from any ink
#: the corners place_legend() tries, in order.
LEGEND_CORNERS = ("upper left", "upper right", "lower right", "lower left")
#: per FIGURE (tuple of paths), where its data leaves a hole. [C9]
FIGURE_LEGEND_ORDER = {
    (4,): ("lower right", "upper left", "upper right", "lower left"),
}

# ── the series per path: colour, marker, fill, dash, frozen CSV [C10]
PATH_SERIES = {
    2: [
        dict(key="host_rd", label="Host R", color="#236292", marker="o",
             ls="-", filled=True, kind="hostnopf", csv="selfload_p2_rd.csv"),
        dict(key="dev_rd", label="Dev R", color="#468f63", marker="^",
             ls="-", filled=False, kind="dev",
             csv=os.path.join("unrel_rd", "summary_nc_gdir_interD.csv")),
        dict(key="host_wr", label="Host W", color="#d87495", marker="o",
             ls=WR_DASH, filled=True, kind="hostnopf", halo=True,
             markevery=[0, 4, 8, 12], csv="selfload_p2_wb.csv"),
        # halo_lw 1.2: a thinner white ring around the triangles (2026-09-16). [C11]
        dict(key="host_nt", label="Host NT W", color="#887447", marker="v",
             ls="-", filled=True, kind="hostnopf", halo=True, halo_lw=1.2,
             markevery=[0, 4, 8, 12], csv="selfload_p2_nt.csv"),
        dict(key="dev_wr", label="Dev W", color="#468f63", marker="^",
             ls=WR_DASH, filled=False, kind="dev",
             csv=os.path.join("unrel_rd", "summary_nc_gdir_interD_wr.csv")),
    ],
    4: [
        dict(key="host_rd", label="Host R", color="#924239", marker="s",
             ls="-", filled=True, kind="hostnopf", csv="selfload_p4_rd.csv"),
        dict(key="dev_rd", label="Dev R", color="#bd8a20", marker="D",
             ls="-", filled=False, kind="dev",
             csv=os.path.join("unrel_rd", "summary_nc_gdir_interCD.csv")),
        dict(key="host_wr", label="Host W", color="#d87495", marker="s",
             ls=WR_DASH, filled=True, kind="hostnopf", halo=True,
             markevery=[0, 4, 8, 12], csv="selfload_p4_wb.csv"),
        dict(key="host_nt", label="Host NT W", color="#8c8de6", marker="v",
             ls=NT_DASH, filled=True, kind="hostnopf", halo=True,
             markevery=[0, 4, 8, 12], csv="selfload_p4_nt.csv"),
        dict(key="dev_wr", label="Dev W", color="#bd8a20", marker="D",
             ls=WR_DASH, filled=False, kind="dev",
             csv=os.path.join("unrel_rd", "summary_nc_gdir_interCD_wr.csv")),
    ],
}
#: which series the path figures draw; remove a key here to hide it. [C12]
PATH_SERIES_DRAWN = {"host_rd", "host_wr", "host_nt", "dev_wr"}
#: per path, series hidden on top of that (Host W off on Path 2, 2026-09-13).
PATH_SERIES_HIDDEN = {2: {"host_wr"}}
PATH_TITLE = {2: "Path 2 -- GDir, nobody holds the line, home on the "
                 "requester's own socket",
              4: "Path 4 -- GDir, home across UPI"}
DEV_UNPACED_RUNG = "0"           # repeats the top paced rung; drawn once

# ── Path 2 peak guides and coloured peak tick labels ────────────────────────
PEAK_SERIES = {"host_rd", "host_nt"}
PEAK_GUIDE_LW = 3.0
PEAK_NEAR_X_GBS = 19             # a regular x tick this close to a peak loses its number
PEAK_NEAR_Y_OCT = 0.3            # the same for a y tick, in octaves

# ── the corner zero and the y-spine break [C34] [C35]
CORNER_ZERO_PAD_PT = 18.0        # white between the bottom y tick label and the "0"
CORNER_ZERO_MAX_FRAC = 0.45      # the floor may not lift the first tick past this
INK_STEPS = 12                   # samples per segment and per I-bar

# ════════════════════════════════════════════════════════════════════════════
# PARAMETERS: THE LEGACY PER-PANEL FIGURES (print size)
# ════════════════════════════════════════════════════════════════════════════
# No hue added to the twin's validated set. [C2]
CURVES = {
    "unrel_rd":  dict(label="unrel rd",  color="#52514e", marker="o", ls="-"),
    "unrel_wr":  dict(label="unrel wr",  color="#D55E00", marker="^", ls="-"),
    "shared_rd": dict(label="shared rd", color="#0072B2", marker="s", ls="-"),
    "shared_wr": dict(label="shared wr", color="#D55E00", marker="^", ls="-"),
}
KIND_CURVES = {"load": ["unrel_rd", "unrel_wr"],
               "dose": ["shared_rd", "shared_wr"]}
PANELS = [
    dict(key="intraC", row="gdir_intraC", title="IntraC", host=True,
         what="host probe (LS) reads node-1 DRAM, no cache holds the line"),
    dict(key="interC", row="gdir_interC", title="InterC", host=True,
         what="host probe (LS) reads node-0 DRAM, no cache holds the line"),
    dict(key="hdm", row="gdir_hdm", title="Host->HDM", host=True,
         what="host probe (LS) reads device HDM in host bias"),
    dict(key="interD", row="gdir_interD", title="InterD", host=False,
         what="device port 1 reads node-1 DRAM, no cache holds the line"),
    dict(key="interCD", row="gdir_interCD", title="InterC/D", host=False,
         what="device port 1 reads node-0 DRAM, no cache holds the line"),
]
HINTS = [("nc", "nc", True), ("c", "c", False)]   # (tag, label, filled marker)
LW_BASE = DATA_LW * 1.6          # the structural reference is heavier
ANN_WRAP = 34                    # 6.5 pt chars per 1.634 in line (40 clips)


# ════════════════════════════════════════════════════════════════════════════
# DATA
# ════════════════════════════════════════════════════════════════════════════

def _finite(*v):
    return all(x == x and math.isfinite(x) for x in v)


def fnum(s):
    try:
        return float(s)
    except (TypeError, ValueError):
        return float("nan")


def _band(row, lo_col, hi_col, p50, note):
    """The sample-level p25/p75, or (p50, p50) with a note when the cell kept
    no samples.  NEVER the across-rep pair -- that is a different quantity and
    on the device panels it is the WIDER one, so silently swapping it in would
    make the bar mean two things in one set."""
    if lo_col not in row or hi_col not in row:
        sys.exit("REFUSED: %s/%s missing -- the I-bar is the sample-level "
                 "p25-p75 and there is no fallback" % (lo_col, hi_col))
    if row[lo_col] == "" or row[hi_col] == "":
        note["no_samples"] = note.get("no_samples", 0) + 1
        return p50, p50
    return float(row[lo_col]), float(row[hi_col])


def load_path_series(spec, note):
    """One curve of a path figure -> [(x_gb_s, mean, lo, hi)]; [] when its
    frozen CSV is not there yet.  lo/hi are the sample-level p25/p75 and may
    not bracket the mean."""
    f = os.path.join(DATA, spec["csv"])
    if not os.path.exists(f):
        return []
    pts = []
    for row in csv.DictReader(open(f)):
        if spec["kind"] == "hostnopf":
            if row.get("saturated_target") == "1":
                note["saturated"] = note.get("saturated", 0) + 1
                continue
            x = fnum(row["x_gb_s"])
            # y is the MEAN; a CSV without the column is a stale freeze.
            if "y_mean_ns" not in row:
                raise SystemExit("%s has no y_mean_ns -- re-run "
                                 "extract_selfload_threads.py" % f)
            y = fnum(row["y_mean_ns"])
            lo, hi = fnum(row["y_p25_ns"]), fnum(row["y_p75_ns"])
        else:
            if row["rung"] == DEV_UNPACED_RUNG:
                note["dev_unpaced"] = note.get("dev_unpaced", 0) + 1
                continue
            x = fnum(row["achieved_bw_gb_s_median"])
            if "lat_mean_ns_median" not in row:
                raise SystemExit("%s has no lat_mean_ns_median -- re-run "
                                 "extract_gdir.py" % f)
            y = fnum(row["lat_mean_ns_median"])
            lo, hi = _band(row, "lat_samp_p25_ns", "lat_samp_p75_ns", y, note)
        if not _finite(x, y, lo, hi):
            continue
        pts.append((x, y, lo, hi))
    # Sort by x only for the device curves: a host curve bends back past its knee. [C13]
    if spec["kind"] != "hostnopf":
        pts.sort()
    return pts


def load_path(path, note):
    out = []
    for spec in PATH_SERIES[path]:
        if (spec["key"] not in PATH_SERIES_DRAWN
                or spec["key"] in PATH_SERIES_HIDDEN.get(path, set())):
            note.setdefault("off", []).append(spec["label"])
            continue
        pts = load_path_series(spec, note)
        if pts:
            out.append((spec, pts))
    return out


def series_has(series, path, key):
    """Did @key survive load_path for @path?  (A spec whose frozen CSV is not
    on disk yet is filtered out there.)"""
    return any(sp["key"] == key for sp, _ in series.get(path, []))


def load_host(panel, kind):
    f = os.path.join(DATA, "summary_%s.csv" % panel["row"])
    series, runs, note = {}, {}, {}
    if not os.path.exists(f):
        return series, note, runs
    want = KIND_CURVES[kind]
    for row in csv.DictReader(open(f)):
        k = row["curve"]
        if k not in want:
            continue
        x = (fnum(row["press_cover_median"]) if kind == "dose"
             else fnum(row["press_achieved_gib_s_median"]))
        p50 = fnum(row["co_p50_ns_median"])
        lo, hi = _band(row, "co_samp_p25_ns", "co_samp_p75_ns", p50, note)
        if not _finite(x, p50, lo, hi):
            continue
        series.setdefault(k, []).append((x, p50, lo, hi))
        runs.setdefault(k, set()).update(row["run_ids"].split())
    for k in series:
        series[k].sort()
    return series, note, {k: sorted(v) for k, v in runs.items()}


def load_dev(panel, kind):
    """-> {(curve_key, hint): [(x, p50, lo, hi)]}, notes, across-rep spread."""
    series, note, spread = {}, {}, {}
    sub = "unrel_rd" if kind == "load" else "shared_rd"
    for tag, _lbl, _filled in HINTS:
        f = os.path.join(DATA, sub, "summary_%s_%s.csv" % (tag, panel["row"]))
        if not os.path.exists(f):
            continue
        pts, sp = [], []
        for row in csv.DictReader(open(f)):
            x = (fnum(row["press_cover_median"]) if kind == "dose"
                 else fnum(row["achieved_bw_gb_s_median"]))
            p50 = fnum(row["lat_p50_ns_median"])
            lo, hi = _band(row, "lat_samp_p25_ns", "lat_samp_p75_ns", p50, note)
            if not _finite(x, p50, lo, hi):
                continue
            pts.append((x, p50, lo, hi))
            r25, r75 = fnum(row["lat_p50_ns_p25"]), fnum(row["lat_p50_ns_p75"])
            if _finite(r25, r75):
                sp.append(r75 - r25)
        pts.sort()
        if pts:
            series[(sub, tag)] = pts
            spread[tag] = max(sp) if sp else float("nan")
    return series, note, spread


# ════════════════════════════════════════════════════════════════════════════
# AXES: tick format, windows, the corner zero
# ════════════════════════════════════════════════════════════════════════════

def fmt_tick(v, _pos):
    if v == 0:
        return "0"
    return "%d" % round(v) if v >= 1 else ("%g" % v).lstrip("0")


def _nice_step_down(st):
    """The next smaller 1-2-2.5-5 x 10^k step below @st."""
    k = 10.0 ** math.floor(math.log10(st) - 1e-9)
    m = st / k
    for lower in (5, 2.5, 2, 1):
        if lower < m - 1e-9:
            return lower * k
    return 0.5 * k


def _nice_step(span, want):
    """The 1-2-2.5-5 x 10^k step that gives about @want intervals."""
    raw = span / float(want)
    k = 10.0 ** math.floor(math.log10(raw))
    for m in (1, 2, 2.5, 5, 10):
        if m * k >= raw:
            return m * k
    return 10 * k


def y_window(ys):
    """(lo, hi, ticks) of a log2 y axis ZOOMED to the data: a quarter octave
    under the lowest bar end, 0.35 octave over the highest.  Power-of-two
    ticks when at least three land inside, else a linear 1-2-2.5-5 ladder. [C31]
    """
    lo = 2.0 ** (math.log2(min(ys)) - 0.25)
    hi = 2.0 ** (math.log2(max(ys)) + 0.35)
    pows = [2.0 ** k for k in range(int(math.ceil(math.log2(lo))),
                                    int(math.floor(math.log2(hi))) + 1)]
    if len(pows) >= 3:
        step = max(1, int(math.ceil(len(pows) / 5.0)))
        return lo, hi, pows[::step]

    # Aim at 4 intervals; if fewer than three ticks land, step down one notch. [C32]
    def ladder(st):
        first = math.ceil(lo / st) * st
        out, v = [], first
        while v <= hi + 1e-9:
            out.append(v)
            v += st
        return out
    st = _nice_step(hi - lo, 4)
    ticks = ladder(st)
    if len(ticks) < 3:
        ticks = ladder(_nice_step_down(st))
    return lo, hi, ticks


def x_window(xs, kind):
    """Linear from 0.  The dose axis is FROZEN to 0..1 across every panel --
    coverage is a fraction and the five panels must be read against one another
    -- while the load axis is fitted per panel, because HDM's ceiling is 18
    GiB/s and DRAM's is 128 and one shared box would flatten HDM to nothing."""
    if kind == "dose":
        return 0.0, 1.04, [0.0, 0.25, 0.5, 0.75, 1.0]
    m = max(xs) if xs else 1.0
    st = _nice_step(m * 1.06, 4)
    top = math.ceil(m * 1.06 / st) * st
    return 0.0, top, [i * st for i in range(int(round(top / st)) + 1)]


def _zigzag(fig, x, y, scale=1.0, lw=SPINE_LW):
    """One scale-break mark on the LEFT spine at (x, y), figure coordinates:
    a white rectangle cuts the spine, the zigzag draws over the cut.  @scale
    and @lw carry the print-size mark to the design canvas. [C33]
    """
    fx, fy = 1.0 / fig.get_figwidth(), 1.0 / fig.get_figheight()
    lo, hi = 0.028 * scale, 0.012 * scale
    w, h = 2.4 * hi * fx, 2 * lo * fy
    zx = [x + hi * fx, x - hi * fx, x + hi * fx, x - hi * fx]
    zy = [y - lo * fy, y - (lo / 3.25) * fy, y + (lo / 3.25) * fy, y + lo * fy]
    fig.add_artist(Rectangle((x - w / 2.0, y - h / 2.0), w, h,
                             facecolor=fig.get_facecolor(), edgecolor="none",
                             transform=fig.transFigure, zorder=9))
    fig.add_artist(Line2D(zx, zy, transform=fig.transFigure, color=INK,
                          lw=lw, zorder=10, solid_capstyle="round"))


def corner_zero(fig, ax, ylo, yhi, first_tick, scale=1.0, lw=SPINE_LW):
    """The y-spine break between the origin corner and the first y tick.  The
    single "0" at the corner is the x axis's own first tick label -- x is linear
    and starts at 0, so one "0" names the origin for both axes.  Must run AFTER
    fit_left_margin()."""
    pos = ax.get_position()
    ly = (math.log(first_tick) - math.log(ylo)) / (math.log(yhi) - math.log(ylo))
    _zigzag(fig, pos.x0, pos.y0 + 0.25 * ly * pos.height, scale=scale, lw=lw)


def _tick_label(ax, axis, value, rend):
    """The window extent of @axis's tick label at @value, or None.  Found by
    POSITION, not by list index."""
    labs = (ax.get_xticklabels() if axis == "x" else ax.get_yticklabels())
    for t in labs:
        pos = t.get_position()[0 if axis == "x" else 1]
        if abs(pos - value) <= 1e-9 * max(1.0, abs(value)) and t.get_text():
            return t.get_window_extent(rend)
    return None


def lift_corner_zero(fig, ax, first_tick, pad_pt=CORNER_ZERO_PAD_PT,
                     max_frac=CORNER_ZERO_MAX_FRAC):
    """Lower the y floor until the bottom y tick label clears the corner "0"
    by pad_pt.  Returns True if the floor moved (a legend placed before must
    then be re-placed).  Run after the margin fits. [C36]
    """
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    yb = _tick_label(ax, "y", first_tick, rend)
    xb = _tick_label(ax, "x", 0.0, rend)
    if yb is None or xb is None:
        return False
    px = fig.dpi / 72.0
    need = (xb.y1 + pad_pt * px) - yb.y0        # display px; > 0 = too close
    # A small tolerance, so a gap of exactly pad_pt reads as clear. [C37]
    if need <= 0.05 * px:
        return False
    lo, hi = ax.get_ylim()
    height = ax.get_window_extent(rend).height
    t, h, l = math.log2(first_tick), math.log2(hi), math.log2(lo)
    frac = min(max_frac, (t - l) / (h - l) + need / height)
    ax.set_ylim(2.0 ** ((t - frac * h) / (1.0 - frac)), hi)
    return True


# ════════════════════════════════════════════════════════════════════════════
# LEGEND PLACEMENT: daylight from every inked sample
# ════════════════════════════════════════════════════════════════════════════

def _ink_samples(pts, n=INK_STEPS):
    """Every point a curve inks in data coordinates: the vertices, each I-bar
    along its height, and the polyline between markers (geometric, for the
    log2 y axis).  @pts is [(x, y, lo, hi)] in draw order. [C38]
    """
    out = []
    for x, p50, lo, hi in pts:
        out.append((x, p50))
        if lo > 0 and hi > 0:
            out += [(x, lo * (hi / lo) ** (i / float(n))) for i in range(n + 1)]
        else:
            out += [(x, lo), (x, hi)]
    for (x0, y0, _l0, _h0), (x1, y1, _l1, _h1) in zip(pts, pts[1:]):
        if y0 <= 0 or y1 <= 0:
            continue
        out += [(x0 + (x1 - x0) * i / float(n), y0 * (y1 / y0) ** (i / float(n)))
                for i in range(1, n)]
    return out


def _ink_under(fig, ax, leg, ink_xy, pad_pt=4.0):
    """How many ink samples fall inside the legend box grown by @pad_pt.  0 is
    DAYLIGHT; a small count is a box that clears the ink itself but sits closer
    to it than the pad asks for."""
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    bb = leg.get_window_extent(r)
    pad = pad_pt / 72.0 * fig.dpi
    x0, x1, y0, y1 = bb.x0 - pad, bb.x1 + pad, bb.y0 - pad, bb.y1 + pad
    # transformed after the draw, so the test reads the window just set
    return sum(1 for px, py in ax.transData.transform(ink_xy)
               if x0 <= px <= x1 and y0 <= py <= y1)


def _escapes(fig, ax, leg):
    """How far the legend box leaves the axes, canvas inches (<= 0 = inside). [C39]"""
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    axb = ax.get_window_extent(rend)
    b = leg.get_window_extent(rend)
    return max(axb.x0 - b.x0, b.x1 - axb.x1,
               axb.y0 - b.y0, b.y1 - axb.y1) / fig.dpi


def place_legend_shape(fig, ax, handles, drawn_xy, cands, **kw):
    """place_legend() for each column count in @cands; keep the shape that
    needed the fewest window openings (a box that leaves the axes, or a forced
    placement, ranks last; ties go to the widest shape). [C40]
    """
    lo0, hi0 = ax.get_ylim()
    best = None
    for nc in cands:
        ax.set_ylim(lo0, hi0)
        leg, loc, raised = place_legend(fig, ax, handles, drawn_xy,
                                        ncol=nc, **kw)
        cost = (999 if _escapes(fig, ax, leg) > 0.0
                else 99 if "forced" in loc else raised)
        leg.remove()
        if best is None or (cost, -nc) < best[0]:
            best = ((cost, -nc), nc)
    ax.set_ylim(lo0, hi0)
    return place_legend(fig, ax, handles, drawn_xy, ncol=best[1], **kw)


def place_legend(fig, ax, handles, drawn_xy, ncol=1,
                 kw=LEGEND_KW_TIGHT, order=LEGEND_CORNERS, pad_pt=4.0,
                 frame=None):
    """Try the corners in @order; if none has daylight, open the y window a
    quarter octave on the corner's own side (top for upper, floor for lower)
    and retry, up to 8 times.  Returns (legend, loc, openings). [C41]
    """
    lo0, hi0 = ax.get_ylim()

    def window(loc, grow):
        return ((lo0 / 2.0 ** grow, hi0) if loc.startswith("lower")
                else (lo0, hi0 * 2.0 ** grow))

    for attempt in range(9):                    # [C42]
        for loc in order:
            ax.set_ylim(*window(loc, 0.25 * attempt))
            leg = ax.legend(handles=handles, loc=loc, ncol=ncol, **kw)
            leg.set_zorder(10)
            if frame is not None:
                frame(leg)
            if not _ink_under(fig, ax, leg, drawn_xy, pad_pt=pad_pt):
                return leg, loc, attempt
            leg.remove()
    # Nothing won daylight: the preferred corner at the widest opening. [C43]
    ax.set_ylim(*window(order[0], 3.0))
    leg = ax.legend(handles=handles, loc=order[0], ncol=ncol, **kw)
    leg.set_zorder(10)
    if frame is not None:
        frame(leg)
    n = _ink_under(fig, ax, leg, drawn_xy, pad_pt=pad_pt)
    bare = _ink_under(fig, ax, leg, drawn_xy, pad_pt=0.0)
    return leg, "%s (forced, %d in pad / %d on ink)" % (order[0], n, bare), 5


# ════════════════════════════════════════════════════════════════════════════
# THE PATH FIGURES
# ════════════════════════════════════════════════════════════════════════════

def _plot_curve(ax, spec, pts):
    """One path-figure series: the p25..p75 band, then the curve with its
    markers; returns its legend handle."""
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    # The band is the absolute p25..p75 span about its own midpoint. [C16]
    mid = [0.5 * (p[2] + p[3]) for p in pts]
    half = [0.5 * (p[3] - p[2]) for p in pts]
    mfc = spec["color"] if spec["filled"] else "white"
    halo = spec.get("halo", False)
    # Thinned markers: I-bars only where a marker is kept. [C17]
    keep = spec.get("markevery")
    if keep is not None:
        idx = set(range(len(xs))[keep] if isinstance(keep, slice) else keep)
        mid = [v if i in idx else float("nan") for i, v in enumerate(mid)]
    # The band first (no line, no marker), then the curve on top. [C18]
    ax.errorbar(xs, mid, yerr=half, fmt="none", ecolor=spec["color"],
                capsize=P_CAP_PT, capthick=P_ELW, elinewidth=P_ELW,
                zorder=6 if halo else 4, clip_on=False)
    cont = ax.errorbar(xs, ys, color=spec["color"], lw=P_DATA_LW,
                       ls=spec["ls"], marker=spec["marker"], ms=P_MS,
                       mfc=mfc, mec=spec["color"], mew=P_MEW,
                       markevery=keep, zorder=6 if halo else 4,
                       # the parked rung sits ON the left spine (x = 0)
                       clip_on=False)
    if halo:
        cont.lines[0].set_path_effects(
            [pe.withStroke(linewidth=P_DATA_LW + spec.get("halo_lw", P_HALO_LW),
                           foreground="white")])
    h = Line2D([], [], color=spec["color"], lw=P_DATA_LW, ls=spec["ls"],
               marker=spec["marker"], ms=P_MS, mfc=mfc,
               mec=spec["color"], mew=P_MEW, label=spec["label"])
    if halo:
        h.set_path_effects(
            [pe.withStroke(linewidth=P_DATA_LW + spec.get("halo_lw", P_HALO_LW),
                           foreground="white")])
    return h


def path_footnote(paths, series, note):
    """The annotated render's footnote: only what is ON the canvas, plus a
    line naming the switched-off series."""
    kinds = {sp["kind"] for p in paths for sp, _ in series[p]}
    xdef = []
    if "hostnopf" in kinds:
        xdef.append("host x = the same-class stream's achieved BW "
                    "(GiB/s x 1.0737, host_bw_lat prefetch OFF)")
    if "dev" in kinds:
        xdef.append("device x = TGEN port 0's GB/s")
    bar = []
    # Every host band is sample-level. [C19]
    if any(sp["kind"] == "hostnopf" for p in paths for sp, _ in series[p]):
        bar.append("host across samples")
    if "dev" in kinds:
        bar.append("device across samples")
    lines = []
    for p in paths:
        lines.append("P%d: %s. %s."
                     % (p, ", ".join(sp["label"] for sp, _ in series[p]),
                        "; ".join(xdef)))
    lines.append("y = probe MEAN (p50 kept in the CSV). I-bar: %s. "
                 "Host TSC frame%s."
                 % (", ".join(bar),
                    ", device FPGA frame -- never subtracted"
                    if "dev" in kinds else ""))
    off = sorted(set(note.get("off", [])))
    if off:
        lines.append("Off: %s -- each is a result about its own actor, not "
                     "about this path's queueing (see PATH_SERIES_DRAWN)."
                     % ", ".join(off))
    if "dev" in kinds:
        lines.append("Not drawn: the device RdShared hint (allocation clamp, "
                     "14 000 ns); %d saturated host rung(s); %d unpaced device "
                     "rung(s) that repeat the top paced one."
                     % (note.get("saturated", 0), note.get("dev_unpaced", 0)))
    else:
        # The thread ladder has no saturated rung; say what IS missing. [C20]
        miss = sorted({sp["label"] for p in paths for sp in PATH_SERIES[p]
                       if sp["key"] in PATH_SERIES_DRAWN
                       and sp["key"] not in PATH_SERIES_HIDDEN.get(p, set())
                       and sp["kind"] == "hostnopf"
                       and not series_has(series, p, sp["key"])})
        if miss:
            lines.append("Not drawn: %s -- run not landed yet."
                         % ", ".join(miss))
    out = []
    for l in lines:
        out.extend(textwrap.wrap(l, width=P_ANN_WRAP * len(paths)))
    return out


def _place_legends_and_floor(fig, axes, paths, handles, drawn, first_tick):
    """Place each panel's legend, then lift the floor off the corner "0"; if
    the floor moved, place again (up to 3 rounds; else REFUSE). [C25]
    Returns [(path, loc, openings, ncol)].
    """
    placed = []
    for _round in range(3):
        for ax in axes:
            if ax.get_legend() is not None:
                ax.get_legend().remove()
        placed = []
        for ax, p in zip(axes, paths):
            if not handles[p]:
                continue
            # The column count is measured, not asserted. [C26]
            leg, loc, raised = place_legend_shape(
                fig, ax, handles[p], drawn[p],
                range(min(3, len(handles[p])), 0, -1),
                kw=LEGEND_KW_PATH2_D if paths == [2] else LEGEND_KW_PATH_D,
                order=FIGURE_LEGEND_ORDER.get(tuple(paths), LEGEND_CORNERS),
                pad_pt=LEGEND_PAD_PT, frame=frame_legend_design)
            placed.append((p, loc, raised,                # [C27]
                           getattr(leg, "_ncols", None) or leg._ncol))
        # One axis carries the y tick labels (sharey), so axes[0]'s window is it.
        if not lift_corner_zero(fig, axes[0], first_tick):
            break
    else:
        sys.exit("REFUSED: the bottom y tick (%s) will not clear the corner "
                 "zero within %.2f of the plot height"
                 % (fmt_tick(first_tick, 0), CORNER_ZERO_MAX_FRAC))
    return placed


def _draw_peak_guides(ax, series_p):
    """Path 2: dashed guides from each PEAK_SERIES curve's rightmost point to
    both axes, and the peak values as coloured tick labels; a regular tick
    near a peak keeps its mark and grid line but loses its number. [C28]
    """
    peaks = [(max(pts, key=lambda pt: pt[0]), spec["color"])
             for spec, pts in series_p
             if spec["key"] in PEAK_SERIES]
    for (x, y, *_), color in peaks:
        ax.plot([ax.get_xlim()[0], x], [y, y], color=color,
                linestyle="--", linewidth=PEAK_GUIDE_LW, zorder=1.5)
        ax.plot([x, x], [ax.get_ylim()[0], y], color=color,
                linestyle="--", linewidth=PEAK_GUIDE_LW, zorder=1.5)
    for axis, dim, fmt in [(ax.xaxis, 0, ".1f"),
                           (ax.yaxis, 1, ".0f")]:
        values = {pt[dim]: color for pt, color in peaks}

        def near_peak(v):
            return any(abs(v - peak) < PEAK_NEAR_X_GBS if dim == 0 else
                       abs(math.log2(v / peak)) < PEAK_NEAR_Y_OCT
                       for peak in values if v > 0 or dim == 0)
        regular = set(axis.get_majorticklocs())
        base = [v for v in regular if v not in values]
        ticks = sorted(base + list(values))
        axis.set_major_locator(FixedLocator(ticks))
        axis.set_ticklabels([format(v, fmt) if v in values
                             else "" if near_peak(v)
                             else fmt_tick(v, 0) for v in ticks])
        for v, label in zip(ticks, axis.get_ticklabels()):
            if v in values:
                label.set_color(values[v])
                label.set_fontfamily("Inter")
                label.set_fontweight(500)
                label.set_fontsize(FS_D_TICK)   # the family size
                if dim == 0 and v == min(values):
                    label.set_horizontalalignment("right")
        for tick in axis.get_major_ticks():
            # A peak ON a regular position keeps that position's grey grid line.
            if tick.get_loc() in values and tick.get_loc() not in regular:
                tick.gridline.set_visible(False)


def draw_path_figure(paths, annotated, prov):
    """One panel per path in @paths, sharing one y window, on the design
    canvas (two canvases wide for the merged variant).  The annotated PNG adds
    a title and a footnote above and below the frozen plot height. [C21]
    """
    apply_design_rc()
    note = {}
    series = {p: load_path(p, note) for p in paths}
    if not any(series.values()):
        print("path %s: no data, skipped" % paths)
        return None

    all_y = [v for p in paths for _s, pts in series[p]
             for pt in pts for v in (pt[2], pt[3])]
    ylo, yhi, yt = y_window(all_y)

    # ── canvas (taller only for the annotated render) ───────────────────────
    wrap = P_ANN_WRAP * len(paths)
    foot = path_footnote(paths, series, note) if annotated else []
    title = (textwrap.wrap(" / ".join(PATH_TITLE[p] for p in paths),
                           width=wrap)
             if annotated else [])
    line_in = FS_D_ANNOT * 1.45 / 72.0
    foot_h = (len(foot) * line_in + 0.14) if annotated else 0.0
    title_h = (len(title) * line_in + 0.10) if annotated else 0.0
    fig_w = P_FIG_W * len(paths)
    fig_h = P_FIG_H + foot_h + title_h
    fig, axes = plt.subplots(1, len(paths), figsize=(fig_w, fig_h),
                             sharey=True, squeeze=False)
    axes = list(axes[0])
    fig.subplots_adjust(top=1.0 - (D_TOP_PAD_IN + title_h) / fig_h, right=0.985,
                        bottom=(D_BOTTOM_PAD_IN + foot_h) / fig_h,
                        wspace=0.10 if len(paths) > 1 else 0.2)

    # ── curves and axes ─────────────────────────────────────────────────────
    per_panel = len(paths) > 1        # the merged figure labels entries "P2 ..."
    handles, drawn = {}, {}
    for ax, p in zip(axes, paths):
        xs_all = []
        handles[p], drawn[p] = [], []
        for spec, pts in series[p]:
            h = _plot_curve(ax, spec, pts)
            if per_panel:
                h.set_label("P%d %s" % (p, spec["label"]))
            handles[p].append(h)
            xs_all += [pt[0] for pt in pts]
            drawn[p] += _ink_samples(pts)
        xlo, xhi, xt = x_window(xs_all, "load")
        ax.set_xlim(xlo, xhi)
        ax.xaxis.set_major_locator(FixedLocator(xt))
        ax.xaxis.set_major_formatter(FuncFormatter(fmt_tick))
        ax.set_yscale("log", base=2)
        ax.set_ylim(ylo, yhi)
        ax.yaxis.set_major_locator(FixedLocator(yt))
        ax.yaxis.set_minor_locator(NullLocator())
        ax.yaxis.set_major_formatter(FuncFormatter(fmt_tick))
        ax.set_xlabel("Self-Load BW (GB/s)", fontsize=FS_D_X_AXIS)
        ax.set_title(None)
    axes[0].set_ylabel("Latency (ns)", fontsize=FS_D_Y_AXIS)     # [C22]
    for ax in axes[1:]:
        ax.tick_params(labelleft=False)

    # ── margins first, then legends (the fit narrows the axes) [C23] [C24]
    for ax in axes:
        frame_axes_design(ax)
    fit_left_margin(fig, axes[0], pad_in=PAD_IN)
    fit_left_margin(fig, axes[0], pad_in=PAD_IN)   # twice: the first re-flows
    fit_right_margin(fig, axes[-1], pad_in=PAD_IN)
    fit_bottom_margin(fig, axes[0], pad_in=PAD_IN)
    fit_bottom_margin(fig, axes[0], pad_in=PAD_IN)
    for ax in axes:
        frame_axes_design(ax)
    placed = _place_legends_and_floor(fig, axes, paths, handles, drawn, yt[0])
    ylo_drawn, yhi_drawn = axes[0].get_ylim()

    # ── Path 2 peak guides; the y-spine break everywhere else [C29]
    for ax, p in zip(axes, paths):
        if p == 2:
            _draw_peak_guides(ax, series[p])
    for ax in axes:
        if paths == [2]:
            continue
        corner_zero(fig, ax, *ax.get_ylim(), first_tick=yt[0],
                    scale=2.0, lw=D_SPINE_LW)

    if annotated:
        y = 1.0 - 0.03 / fig_h
        for line in title:
            fig.text(0.015, y, line, ha="left", va="top",
                     fontsize=FS_D_ANNOT, color=INK)
            y -= line_in / fig_h
        y = 0.04 / fig_h
        for line in reversed(foot):
            fig.text(0.015, y, line, ha="left", va="bottom",
                     fontsize=FS_D_ANNOT, color=INK)
            y += line_in / fig_h
    else:
        # The design canvas is frozen: asserted, not trusted.
        assert (round(fig_w, 3), round(fig_h, 3)) \
            == (round(P_FIG_W * len(paths), 3), round(P_FIG_H, 3)), \
            "canvas %.3f x %.3f in is not the frozen design canvas" % (fig_w,
                                                                       fig_h)

    # ── save and report ─────────────────────────────────────────────────────
    over = ink_overflow(fig)
    name = "path%s_bwlat" % "".join(str(p) for p in paths)
    stem = os.path.join(OUT, name + ("_annotated" if annotated else ""))
    if annotated:
        fig.savefig(stem + ".png", dpi=300)
        out = [stem + ".png"]
    else:
        fig.savefig(stem + ".pdf")
        fig.savefig(stem + ".png", dpi=300)
        out = [stem + ".pdf", stem + ".png"]
    plt.close(fig)
    # The report quotes the DRAWN window, and the zoom beside it if different. [C30]
    print("%s: %s | legends %s, ylim %.1f-%.1f%s, ticks %s, ink overflow %d "
          "-> %s"
          % (name, " + ".join("P%d %s" % (p, "/".join(sp["key"]
                                                      for sp, _ in series[p]))
                              for p in paths),
             "; ".join("P%d %s (opened %d/5, %d col)" % t
                       for t in placed),
             ylo_drawn, yhi_drawn,
             "" if abs(ylo_drawn - ylo) < 1e-9 and abs(yhi_drawn - yhi) < 1e-9
             else " (zoom %.1f-%.1f)" % (ylo, yhi),
             [fmt_tick(t, 0) for t in yt], len(over),
             ", ".join(os.path.relpath(o, HERE) for o in out)))
    if over:
        sys.exit("REFUSED: text leaves the canvas: %r" % (over,))
    return dict(paths=paths, curves={p: [sp["key"] for sp, _ in series[p]]
                                     for p in paths},
                legends=[list(t) for t in placed],
                ylim=[ylo_drawn, yhi_drawn], ylim_zoom=[ylo, yhi], yticks=yt,
                dropped=dict(note), files=out)


# ════════════════════════════════════════════════════════════════════════════
# THE LEGACY PER-PANEL FIGURES (print size)
# ════════════════════════════════════════════════════════════════════════════

def footnote(panel, kind, runs, spread, prov):
    lines = []
    if panel["host"]:
        rids = prov.get("host_rows", {}).get(panel["row"], {}) \
                   .get("run_ids_by_curve", {})
        want = KIND_CURVES[kind]
        got = {k: v for k, v in rids.items() if k in want}
        if got:
            lines.append("runs: " + "; ".join("%s = %s" % (k, " ".join(v))
                                              for k, v in sorted(got.items())))
    else:
        d = prov.get("dev_rows", {}).get(panel["row"], {})
        key = "unrel_run" if kind == "load" else "shared_run"
        # strip the redundant dev_gdir_<row>_ prefix: the run id is 46 chars
        # and wraps mid-word three times on a 34-char footnote line
        def short(v):
            return v.replace("dev_gdir_%s_" % panel["row"], "").replace(
                "p2_none_", "p2_")
        lines.append("runs: " + "; ".join(
            "%s = %s" % (t, short(d.get(t, {}).get(key, "?")))
            for t in sorted(d)))
        if kind == "dose" and spread:
            lines.append("across-rep p25-p75 of the cell medians reaches %s ns; "
                         "the I-bar is SAMPLE-level and does not show it."
                         % " / ".join("%.0f" % v for v in spread.values()
                                      if v == v))
    if kind == "load":
        lines.append("x = the pressure's achieved BW on DISJOINT addresses "
                     "(structural load). unrel_rd is salvaged 2026-08-20 data.")
    else:
        lines.append("x = press_cover, the fraction of the probe's lines the "
                     "pressure touched FIRST. Its rate axis would span only "
                     "0-0.55 GiB/s, so the dose is plotted instead.")
    lines.append("rd/wr = the PRESSURE's op; the probe always reads. y = p50 "
                 "per hop, I-bar = sample-level p25-p75 pooled over reps.")
    out = []
    for l in lines:
        out.extend(textwrap.wrap(l, width=ANN_WRAP))
    return out


def draw(panel, kind, annotated, prov):
    """One legacy per-panel figure (print size)."""
    apply_paper_rc()
    spread = {}
    if panel["host"]:
        series, note, runs = load_host(panel, kind)
        items = [(k, CURVES[k], None, pts) for k, pts in series.items()]
        items.sort(key=lambda t: KIND_CURVES[kind].index(t[0]))
    else:
        series, note, spread = load_dev(panel, kind)
        runs = {}
        items = [(k, CURVES[k], h, pts) for (k, h), pts in series.items()]
        items.sort(key=lambda t: t[2])
    if not items:
        print("%s/%s: no data, skipped" % (panel["key"], kind))
        return None

    foot = footnote(panel, kind, runs, spread, prov) if annotated else []
    title = textwrap.wrap("gdir_bw_lat / %s (%s): %s"
                          % (panel["title"], kind, panel["what"]),
                          width=ANN_WRAP) if annotated else []
    line_in = FS_ANNOT * 1.45 / 72.0
    foot_h = (len(foot) * line_in + 0.10) if annotated else 0.0
    title_h = (len(title) * line_in + 0.06) if annotated else 0.0
    fig_h = FIG_H_IN + foot_h + title_h
    fig, ax = new_figure("half", height=fig_h)
    fig.subplots_adjust(top=1.0 - (TOP_PAD_IN + title_h) / fig_h, right=0.955,
                        bottom=(0.30 + foot_h) / fig_h)

    all_x, all_y, drawn, handles = [], [], [], []
    for key, c, hint, pts in items:
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        lo = [p[1] - p[2] for p in pts]
        hi = [p[3] - p[1] for p in pts]
        filled, label = True, c["label"]
        if hint is not None:
            filled = [f for t, _l, f in HINTS if t == hint][0]
            # A device panel's pressure has no rd/wr split: "<mode>, <hint>". [C44]
            label = "%s, %s" % (c["label"].split()[0], hint)
        mfc = c["color"] if filled else "white"
        lw = LW_BASE if key.startswith("unrel") and hint is None else DATA_LW
        ls = c["ls"] if hint in (None, "nc") else "--"
        ax.errorbar(xs, ys, yerr=[lo, hi], color=c["color"], lw=lw, ls=ls,
                    marker=c["marker"], ms=MARKER_SIZE, mfc=mfc,
                    mec=c["color"], mew=MARKER_EDGE_LW, capsize=CAP_PT,
                    capthick=0.5, elinewidth=0.5, zorder=4,
                    # the 0 rung sits ON the left spine; unclipped so its
                    # marker is whole instead of half-hidden by the frame
                    clip_on=False)
        handles.append(Line2D([], [], color=c["color"], lw=lw, ls=ls,
                              marker=c["marker"], ms=MARKER_SIZE, mfc=mfc,
                              mec=c["color"], mew=MARKER_EDGE_LW, label=label))
        all_x += xs
        all_y += [p[2] for p in pts] + [p[3] for p in pts]
        # The whole bar and the whole line count as drawn ink. [C45]
        drawn += _ink_samples(pts)

    xlo, xhi, xt = x_window(all_x, kind)
    ylo, yhi, yt = y_window(all_y)
    ax.set_xlim(xlo, xhi)
    ax.xaxis.set_major_locator(FixedLocator(xt))
    ax.xaxis.set_major_formatter(FuncFormatter(fmt_tick))
    ax.set_yscale("log", base=2)
    ax.set_ylim(ylo, yhi)
    ax.yaxis.set_major_locator(FixedLocator(yt))
    ax.yaxis.set_minor_locator(NullLocator())
    ax.yaxis.set_major_formatter(FuncFormatter(fmt_tick))
    ax.set_xlabel("Third-Party Coverage" if kind == "dose"
                  else "Pressure BW (GB/s)", fontsize=FS_AXIS)
    ax.set_ylabel("Read Latency (ns)", fontsize=FS_AXIS)
    ax.set_title(None)

    frame_axes(ax)
    fit_left_margin(fig, ax)
    fit_left_margin(fig, ax)             # twice: the first move re-flows labels
    frame_axes(ax)
    # after the margins: the legend's clearance is measured in data coordinates
    leg, loc, raised = place_legend(fig, ax, handles, drawn)
    corner_zero(fig, ax, *ax.get_ylim(), first_tick=yt[0])

    if annotated:
        y = 1.0 - 0.02 / fig_h
        for line in title:
            fig.text(0.02, y, line, ha="left", va="top",
                     fontsize=FS_ANNOT, color=INK)
            y -= line_in / fig_h
        y = 0.03 / fig_h
        for line in reversed(foot):
            fig.text(0.02, y, line, ha="left", va="bottom",
                     fontsize=FS_ANNOT, color=INK)
            y += line_in / fig_h

    stem = os.path.join(OUT, "gdir_%s_%s%s"
                        % (panel["key"], kind, "_annotated" if annotated else ""))
    if annotated:
        fig.savefig(stem + ".png", dpi=300)
        out = [stem + ".png"]
    else:
        fig.savefig(stem + ".pdf")
        fig.savefig(stem + ".png", dpi=300)
        out = [stem + ".pdf", stem + ".png"]
    plt.close(fig)
    print("%s/%-4s %d curve(s), legend %s (y opened %d/5), ylim %.1f-%.1f, "
          "yticks %s, no-sample cells %d -> %s"
          % (panel["key"], kind, len(items), loc, raised, ylo, yhi,
             [fmt_tick(t, 0) for t in yt], note.get("no_samples", 0),
             ", ".join(os.path.relpath(o, HERE) for o in out)))
    return dict(curves=[k + ("" if h is None else "/" + h)
                        for k, _c, h, _p in items],
                legend=loc, y_opened=raised, ylim=[ylo, yhi], yticks=yt,
                files=out, no_sample_cells=note.get("no_samples", 0))


# ════════════════════════════════════════════════════════════════════════════
# MAIN
# ════════════════════════════════════════════════════════════════════════════

def check_pdf(path):
    try:
        info = subprocess.check_output(["pdfinfo", path]).decode()
        size = [l for l in info.splitlines() if l.startswith("Page size")]
        fonts = subprocess.check_output(["pdffonts", path]).decode()
        return (size[0].strip() if size else "?"), ("Type 3" in fonts)
    except (OSError, subprocess.CalledProcessError):
        return "pdfinfo unavailable", None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--path", choices=["2", "4", "both", "all"], default="all",
                    help="the PATH figures (work order F8); 'all' renders "
                         "path2, path4 and the merged path24")
    ap.add_argument("--panel", choices=[p["key"] for p in PANELS],
                    help="one of the LEGACY per-panel figures")
    ap.add_argument("--kind", choices=["load", "dose"])
    ap.add_argument("--legacy-panels", action="store_true",
                    help="also re-render the ten superseded per-panel figures")
    a = ap.parse_args()
    prov_path = os.path.join(DATA, "provenance.json")
    prov = json.load(open(prov_path)) if os.path.exists(prov_path) else {}

    results = {}
    want = {"2": [[2]], "4": [[4]], "both": [[2, 4]],
            "all": [[2], [4], [2, 4]]}[a.path]
    for paths in want:
        r = draw_path_figure(paths, annotated=False, prov=prov)
        if r is None:
            continue
        draw_path_figure(paths, annotated=True, prov=prov)
        size, t3 = check_pdf(r["files"][0])
        if t3:
            sys.exit("%s embeds a Type 3 font -- USENIX rejects it"
                     % r["files"][0])
        r["pdf_page_size"] = size
        results["path" + "".join(str(x) for x in paths)] = r

    for p in PANELS:
        if not (a.legacy_panels or a.panel):
            continue
        if a.panel and p["key"] != a.panel:
            continue
        for kind in ("load", "dose"):
            if a.kind and kind != a.kind:
                continue
            r = draw(p, kind, annotated=False, prov=prov)
            if r is None:
                continue
            draw(p, kind, annotated=True, prov=prov)
            size, t3 = check_pdf(r["files"][0])
            if t3:
                sys.exit("%s embeds a Type 3 font -- USENIX rejects it"
                         % r["files"][0])
            r["pdf_page_size"] = size
            results["%s_%s" % (p["key"], kind)] = r
    with open(os.path.join(OUT, "render.json"), "w") as fh:
        json.dump(results, fh, indent=1, sort_keys=True)
    # Each group must be ONE page size, or LaTeX rescales the odd one. [C46]
    for group, want in (
            ("path, design canvas", [k for k in results
                                     if k in ("path2", "path4")]),
            ("merged variant", [k for k in results
                                if k.startswith("path") and k not in
                                ("path2", "path4")]),
            ("legacy, print size", [k for k in results
                                    if not k.startswith("path")])):
        sizes = {results[k]["pdf_page_size"] for k in want}
        print("%d %s figure(s); PDF page size(s): %s"
              % (len(want), group, sizes or "-"))
        if len(sizes) > 1:
            sys.exit("REFUSED: the '%s' set must be ONE page size -- LaTeX "
                     "would rescale the odd one and void every measured "
                     "number" % group)
    return 0


if __name__ == "__main__":
    sys.exit(main())
