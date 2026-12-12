#!/usr/bin/env python3
"""Paper figure knee_counters: which host structure the host working set consumes.

Slot (b) of the snoop-filter float (`fig:chara-sf`), beside ../knee/ (slot a).
Same x axis as (a); y is the rate of two CHA events (SF_EVICTION, LLC_VICTIMS)
summed over the local socket's 34 CHAs, on a log scale.  A red dashed line
marks the device knee: the rung where (a)'s device latency leaves its floor.

Data:    data/knee_counters_paced.csv (default source; extract_knee_counters.py
         owns the reduction from log/).
Output:  knee_counters.{pdf,png}
Canvas:  the design canvas at FIG_H (shared with slot a).
Run:     python3 plot_knee_counters.py [--source chapmon_20260817 --out-dir DIR] [C1]
"""
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.ticker

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))   # doc/writing/plots
from paperstyle import (apply_design_rc, new_figure, frame_axes_design,  # noqa: E402
                        fit_left_margin, fit_bottom_margin, fit_right_margin,
                        center_title_on_canvas, frame_legend_design,
                        check_ink_overflow, read_csv, save_figure, INK,
                        FS_D_TICK, FS_D_INPLOT, FS_D_LEGEND, D_LABEL_PAD,
                        D_DATA_LW, D_MARKER_SIZE, D_MARKER_EDGE_LW, LEGEND_KW)

# ── data sources ─────────────────────────────────────────────────────────────
# A new run is frozen into a NEW file; the paper follows DEFAULT_SOURCE. [C2]
SOURCES = {"chapmon_20260817": "knee_counters.csv",
           "paced": "knee_counters_paced.csv"}
DEFAULT_SOURCE = "paced"
N_RUNGS = 13                   # rows every frozen file must hold

# ── parameters: edit here ────────────────────────────────────────────────────
# series
C_SF = "#236292"               # SF_EVICTION (M+E+S), socket sum
C_LLC = "#a6761d"              # LLC_VICTIMS (all states), socket sum
DATA_LW = 1.2 * D_DATA_LW
DATA_DASH_LLC = (5, 2)
MARKER_MS = D_MARKER_SIZE
MARKER_MEW = D_MARKER_EDGE_LW

# the SF Size reference line: same colour and dashes as slot (a)
C_REF_LINE = "#5a5a5a"
REF_LW = 3.2                   # 1.8 until 2026-09-17 (author: dashed line too thin)
REF_DASHES = (7.0, 2.4, 1.8, 2.4)
SF_CAP_MB = 3.125              # per-CHA = per-core SF capacity, as in (a)

# the device knee: one red vertical line at a rung declared per source [C3]
C_KNEE = "#924239"
KNEE_MB = {"paced": 2.0, "chapmon_20260817": 3.5}
KNEE_LW = DATA_LW              # the figure's claim, not furniture
KNEE_DASHES = (5, 2)

# axes: x identical to slot (a)
X_LIM = (1.35, 4.05)
X_TICKS = [1.5, 2.0, 2.5, 3.0, 3.5, 4.0]
X_MIN_DRAWN = 1.5              # (a) drops the 1.0 / 1.25 rungs; so does this
X_TITLE = "Per-Core Working Set (MB/core)"
Y_TITLE = "CHA Events (/s)"    # one line, unit "/s" (author, 2026-09-16)
# Log y, a tick every two decades. [C4]
Y_LIM = (1.0, 1e10)
Y_TICKS = [1e0, 1e2, 1e4, 1e6, 1e8, 1e10]
SUP = str.maketrans("0123456789", "⁰¹²³⁴⁵⁶⁷⁸⁹")
# A label on every OTHER tick: 1, 10⁴, 10⁸ (author, 2026-09-16). [C5]
Y_LABELS = ["1" if e == 0 else ("10" + str(e).translate(SUP) if e % 4 == 0 else "")
            for e in (0, 2, 4, 6, 8, 10)]

# In-plot labels: (text, (x, y) in data coordinates, ha, colour). [C6]
LABELS = [
    ("SF Size",      (SF_CAP_MB + 0.06, 5.0e5), "left", C_REF_LINE),
    ("Device\nKnee", (1.963, 8.0e7), "right", C_KNEE),
]

# legend: lower right (author, 2026-09-16)
LEGEND_LOC = "lower right"
LEGEND_PACK = dict(handlelength=1.8, handletextpad=0.4, labelspacing=0.2,
                   borderpad=0.3, borderaxespad=0.15)

# canvas and margins (height shared with host_ws_knee) [C7]
FIG_H = 3.45
TOP_IN = 0.15
BOTTOM_IN = 0.69
RIGHT = 0.985
PAD_IN = 0.06                  # canvas edge -> outermost ink


# ── data ─────────────────────────────────────────────────────────────────────
def load(path):
    """The drawn rungs (x >= X_MIN_DRAWN), all columns as floats."""
    pts = [{k: float(v) for k, v in r.items()} for r in read_csv(path)]
    if len(pts) != N_RUNGS:
        sys.exit("%s: expected %d rungs, got %d" % (os.path.basename(path),
                                                    N_RUNGS, len(pts)))
    return [p for p in pts if p["host_ws_mib"] >= X_MIN_DRAWN]


def knee_rung(pts, source):
    """The declared knee rung, checked against the data: it must exist and the
    device must already be off its floor there. [C8]
    """
    floor = pts[0]["latency_ns_med"]
    knee_mb = KNEE_MB[source]
    at_knee = [p for p in pts if abs(p["host_ws_mib"] - knee_mb) < 1e-9]
    if not at_knee:
        sys.exit("source %s: no rung at the declared knee %.2f MB/core"
                 % (source, knee_mb))
    if at_knee[0]["latency_ns_med"] <= floor:
        sys.exit("source %s: the device is still at its %.1f ns floor at the "
                 "declared knee %.2f MB/core (%.1f ns) -- KNEE_MB is wrong "
                 "for this run" % (source, floor, knee_mb,
                                   at_knee[0]["latency_ns_med"]))
    return knee_mb, at_knee[0], floor


# ── drawing ──────────────────────────────────────────────────────────────────
def style_axes(ax):
    ax.set_yscale("log")
    ax.set_xlim(*X_LIM)
    ax.set_xticks(X_TICKS)
    ax.set_ylim(*Y_LIM)
    ax.set_yticks(Y_TICKS)
    ax.set_yticklabels(Y_LABELS, fontsize=FS_D_TICK)
    ax.yaxis.set_minor_locator(matplotlib.ticker.NullLocator())
    ax.tick_params(axis="x", labelsize=FS_D_TICK)
    ax.set_xlabel(X_TITLE, fontsize=FS_D_TICK, labelpad=D_LABEL_PAD)
    ax.set_ylabel(Y_TITLE, fontsize=FS_D_TICK, color=INK, labelpad=D_LABEL_PAD)


def draw_series(ax, pts, knee_mb):
    """Knee line, the two counter curves, the SF Size line, the labels.
    Returns the two curve handles for the legend."""
    xs = [p["host_ws_mib"] for p in pts]
    sf = [p["sf_evict_per_s_med"] for p in pts]
    llc = [p["llc_victims_per_s_med"] for p in pts]

    ax.axvline(knee_mb, color=C_KNEE, lw=KNEE_LW, dashes=KNEE_DASHES, zorder=2)
    h_sf, = ax.plot(xs, sf, label="SF Eviction", color=C_SF, marker="s",
                    ms=MARKER_MS, mew=MARKER_MEW, mec=C_SF, lw=DATA_LW, ls="-",
                    zorder=4)
    h_llc, = ax.plot(xs, llc, label="LLC Victim", color=C_LLC, marker="^",
                     ms=MARKER_MS, mew=MARKER_MEW, mec=C_LLC, lw=DATA_LW,
                     dashes=DATA_DASH_LLC, zorder=4)
    ax.axvline(SF_CAP_MB, color=C_REF_LINE, lw=REF_LW, dashes=REF_DASHES,
               zorder=2)
    for text, (x, y), ha, colour in LABELS:
        ax.text(x, y, text, ha=ha, va="center", fontsize=FS_D_INPLOT,
                color=colour, zorder=8, linespacing=1.05)
    return h_sf, h_llc


def shift_x_title_right(fig, ax):
    """Move the canvas-centred x title toward the axes centre, but keep its ink
    PAD_IN from the right canvas edge (author, 2026-09-16). [C10]
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    axb = ax.get_window_extent(r)
    lab = ax.xaxis.label
    ext = lab.get_window_extent(r)
    room = fig.get_figwidth() * fig.dpi - PAD_IN * fig.dpi - ext.x1
    want = (axb.x0 + axb.x1) / 2.0 - (ext.x0 + ext.x1) / 2.0
    shift = max(0.0, min(room, want))
    fx, fy = lab.get_position()
    lab.set_position((fx + shift / axb.width, fy))


def fit_layout(fig, ax):
    """Measured margins.  The order matters: moving the axes moves the labels
    that were measured before. [C9]
    """
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    # The y title is longer than the plot box: centre it on the canvas.
    center_title_on_canvas(fig, ax, "y", pad_in=PAD_IN)
    fit_left_margin(fig, ax, pad_in=PAD_IN)
    fit_left_margin(fig, ax, pad_in=PAD_IN)
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    fit_right_margin(fig, ax, pad_in=PAD_IN)   # "4.0" sits on the right spine
    # The x title is wider than the room right of the y column: centre it on
    # the canvas, then shift it back toward the axes centre.
    center_title_on_canvas(fig, ax, "x", pad_in=PAD_IN)
    shift_x_title_right(fig, ax)
    center_title_on_canvas(fig, ax, "y", pad_in=PAD_IN)


def main():
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--source", choices=sorted(SOURCES), default=DEFAULT_SOURCE)
    ap.add_argument("--out-dir", default=HERE)
    a = ap.parse_args()
    out_stem = os.path.join(a.out_dir, "knee_counters")

    apply_design_rc()
    pts = load(os.path.join(HERE, "data", SOURCES[a.source]))
    knee_mb, at_knee, floor = knee_rung(pts, a.source)

    fig, ax = new_figure("design", height=FIG_H)
    fig.subplots_adjust(top=1 - TOP_IN / FIG_H, right=RIGHT,
                        bottom=BOTTOM_IN / FIG_H)
    style_axes(ax)
    h_sf, h_llc = draw_series(ax, pts, knee_mb)
    frame_axes_design(ax)
    fit_layout(fig, ax)

    leg = ax.legend(handles=[h_sf, h_llc], loc=LEGEND_LOC, fontsize=FS_D_LEGEND,
                    **dict(LEGEND_KW, **LEGEND_PACK))
    frame_legend_design(leg)
    check_ink_overflow(fig)

    out_pdf, out_png = save_figure(fig, out_stem)
    print("wrote", os.path.relpath(out_pdf), os.path.relpath(out_png))
    print("device knee line at %.2f MB/core (%.1f ns, floor %.1f, +%.1f%%)"
          % (knee_mb, at_knee["latency_ns_med"], floor,
             100.0 * (at_knee["latency_ns_med"] / floor - 1.0)))
    for p in pts:
        print("%.2f  lat %6.1f  SF %.3g/s  LLC %.3g/s" % (
            p["host_ws_mib"], p["latency_ns_med"], p["sf_evict_per_s_med"],
            p["llc_victims_per_s_med"]))


if __name__ == "__main__":
    main()
