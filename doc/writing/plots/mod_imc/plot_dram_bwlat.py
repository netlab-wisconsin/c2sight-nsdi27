#!/usr/bin/env python3
"""Draw the `dram_bwlat` figure set from the frozen `data/` CSVs.

Design spec:   doc/specs/2026-08-28-dram-bwlat-ds.zh.md section 7
Results owner: doc/opened_issues/dram_bwlat/README.md
Style:         doc/writing/plots/PLOT_STYLE.md, implemented in ../paperstyle.py
Working log:   log.md

WHAT IT DRAWS

  dram_bwlat_combined.pdf/.png   THE PAPER FIGURE: all eight curves on one
      panel, colour per requester path and line style per IMC relation, on a
      common 0-300 ns axis. Drawn on the 6.6 x 3.55 in DESIGN canvas that
      mod_sf/saturation uses -- same type sizes, same line and marker
      weights -- and included at \\columnwidth, which shrinks it by 0.5053.
      Median points only: NO I-bars (2026-08-28, user); the p25/p75 of every
      point stay in the CSVs. No in-plot title and no in-plot footnote --
      those live in caption.md.
  dram_bwlat_preview.pdf/.png       all four panels on one review sheet. NOT a
      paper figure: it exists so the set can be judged at a glance.
  dram_bwlat_preview_points.csv     every point on the sheet with the numbers
      behind it, because the clean renders carry no numbers at all.

THIS SCRIPT NEVER READS log/. `extract_dram_bwlat.py` owns that step.

TWO AXES, TWO JOBS. The COMBINED figure puts all four paths on one 0-300 ns
axis so their curves can be read against each other; that is what a single
common axis is for, and it is what the figure is asked to show. The PREVIEW
SHEET's per-path panels keep the per-estimator axis -- IntraC with InterC,
InterD with InterC/D -- so each curve's shape is readable at its own scale.
Both are true of the same numbers; neither licenses comparing a host height
with a device height, because a TSC-timed core load and an FPGA-timed RdCurr
quantised to 2.5 ns are different frames (ds section 10).

Those per-path panels used to also ship as four standalone half-column PDFs.
They are retired (see below); the sheet is the only place they are drawn now,
and everything named "split panel" in the comments below means a panel OF THAT
SHEET, never a file.
"""

import argparse
import csv
import os
import pathlib
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from paperstyle import (apply_paper_rc, apply_design_rc,  # noqa: E402
                        new_figure, frame_axes, frame_axes_design,
                        frame_legend_design, fit_left_margin,
                        LEGEND_KW, LEGEND_KW_TIGHT, FS_AXIS, FS_ANNOT,
                        FS_D_X_AXIS, FS_D_Y_AXIS, D_DATA_LW, D_MARKER_SIZE,
                        D_TOP_PAD_IN, D_BOTTOM_PAD_IN,
                        INK, FIG_W_IN, FIG_H_IN, FIG_W_DESIGN, FIG_H_PAIR)

HERE = pathlib.Path(__file__).resolve().parent
DATA = HERE / "data"
# THE FOUR SPLIT PANELS ARE RETIRED (2026-09-01, user: "dram_bwlat_4_figs 可以
# 删掉不生成了 那些图过时了").  This script no longer writes
# dram_bwlat_{intraC,interC,interD,interCD}.pdf, the dram_bwlat_4_figs/ tray is
# gone, and ../caption_4figs.tex went with them.
#
# WHAT SURVIVES, and where to look instead:
#   dram_bwlat_combined.{pdf,png}   this campaign's figure, all eight curves on
#                                   one design canvas.  Unchanged.
#   dram_bwlat_preview.{pdf,png}    the same data as a four-panel review sheet,
#                                   which is where a per-path view now lives.
#   ../figs/           a DIFFERENT tray: the 2026-09-01 rev-2
#                                   campaign's eight probe x pressure panels,
#                                   written by plot_probe_pressure.py.  Nothing
#                                   here writes to it.

# ---- vocabulary ------------------------------------------------------------
#
# The four names are the paper's shared abbreviations (FIGURE_ANATOMY section 6)
# and carry NO hyphen. `InterCD` is what the CSV writes; `InterC/D` is what the
# paper draws, and the figure is the authority the caption copies from.
PATH_LABEL = {"IntraC": "IntraC", "InterC": "InterC",
              "InterD": "InterD", "InterCD": "InterC/D"}
ROW_ORDER = ["IntraC", "InterC", "InterD", "InterCD"]
HOST_PATHS = ("IntraC", "InterC")

# ---- data encoding ---------------------------------------------------------
#
# THE COLOUR IS THE PATH, NOT THE ARM. The four hues are the paper's registered
# per-path set (../PLOT_STYLE.md section C2), shared with ws_residency and
# path1_bw_saturation so that IntraC is the same blue in every figure of the
# set. Within a path the two arms differ by LINE STYLE: solid = Same IMC,
# dashed = Different IMC.
#
# THE MARKER IS NOT DECORATION. Validated as one four-colour set on 2026-08-28
# (`node validate_palette.js "#236292,#924239,#468f63,#bd8a20" --mode light
# --pairs all`): normal-vision worst pair 16.0, protan 8.0, tritan 10.4, and a
# WARN on the brown at exactly 3.0:1 against the surface. A protan separation
# of 8.0 sits in the validator's 6-8 floor band, which is legal ONLY with a
# secondary encoding -- so InterD's green and InterC/D's brown, the pair that
# produced that 8.0, are also told apart by their markers. Dropping the
# markers would make this palette non-compliant, not merely plainer.
PATH_COLOR = {
    "IntraC":   "#236292",   # blue
    "InterC":   "#924239",   # red
    "InterD":   "#468f63",   # green
    "InterCD":  "#bd8a20",   # brown
}
PATH_MARKER = {"IntraC": "o", "InterC": "s", "InterD": "^", "InterCD": "D"}
ARM_LS = {"same_imc": "-", "different_imc": "--"}

# The preview sheet's panels keep their own two-colour encoding, because the two
# curves of a panel are the thing being compared and one hue per arm reads
# faster. Validated 2026-08-28: worst adjacent protan dE 26.7, normal 31.5.
# Rejected candidates are in log.md section 3.
C_SAME = "#3b5fc0"
C_DIFF = "#c96a12"
# The two names are the design spec's, in full: it forbids `SS`/`SD`/`DS`/`DD`
# and requires `same IMC` / `different IMC` to be spelled out wherever a reader
# sees them, the key included (ds section 2). Title Case is the style rule.
ARM = {
    "same_imc":      dict(color=C_SAME, marker="o", ls="-",
                          label="Same IMC"),
    "different_imc": dict(color=C_DIFF, marker="s", ls="--",
                          label="Different IMC"),
}
ARM_ORDER = ["same_imc", "different_imc"]

# THE CURVES ARE LABELLED DIRECTLY, WITH NO LEGEND BOX. A two-entry tight box
# whose longest line is `Different IMC` measured 0.74 in wide on 2026-08-28 --
# 64 % of a half-column panel's 1.15 in plot area, and PLOT_STYLE says to label
# the curves instead when that happens. The labels carry the series colour
# because that is the only thing binding a label to its curve once the handle
# is gone; the rule against series-coloured text is about the legend BOX.
#
# Positions are axes fractions, measured once per family and written down here
# rather than solved at draw time (2026-08-28). `Same IMC` goes in the empty
# upper-left corner every panel has, because every same-IMC curve leaves from
# the bottom-left and arrives at the top-right. `Different IMC` goes at the
# RIGHT end of its own flat line, where the same-IMC curve is already far
# above it -- at the left end the two arms are still on top of each other and
# the label would be ambiguous.
LBL_POS = {
    "same_imc":      (0.035, 0.955, "left",  "top"),
    "different_imc": (0.975, 0.020, "right", "bottom"),
}

# The `Different IMC` label goes BELOW its own line, not above it, and the axis
# is sized to leave it a band. Above the line does not work on the two device
# panels: their two arms lie on top of each other for the left two thirds of
# the axis, so a label anywhere in the middle belongs to neither curve, and the
# only unambiguous place -- the right end -- is exactly where the same-IMC
# curve is climbing through the same height (measured 2026-08-28 on
# dram_bwlat_interD: the label at axes y 0.135 sat on the blue curve at
# x = 22 GB/s). Below the line the band is empty on all four panels.
#
# LABEL_BAND is the fraction of the panel height reserved under the LOWEST
# I-bar. A 6.5 pt label is 0.0903 in tall on a plot box measured at 0.85 in,
# i.e. 0.106 of the height; 0.15 leaves it a margin without wasting a visible
# strip. It is the reason the y axis floor is negative on every panel.
LABEL_BAND = 0.15

MS = 2.6          # marker size, pt. Measured: 3.0 collides with the I-bar caps
LW = 1.0          # curve width, pt
ELW = 0.7         # I-bar width, pt
CAPS = 1.2        # I-bar cap half-width, pt

# ---- measured layout numbers (see log.md section 4) ------------------------
#
# Each of these was set by drawing once, measuring, and solving back. Beside
# each is the value that was measured and the date.
TOP_PAD_IN = 0.04        # PLOT_STYLE section: the fixed top margin
RIGHT_FRAC = 0.985       # leaves 0.025 in of ink-free canvas at the right
XMAX_GBPS = 33.0         # 2026-08-28: the highest admitted x is 30.59; 33
                         # keeps the last marker and its I-bar off the frame
XTICKS = [0, 10, 20, 30]     # 4 ticks is the half-column budget
YPAD_FRAC = 0.08         # headroom above the tallest I-bar

# ---- the combined figure ---------------------------------------------------
#
# IT IS DRAWN ON THE 6.6 in DESIGN CANVAS, not at print size (2026-08-28,
# user: match ws_residency's font size, font style, canvas size, line width
# and marker size). That figure is mod_sf/saturation, the frozen
# design-canvas family: 6.6 x 3.55 in, included at \columnwidth so LaTeX
# shrinks it by 3.335/6.6 = 0.5053. Everything inside therefore has to be
# drawn at ~2x its printed size, which is exactly what apply_design_rc() and
# frame_axes_design() do -- so this figure calls those instead of
# apply_paper_rc() / frame_axes(). THE PREVIEW SHEET'S PANELS DID NOT MOVE:
# they are still print-size and still use the print-size furniture.
#
# NO I-BARS (2026-08-28, user: "不要 p25 p75 的竖线"). The points are still
# medians of up to three reps and the p25/p75 of every one of them is still in
# dram_bwlat_preview_points.csv and in data/summary_dram_bwlat.csv -- the
# spread is not lost, it is just not drawn here. The preview sheet's panels
# keep their I-bars, because there two curves per panel leave room for them.
#
# ONE COMMON Y AXIS, 0 TO 300 ns, fixed rather than fitted (2026-08-28, user).
# The tallest point in the set is InterC Same IMC at 212.1 ns, so 300 leaves
# 41 % of headroom and the four curves keep their relative heights. (Before
# the I-bars came off, the tallest ink was that point's p75 at 233.3 ns.)
#
# WHAT A FLOOR OF EXACTLY 0 COSTS, measured 2026-08-28: 15 of the 56 points
# are slightly negative and fall BELOW the axis, so their markers are not
# drawn. They span -5.00 to -0.03 ns; twelve are Different IMC arms (InterD 7,
# InterC 3, InterC/D 2) and three are Same IMC arms at the low rungs
# (InterD 2, IntraC 1). On the device paths -5.00 ns is exactly two cycles of
# the FPGA's 2.5 ns quantisation, and on the host paths the values are under
# 1 ns. None of them changes a conclusion -- every one is a null reading -- but
# a reader must be told they are off the page. draw_combined() counts them and
# prints the count, the caption says so, and all 15 are in
# dram_bwlat_preview_points.csv. A floor of -10 ns would show them all; this
# figure is drawn to the floor that was asked for (user, 2026-08-28).
COMBINED_YLIM = (0.0, 300.0)
COMBINED_YTICKS = [0, 100, 200, 300]
COMBINED_H_IN = FIG_H_PAIR   # 3.55 in -- ws_residency's frozen canvas height
MS_DIFF = 2.0            # the dashed arms bunch at the axis; a smaller marker
                         # keeps four overlapping curves from becoming a blob
                         # (PREVIEW SHEET ONLY -- the combined figure uses
                         # the design-canvas pair below)

# The design-canvas marker sizes. The solid arms take ws_residency's own
# D_MARKER_SIZE = 8.5; the dashed arms keep the 0.77 ratio the print-size
# figure used (2.0/2.6), because on the combined canvas all four dashed curves
# lie on top of each other along the axis floor and full-size markers there
# merge into one band.
D_MS_SAME = D_MARKER_SIZE     # 8.5
D_MS_DIFF = 6.5               # 0.77 x 8.5, rounded to the nearest half point


def load_summary():
    with open(DATA / "summary_dram_bwlat.csv", newline="") as f:
        rows = list(csv.DictReader(f))
    for r in rows:
        for k in ("x_gbps_med", "delta_ns_med", "delta_ns_p25", "delta_ns_p75",
                  "solo_ns_med", "loaded_ns_med", "parked_residual_gbps",
                  "x_gbps_min", "x_gbps_max"):
            r[k] = float(r[k]) if r[k] not in ("", None) else float("nan")
        r["n_rep"] = int(r["n_rep"])
    return rows


def curves(rows, path):
    """The two arms of one panel, each sorted by x."""
    out = {}
    for arm in ARM_ORDER:
        sel = [r for r in rows if r["probe_path"] == path and r["imc_rel"] == arm]
        sel.sort(key=lambda r: r["x_gbps_med"])
        out[arm] = sel
    return out


def y_range(rows, paths):
    """A y range shared by @paths: it holds every I-bar, keeps 0 on the axis,
    and reserves LABEL_BAND of the height under the lowest point.

    Keeping 0 on the axis is not cosmetic. The whole claim of the
    `Different IMC` arm is that it sits AT zero, so zero has to be a drawn grid
    line the reader can put a ruler on; an axis that started at the arm's own
    minimum would turn a null into a visible trend.
    """
    lo_d, hi_d = 0.0, 0.0
    for r in rows:
        if r["probe_path"] not in paths:
            continue
        lo_d = min(lo_d, r["delta_ns_p25"])
        hi_d = max(hi_d, r["delta_ns_p75"])
    hi = hi_d + YPAD_FRAC * (hi_d - lo_d if hi_d > lo_d else 1.0)
    # Solve for the floor that puts lo_d at LABEL_BAND of the axis.
    lo = (lo_d - LABEL_BAND * hi) / (1.0 - LABEL_BAND)
    return lo, hi


def draw_panel(ax, rows, path, ylim, label_curves=True):
    for arm in ARM_ORDER:
        sel = curves(rows, path)[arm]
        if not sel:
            continue
        style = ARM[arm]
        x = [r["x_gbps_med"] for r in sel]
        y = [r["delta_ns_med"] for r in sel]
        lo = [max(0.0, r["delta_ns_med"] - r["delta_ns_p25"]) for r in sel]
        hi = [max(0.0, r["delta_ns_p75"] - r["delta_ns_med"]) for r in sel]
        ax.errorbar(x, y, yerr=[lo, hi], color=style["color"],
                    marker=style["marker"], ms=MS, ls=style["ls"], lw=LW,
                    elinewidth=ELW, capsize=CAPS, capthick=ELW,
                    markeredgewidth=0.0, label=style["label"], zorder=4)

    ax.set_xlim(0.0, XMAX_GBPS)
    ax.set_xticks(XTICKS)
    ax.set_ylim(*ylim)
    ax.set_xlabel("Verified DRAM BW (GB/s)", fontsize=FS_AXIS)
    ax.set_ylabel("Added Latency (ns)", fontsize=FS_AXIS)

    frame_axes(ax)   # LAST: it inks the tick labels that exist at that moment

    if label_curves:
        for arm in ARM_ORDER:
            if not curves(rows, path)[arm]:
                continue
            x, y, ha, va = LBL_POS[arm]
            ax.text(x, y, ARM[arm]["label"], transform=ax.transAxes,
                    ha=ha, va=va, fontsize=FS_ANNOT, color=ARM[arm]["color"],
                    zorder=10)
    return ax


# The annotated render's footer lines. Written SHORT on purpose: the canvas is
# 1.634 in wide, and the style guide says the footer font size is a ceiling, not
# a size -- measure the drawn text and shrink until it fits (2026-08-28: the
# first version ran a third of its width off the page).
FOOT_LINES = [
    "run {run}  ·  {n}/168 ladder cells admitted",
    "point = median of <=3 reps, I-bar = p25/p75",
    "x = net target-IMC CAS_COUNT.RD x 64 B / window",
    "y = loaded p50 - interpolated solo p50",
    "pressure = 16 home-socket host cores, uniform",
    "over a 16-CHA common set, 32-line token",
]
FOOT_FS_MAX = 4.6        # ceiling; the loop below only ever lowers it
FOOT_FS_MIN = 3.2        # below this the footer is unreadable -- widen instead
FOOT_PAD_IN = 0.030      # ink-free margin each side of the footer block


def _footer(fig, prov, h, width_in=None, extra=None,
            fs_max=FOOT_FS_MAX, fs_min=FOOT_FS_MIN, pad_in=FOOT_PAD_IN,
            lines=None):
    """Draw the method footer, shrunk until the widest line fits the canvas.

    `fs_max` / `fs_min` are parameters because the two canvases are not the
    same size: 4.6 pt on the 1.634 in half-column panel prints at 4.6 pt, but
    on the 6.6 in design canvas the same text prints at 4.6 x 0.5053 = 2.3 pt.
    The design-canvas caller doubles both bounds. (The annotated render is
    never included in the paper, so this only has to be readable on screen.)
    """
    if width_in is None:
        width_in = FIG_W_IN
    lines = list(FOOT_LINES if lines is None else lines) \
        + ([extra] if extra else [])
    txt = "\n".join(
        ln.format(run=prov["run"].replace("log/dram_bwlat/", ""),
                  n=prov["counts"]["admitted_ladder_cells"])
        for ln in lines)
    fs = fs_max
    art = fig.text(pad_in / width_in, 0.010, txt, ha="left", va="bottom",
                   fontsize=fs, color=INK, linespacing=1.30)
    limit_px = (width_in - 2 * pad_in) * fig.dpi
    for _ in range(24):
        fig.canvas.draw()
        w = art.get_window_extent(fig.canvas.get_renderer()).width
        if w <= limit_px or fs <= fs_min:
            break
        fs = max(fs_min, fs * limit_px / w * 0.99)
        art.set_fontsize(fs)
    return art


def draw_preview(rows, out_pdf, out_png, prov):
    """The review sheet: all four panels, one canvas. NOT a paper figure."""
    import matplotlib.pyplot as plt
    apply_paper_rc()
    fig, axes = plt.subplots(2, 2, figsize=(2 * FIG_W_IN + 0.30,
                                            2 * FIG_H_IN + 0.55))
    for ax, path in zip(axes.flat, ROW_ORDER):
        ylim = y_range(rows, HOST_PATHS if path in HOST_PATHS
                       else ("InterD", "InterCD"))
        draw_panel(ax, rows, path, ylim)
        ax.set_title(PATH_LABEL[path], fontsize=FS_AXIS, color=INK, pad=2.0)
    fig.suptitle(f"dram_bwlat review sheet — {prov['run']}",
                 fontsize=FS_AXIS, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.965))
    fig.savefig(out_pdf)
    fig.savefig(out_png, dpi=200)
    plt.close(fig)


def draw_combined(rows, out_pdf, out_png, prov, annotated_png=None):
    """All eight curves on one DESIGN-canvas panel with one common y axis.

    THE FURNITURE IS ws_residency's, not the print-size set: 6.6 x 3.55 in,
    apply_design_rc() type (ticks, both axis titles and legend all 20 pt since
    2026-09-08; they were 20 / 21 / 22),
    frame_axes_design() ink (spine 1.8, tick 1.4, grid 0.8 pt), curves at
    D_DATA_LW = 2.0 and markers at D_MARKER_SIZE = 8.5. LaTeX shrinks all of
    it by 3.335/6.6 = 0.5053 at \\columnwidth, which is what puts it on paper
    at the same size as every other figure of that family.

    NO I-BARS. The p25/p75 of every point are in the frozen summary and in
    dram_bwlat_preview_points.csv; they are simply not drawn here.
    """
    from matplotlib.lines import Line2D
    import matplotlib.pyplot as plt

    below = 0
    for annotated in (False, True) if annotated_png else (False,):
        apply_design_rc()
        h = COMBINED_H_IN + (1.40 if annotated else 0.0)
        fig, ax = new_figure("design", height=h)
        # ws_residency's margins, in inches on the same canvas: 0.15 in above
        # the box, 0.64 in of tick row + x title below it, 0.985 at the right.
        # The annotated render buys its title bar and footer with extra canvas
        # instead of squeezing the box, so the clean geometry never moves.
        top = 1 - (D_TOP_PAD_IN + (0.40 if annotated else 0.0)) / h
        bottom = (D_BOTTOM_PAD_IN + (1.15 if annotated else 0.0)) / h
        fig.subplots_adjust(top=top, right=RIGHT_FRAC, bottom=bottom)

        below = 0
        for path in ROW_ORDER:
            for arm in ARM_ORDER:
                sel = curves(rows, path)[arm]
                if not sel:
                    continue
                x = [r["x_gbps_med"] for r in sel]
                y = [r["delta_ns_med"] for r in sel]
                below += sum(1 for v in y if v < COMBINED_YLIM[0])
                ax.plot(x, y, color=PATH_COLOR[path],
                        marker=PATH_MARKER[path],
                        ms=D_MS_SAME if arm == "same_imc" else D_MS_DIFF,
                        ls=ARM_LS[arm], lw=D_DATA_LW, markeredgewidth=0.0,
                        zorder=4)

        ax.set_xlim(0.0, XMAX_GBPS)
        ax.set_xticks(XTICKS)
        ax.set_ylim(*COMBINED_YLIM)
        ax.set_yticks(COMBINED_YTICKS)
        # FS_D_X_AXIS and FS_D_Y_AXIS ARE THE SAME NUMBER since 2026-09-08:
        # paperstyle aliases them both onto FS_D_TICK = 20.0, because
        # PLOT_STYLE.md s2 gives the ticks, both axis titles and the legend one
        # size.  They were 21 and 22.  The two names are kept here only so the
        # furniture test can still name them; nothing in this figure picks a
        # size of its own any more, the legend included (it takes the rcParam
        # apply_design_rc() sets, which is that same 20.0).
        ax.set_xlabel("Verified DRAM BW (GB/s)", fontsize=FS_D_X_AXIS)
        ax.set_ylabel("Added Latency (ns)", fontsize=FS_D_Y_AXIS)
        frame_axes_design(ax)

        # Two keys in one box: four hues for the four paths, two dashes for the
        # two arms. The handles carry the colour; the TEXT never does
        # (PLOT_STYLE: a legend entry is furniture, not data).
        #
        # ncol=2 and flush in the upper-left corner (borderaxespad 0.0, as
        # ws_residency does it). The dash key needs a handle long enough to
        # show a dash, so handlelength is 1.3 rather than ws_residency's 0.8
        # (at 22 pt that is 28.6 pt of rule, ~2.5 dashes at lw 2.0);
        # everything else is packed tighter than its values, because six
        # entries at 22 pt are what this box has to hold. Measured on every
        # render by _report_legend_fit(): 2026-08-28 it is 4.09 x 1.04 in in a
        # 5.48 x 2.76 in box, i.e. it spans x < 25 GB/s and y > 186 ns, and
        # the tallest curve under it (InterC Same IMC) is at 108 ns there.
        # handlelength 1.6 made it 4.37 in and put its corner a marker's width
        # from the 212 ns point.
        handles = [Line2D([], [], color=PATH_COLOR[p], marker=PATH_MARKER[p],
                          ms=D_MS_SAME - 1.0, ls="-", lw=D_DATA_LW,
                          markeredgewidth=0.0,
                          label=PATH_LABEL[p]) for p in ROW_ORDER]
        handles += [Line2D([], [], color=INK, ls=ARM_LS[a], lw=D_DATA_LW,
                           label=ARM[a]["label"]) for a in ARM_ORDER]
        leg = ax.legend(handles=handles, loc="upper left", ncol=2,
                        handlelength=1.3, handletextpad=0.25,
                        labelspacing=0.15, columnspacing=0.6, borderpad=0.18,
                        **dict(LEGEND_KW, borderaxespad=0.0))
        frame_legend_design(leg)

        if annotated:
            fig.text(0.5, 1 - 0.20 / h, "dram_bwlat — all four paths",
                     ha="center", va="center", fontsize=14.0, color=INK)
            # The shared FOOT_LINES describe the preview sheet's panels,
            # which draw I-bars; this one does not, so that line is replaced
            # rather than left to describe ink that is not there.
            foot = [("point = median of <=3 reps; p25/p75 in "
                     "dram_bwlat_preview_points.csv, not drawn")
                    if ln.startswith("point = ") else ln
                    for ln in FOOT_LINES]
            _footer(fig, prov, h, width_in=FIG_W_DESIGN, fs_max=9.2,
                    fs_min=6.4, pad_in=0.06, lines=foot, extra=(
                        f"{below} of 56 points are below the 0 ns floor "
                        f"(-5.00..-0.03 ns, all null) and are not drawn"))

        # pad_in 0.06, ws_residency's value: 0.015 in sits the rotated y title
        # hard against the canvas edge at this type size.
        fit_left_margin(fig, ax, pad_in=0.06)

        _report_legend_fit(fig, ax, leg)
        if annotated:
            fig.savefig(annotated_png, dpi=300)
        else:
            assert (round(FIG_W_DESIGN, 4), round(h, 4)) \
                == (FIG_W_DESIGN, FIG_H_PAIR), (
                    f"canvas {FIG_W_DESIGN} x {h} in != the frozen design "
                    f"canvas {FIG_W_DESIGN} x {FIG_H_PAIR} in")
            fig.savefig(out_pdf)
            fig.savefig(out_png, dpi=300)
        plt.close(fig)
    return below


def _report_legend_fit(fig, ax, leg):
    """Print the legend box against the plot box, in inches.

    PLOT_STYLE: margins and boxes are MEASURED, not guessed, and a legend that
    grew past the hole it sits in is the failure this figure is most exposed
    to -- six entries at 22 pt on a canvas whose curves climb from the
    bottom-left to the top-right. Re-measured on every render so a font-size
    or wording change cannot silently push it onto the InterC curve.
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    lb = leg.get_window_extent(r)
    ab = ax.get_window_extent(r)
    print("legend: %.2f x %.2f in in a %.2f x %.2f in box "
          "(%.0f %% wide, %.0f %% tall); its lower edge is at axes y %.2f"
          % (lb.width / fig.dpi, lb.height / fig.dpi,
             ab.width / fig.dpi, ab.height / fig.dpi,
             100 * lb.width / ab.width, 100 * lb.height / ab.height,
             (lb.y0 - ab.y0) / ab.height))


def write_points(rows, out_csv):
    """Every point the sheet draws, with the numbers the clean renders omit.

    Derived, not frozen: `data/summary_dram_bwlat.csv` is the frozen input and
    this is a projection of it onto the figure. Do not hand-edit it.
    """
    cols = ["panel", "curve", "color", "marker", "linestyle", "rate_level",
            "n_rep", "reps", "x_gbps_med", "x_gbps_min", "x_gbps_max",
            "delta_ns_med", "delta_ns_p25", "delta_ns_p75",
            "solo_ns_med", "loaded_ns_med", "parked_residual_gbps"]
    n = 0
    with open(out_csv, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for path in ROW_ORDER:
            for arm in ARM_ORDER:
                st = ARM[arm]
                for r in curves(rows, path)[arm]:
                    w.writerow([
                        PATH_LABEL[path],
                        f"{PATH_LABEL[path]} · {st['label']}",
                        st["color"], st["marker"], st["ls"],
                        r["rate_level"], r["n_rep"], r["reps"],
                        f"{r['x_gbps_med']:.4g}", f"{r['x_gbps_min']:.4g}",
                        f"{r['x_gbps_max']:.4g}", f"{r['delta_ns_med']:.4g}",
                        f"{r['delta_ns_p25']:.4g}", f"{r['delta_ns_p75']:.4g}",
                        f"{r['solo_ns_med']:.4g}", f"{r['loaded_ns_med']:.4g}",
                        f"{r['parked_residual_gbps']:.4g}",
                    ])
                    n += 1
    return n


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--preview", action="store_true",
                    help="also draw the four-panel review sheet")
    ap.add_argument("--no-annotated", action="store_true")
    a = ap.parse_args()

    import json
    prov = json.load(open(DATA / "provenance.json"))
    rows = load_summary()

    below = draw_combined(rows, HERE / "dram_bwlat_combined.pdf",
                          HERE / "dram_bwlat_combined.png", prov,
                          None if a.no_annotated
                          else HERE / "dram_bwlat_combined_annotated.png")
    print(f"wrote dram_bwlat_combined.pdf/.png"
          + (f"  [{below} points below the 0 ns floor, not drawn]" if below else ""))

    n = write_points(rows, HERE / "dram_bwlat_preview_points.csv")
    print(f"wrote dram_bwlat_preview_points.csv — {n} points")

    if a.preview:
        draw_preview(rows, HERE / "dram_bwlat_preview.pdf",
                     HERE / "dram_bwlat_preview.png", prov)
        print("wrote dram_bwlat_preview.pdf/.png")
    return 0


if __name__ == "__main__":
    sys.exit(main())
