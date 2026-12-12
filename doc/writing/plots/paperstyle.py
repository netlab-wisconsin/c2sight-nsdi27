#!/usr/bin/env python3
"""The shared style and helpers for every paper figure in doc/writing/plots/.

Every plot script imports this file, so the figures look like one set: same
canvas, type sizes, frame, grid, legend box and shared colours.  Change a value
HERE, never in a plot script, and change PLOT_STYLE.md with it (that file keeps
the reasoning behind each value).

Where things are:
    PART 1  PARAMETERS          sizes, line widths, pads, colours -- edit here
    PART 2  rc and figures      apply_paper_rc, apply_design_rc, new_figure
    PART 3  frame and legend    frame_axes(_design), frame_legend(_design)
    PART 4  margins and titles  fit_*_margin, center_title_on_canvas, fit_y_title,
                                ink_overflow
    PART 5  measured legends    polyline_clearance, axes_clearance,
                                autosize_legend, legend_strip
    PART 6  script helpers      read_csv, load_module, save_figure, unit
                                conversions, check_ink_overflow, check_canvas

Two families of figures exist:
    print size   new_figure("half" | "full"): figsize is the printed size, so
                 fontsize=7 prints at 7 pt.  Use apply_paper_rc / frame_axes.
    design       new_figure("design"): the frozen 6.6 in canvas that LaTeX
                 shrinks.  Use apply_design_rc / frame_axes_design and the
                 FS_D_* / D_* values.

Usage (from a plot script one directory down):

    import sys, os
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from paperstyle import (apply_paper_rc, new_figure, frame_axes,
                            fit_left_margin, LEGEND_KW, INK, FS_AXIS)

    apply_paper_rc()                     # FIRST, before any Figure exists
    fig, ax = new_figure()               # 1.634 x 1.30 in, half column
    ...
    frame_axes(ax)                       # after the ticks/limits are set
    leg = ax.legend(..., **LEGEND_KW)    # or call frame_legend(leg) after
    fit_left_margin(fig, ax)             # measured left margin, not guessed
    fig.savefig(out_pdf)                 # NEVER bbox_inches="tight"

A `[Cn]` tag at the end of a comment points to note Cn in ./log.md, which keeps
the full history (dates, measurements, author requests). [C1]
"""
from __future__ import annotations


# ════════════════════════════════════════════════════════════════════════════
# PART 1 — PARAMETERS (edit here; mirror a change in PLOT_STYLE.md)
# ════════════════════════════════════════════════════════════════════════════

# ── 1.1 page and canvases (inches) ──────────────────────────────────────────
# usenix.sty: columnwidth = (7.00 - 0.33) / 2. [C2]
COL_W_IN = 3.335          # \columnwidth
FIG_W_IN = 1.634          # half column: 0.49 * COL_W_IN, two figures side by side
FIG_GUTTER_IN = 0.067     # 0.02 * COL_W_IN, the \hfill between a pair
FIG_H_IN = 1.30           # default print height; a side-by-side pair MUST share it
FIG_W_FULL_IN = COL_W_IN  # one figure across the whole column

# The DESIGN canvas is frozen: never resize it to fix a layout. [C3]
FIG_W_DESIGN = 6.6
FIG_H_PAIR = 3.80         # design height of a side-by-side pair (3.55 until 2026-09-16) [C4]

TOP_PAD_IN = 0.04         # canvas edge -> top spine (print size)
LEFT_PAD_IN = 0.015       # canvas edge -> leftmost y label (see fit_left_margin)

# ── 1.2 ink and shared colours ──────────────────────────────────────────────
INK = "#0b0b0b"           # every axis line, tick, tick label and axis title
GRID = "#b5b5b5"          # the grid, and only the grid
RESIDUAL = "#d03b3b"      # measured minus modelled -- never a data-bucket hue

# Hues shared across figures (PLOT_STYLE.md sC2, sC3): do not re-pick them. [C11]

#: sC2: one hue per requester path.  Green vs brown needs a second encoding
#: (marker or direct label) to stay CVD-safe. [C12]
PATH_HUE = {
    "IntraC": "#236292",       # blue
    "InterC": "#924239",       # red
    "InterD": "#468f63",       # green
    "InterC/D": "#bd8a20",     # brown
    "LS-HDM": "#cd6b9e",       # pink; RS-HDM is the same hue
    "RS-HDM": "#cd6b9e",
}

#: sC2.1b: direction and device opcode hues inside a single-path figure. [C13]
ROLE_HUE = {
    "host_wr_rfo": "#d87495",        # rose        — host write, RFO store
    "host_wr_nt": "#8c8de6",         # periwinkle  — host write, NT full line
    "dev_wr_itomwr": "#974dbf",      # violet      — ItoMWr    (nc_push)
    "dev_wr_wowrinvf": "#36b8c4",    # teal        — WOWrInvF  (nc)
    "dev_wr_rdownnodata": "#345bfa", # blue-violet — RdOwnNoData (owned)
}

#: The two breakdown PAPER cuts (p1, p2): one hue per legend name, shared by
#: both panels (2026-09-16, CVD-validated). [C14]
BREAKDOWN_PAPER_HUE = {
    "CHA": "#9076be",        # lavender
    "DevOp": "#125f94",      # steel blue
    "CXLCross": "#954851",   # muted rose red
    "UPI RT": "#a97e2c",     # ochre
    "UPI": "#a97e2c",        # the same ochre: one UPI leg on p3 / p4 (2026-09-18) [C14b]
    "MemRd": "#079279",      # teal
    "MemWr": "#455c01",      # dark olive
}
# One legend spelling on both panels since 2026-09-17: MemWr / MemRd. [C15]

# ── 1.3 print-size family: figures drawn at their printed size ──────────────
# Sans serif on purpose; Inter Medium, with the fallback named explicitly. [C16]
FONT_FAMILY = ["Inter", "DejaVu Sans"]
FONT_WEIGHT = "medium"
# ONE SIZE for ticks, axis titles and legend (2026-09-08). [C17]
FS_TICK = 7.0             # tick labels -- and everything else on the axes
FS_AXIS = FS_TICK         # axis titles
FS_LEGEND = FS_TICK       # legend entries
FS_ANNOT = 6.5            # in-plot annotations and value labels
FS_FLOOR = 6.0            # NEVER go below this -- cut the label instead

# Frame widths at scale 1.0 reach paper as-is; 0.4 pt is the print floor. [C18]
SPINE_LW = 0.8
TICK_LW = 0.6
TICK_LEN = 2.0            # matplotlib's 3.5 pt default wastes 6% of the canvas
TICK_PAD = 1.5
LABEL_PAD = 2.0

DATA_LW = 1.0
MARKER_SIZE = 3.0
MARKER_EDGE_LW = 0.5

GRID_DASH = "--"
GRID_LW = 0.4             # same printed weight as the old 0.8 pt at 0.53 scale

LEGEND_FACE = "white"
LEGEND_EDGE = INK
LEGEND_EDGE_LW = 0.5
# One inset for BOTH the top and the side gap, in font-size units. [C19]
LEGEND_INSET = 0.55

#: ax.legend(**LEGEND_KW): the styling half of a legend call.  Position (loc,
#: ncol) stays with the figure; fontsize comes from the rc. [C20]
LEGEND_KW = dict(frameon=True, framealpha=1.0, facecolor=LEGEND_FACE,
                 edgecolor=LEGEND_EDGE, labelcolor=INK,
                 borderaxespad=LEGEND_INSET)

#: LEGEND_KW plus tight packing for a 1.634 in figure.
LEGEND_KW_TIGHT = dict(LEGEND_KW, handlelength=1.2, handletextpad=0.4,
                       labelspacing=0.25, borderpad=0.3, columnspacing=0.8)

# ── 1.4 design-canvas family: the 6.6 in canvas that LaTeX shrinks ──────────
# Everything here is drawn oversized; the real include scale is 1.634 / 6.6. [C5]
FS_D_TICK = 26.0          # ONE size: ticks, both axis titles, legend (20 -> 26 on 2026-09-16) [C6]
FS_D_X_AXIS = FS_D_TICK
FS_D_Y_AXIS = FS_D_TICK
FS_D_LEGEND = FS_D_TICK
FS_D_ANNOT = 17.0         # annotations (x 1.3 on 2026-09-16)
FS_D_INPLOT = 24.0        # a value in a bar or a name beside a curve: one step under the ticks [C7]
D_SPINE_LW = 1.8
D_TICK_LW = 1.4
D_GRID_LW = 0.8
D_DATA_LW = 4.4           # curve line width (3.4 -> 4.4 on 2026-09-16 night) [C8]
D_MARKER_SIZE = 14.0
D_MARKER_EDGE_LW = 1.7
D_LEGEND_EDGE_LW = 1.2
# Pads scale with the type: about 0.27 x size for ticks, 0.31 x for titles. [C9]
D_XTICK_PAD = 7           # x tick label <- spine
D_YTICK_PAD = 7           # y tick label <- spine
D_LABEL_PAD = 8           # axis title  <- tick row
D_TOP_PAD_IN = 0.15       # canvas edge -> top spine
D_BOTTOM_PAD_IN = 0.90    # canvas edge -> bottom spine; prefer fit_bottom_margin() [C10]

# ── 1.5 the legend strip above the plot box (2026-09-16) ────────────────────
# For a key that fits nowhere inside the box; the canvas grows by the strip. [C40]
STRIP_GAP_IN = 0.08       # strip bottom -> top spine
H_SCALE_RSF_PAIR = 0.75   # mod_rsf pair: 25 % off its strip canvas (2026-09-17) [C65]
#: One box for the mod_rsf pair, so the two panels print level: the
#: element-wise MAX of what each one measures for itself. [C66]
RSF_PAIR_MARGIN_IN = dict(left=1.349, right=0.130, bottom=0.976, top=0.190)
STRIP_KW = dict(handletextpad=0.3, labelspacing=0.15, borderpad=0.18,
                columnspacing=0.9, handlelength=1.5)

# ── 1.6 measurement tolerances ──────────────────────────────────────────────
#: Extra pixels a ROTATED text's ink reaches past matplotlib's reported extent,
#: per side, as a PDF reader measures it (2026-09-08). [C37]
ROTATED_INK_PAD_PX = 1.5

# ── 1.7 labels shared across figures ────────────────────────────────────────
# Semantic paper write labels (user, 2026-09-16); preserve opcode/data keys.
WRITE_ABBREVIATIONS = {'WrInv': 'Part', 'WOWrInv': 'Part-WO', 'WOWrInvF': 'Full-WO', 'ItoMWr': 'Full-Posted'}


# ════════════════════════════════════════════════════════════════════════════
# PART 2 — rc AND FIGURES
# ════════════════════════════════════════════════════════════════════════════

def apply_paper_rc():
    """Set the rcParams for a print-size figure.  Call BEFORE creating a Figure:
    the type sizes are baked into an Axes when it is created.  pdf.fonttype 42
    embeds TrueType (USENIX rejects Type 3). [C21]
    """
    import matplotlib as mpl
    mpl.rcParams.update({
        "font.family": FONT_FAMILY,
        "font.weight": FONT_WEIGHT,
        "axes.labelweight": FONT_WEIGHT,
        "axes.titleweight": FONT_WEIGHT,
        "font.size": FS_TICK,
        "axes.labelsize": FS_AXIS,
        "axes.titlesize": FS_AXIS,
        "xtick.labelsize": FS_TICK,
        "ytick.labelsize": FS_TICK,
        "legend.fontsize": FS_LEGEND,
        "axes.unicode_minus": False,

        "axes.linewidth": SPINE_LW,
        "axes.labelpad": LABEL_PAD,
        "lines.linewidth": DATA_LW,
        "lines.markersize": MARKER_SIZE,
        "lines.markeredgewidth": MARKER_EDGE_LW,
        "patch.linewidth": 0.4,

        "xtick.major.width": TICK_LW, "ytick.major.width": TICK_LW,
        "xtick.minor.width": TICK_LW, "ytick.minor.width": TICK_LW,
        "xtick.major.size": TICK_LEN, "ytick.major.size": TICK_LEN,
        "xtick.minor.size": TICK_LEN * 0.6, "ytick.minor.size": TICK_LEN * 0.6,
        "xtick.major.pad": TICK_PAD, "ytick.major.pad": TICK_PAD,

        "grid.color": GRID,
        "grid.linestyle": GRID_DASH,
        "grid.linewidth": GRID_LW,

        "pdf.fonttype": 42,      # embed TrueType, do not substitute
        "ps.fonttype": 42,
        "savefig.dpi": 300,      # PNG previews only; the paper takes the PDF
        "figure.facecolor": "white",
        "savefig.facecolor": "white",
    })


def apply_design_rc():
    """apply_paper_rc(), then the DESIGN canvas's type sizes and ink widths.
    Call BEFORE creating a Figure. [C22]
    """
    import matplotlib as mpl
    apply_paper_rc()
    mpl.rcParams.update({
        "font.size": FS_D_TICK,
        "axes.labelsize": FS_D_X_AXIS,
        "axes.titlesize": FS_D_Y_AXIS,
        "xtick.labelsize": FS_D_TICK,
        "ytick.labelsize": FS_D_TICK,
        "legend.fontsize": FS_D_LEGEND,

        "axes.linewidth": D_SPINE_LW,
        "lines.linewidth": D_DATA_LW,
        "lines.markersize": D_MARKER_SIZE,
        "lines.markeredgewidth": D_MARKER_EDGE_LW,
        "patch.linewidth": 0.8,

        "xtick.major.width": D_TICK_LW, "ytick.major.width": D_TICK_LW,
        "xtick.minor.width": D_TICK_LW, "ytick.minor.width": D_TICK_LW,
        "xtick.major.pad": D_XTICK_PAD,
        "ytick.major.pad": D_YTICK_PAD,
        "axes.labelpad": D_LABEL_PAD,

        "grid.linewidth": D_GRID_LW,
    })


def new_figure(kind="half", height=FIG_H_IN, **kw):
    """(fig, ax) from plt.subplots at the width of `kind`.

    kind    "half"   1.634 in, print size (two figures per column)
            "full"   3.335 in, print size (one figure across the column)
            "design" 6.6 in, the frozen design canvas -- NOT print size; draw it
                     with apply_design_rc() / frame_axes_design()
    height  inches; a side-by-side pair must pass the same value.
    **kw goes to plt.subplots. [C23]
    """
    import matplotlib.pyplot as plt
    try:
        width = {"half": FIG_W_IN, "full": FIG_W_FULL_IN,
                 "design": FIG_W_DESIGN}[kind]
    except KeyError:
        raise ValueError(
            f"kind must be 'half', 'full' or 'design', got {kind!r}") from None
    return plt.subplots(figsize=(width, height), **kw)


# ════════════════════════════════════════════════════════════════════════════
# PART 3 — FRAME AND LEGEND SHELL
# ════════════════════════════════════════════════════════════════════════════

def frame_axes(ax, *, grid_axis="both", secondary=()):
    """Closed black frame, dashed grid, black ticks and titles on `ax`.

    Call it AFTER the ticks, limits and axis labels are set: it recolours the
    tick labels that exist at call time.
    grid_axis   "both" (default), "x" or "y"
    secondary   secondary_xaxis / secondary_yaxis children to style the same way [C24]
    """
    for side in ("bottom", "left", "top", "right"):
        sp = ax.spines[side]
        sp.set_visible(True)
        sp.set_color(INK)
        sp.set_linewidth(SPINE_LW)

    ax.grid(True, axis=grid_axis, color=GRID, linestyle=GRID_DASH,
            linewidth=GRID_LW, zorder=0)
    ax.set_axisbelow(True)          # grid behind the data, never through it

    ax.tick_params(which="both", colors=INK, width=TICK_LW,
                   length=TICK_LEN, pad=TICK_PAD)
    for lbl in ax.get_xticklabels() + ax.get_yticklabels():
        lbl.set_color(INK)
    ax.xaxis.label.set_color(INK)
    ax.yaxis.label.set_color(INK)

    for sec in secondary:
        for sp in sec.spines.values():
            if sp.get_visible():
                sp.set_color(INK)
                sp.set_linewidth(SPINE_LW)
        sec.tick_params(which="both", colors=INK, width=TICK_LW,
                        length=TICK_LEN, pad=TICK_PAD)
        for lbl in sec.get_xticklabels() + sec.get_yticklabels():
            lbl.set_color(INK)
        sec.xaxis.label.set_color(INK)
        sec.yaxis.label.set_color(INK)

    return ax


def frame_axes_design(ax, *, grid_axis="both", secondary=()):
    """frame_axes() with the DESIGN canvas's heavier spines, ticks, grid and
    pads.  Same contract: call it AFTER ticks, limits and labels are set. [C25]
    """
    frame_axes(ax, grid_axis=grid_axis, secondary=secondary)
    targets = (ax,) + tuple(secondary)
    for a in targets:
        for sp in a.spines.values():
            if sp.get_visible():
                sp.set_linewidth(D_SPINE_LW)
        a.tick_params(which="both", width=D_TICK_LW)
        a.tick_params(axis="x", pad=D_XTICK_PAD)
        a.tick_params(axis="y", pad=D_YTICK_PAD)
        a.xaxis.labelpad = D_LABEL_PAD
        a.yaxis.labelpad = D_LABEL_PAD
    ax.grid(True, axis=grid_axis, color=GRID, linestyle=GRID_DASH,
            linewidth=D_GRID_LW, zorder=0)
    return ax


def frame_legend(leg):
    """White box, black border, black text, for a legend already created
    (use it when the call cannot take **LEGEND_KW). [C27]
    """
    fr = leg.get_frame()
    fr.set_facecolor(LEGEND_FACE)
    fr.set_edgecolor(LEGEND_EDGE)
    fr.set_linewidth(LEGEND_EDGE_LW)
    fr.set_alpha(1.0)
    for t in leg.get_texts():
        t.set_color(INK)
    return leg


def frame_legend_design(leg):
    """frame_legend() with the design border width, on top of everything
    (zorder 10). [C26]
    """
    frame_legend(leg)
    leg.get_frame().set_linewidth(D_LEGEND_EDGE_LW)
    leg.set_zorder(10)
    return leg


# ════════════════════════════════════════════════════════════════════════════
# PART 4 — MARGINS, TITLES, OVERFLOW (measured, never guessed)
# ════════════════════════════════════════════════════════════════════════════

def ink_overflow(fig, tol_px=0.5):
    """Every text whose ink leaves the canvas: [(text, side, pixels over), ...].

    matplotlib clips at the canvas edge without a warning, so call this right
    before savefig().  A rotated text gets ROTATED_INK_PAD_PX extra on its left
    and right. [C38]
    """
    import matplotlib.text as mtext
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    w_px, h_px = fig.get_figwidth() * fig.dpi, fig.get_figheight() * fig.dpi
    bad = []
    for t in fig.findobj(mtext.Text):
        if not t.get_visible() or not t.get_text().strip():
            continue
        bb = t.get_window_extent(r)
        pad = 0.0 if float(t.get_rotation()) % 180.0 == 0.0 else \
            ROTATED_INK_PAD_PX
        for side, over in (("left", -bb.x0 + pad), ("right",
                                                    bb.x1 - w_px + pad),
                           ("bottom", -bb.y0), ("top", bb.y1 - h_px)):
            if over > tol_px:
                bad.append((t.get_text(), side, over))
    return bad


def _label_extent_x0(fig, ax, renderer):
    items = [t for t in ax.get_yticklabels() if t.get_text()]
    if ax.yaxis.label.get_text():
        items.append(ax.yaxis.label)
    if not items:
        return None
    return min(i.get_window_extent(renderer).x0 for i in items)


def _label_extent_y0(fig, ax, renderer):
    items = [t for t in ax.get_xticklabels() if t.get_text()]
    if ax.xaxis.label.get_text():
        items.append(ax.xaxis.label)
    if not items:
        return None
    return min(i.get_window_extent(renderer).y0 for i in items)


def _label_extent_x1(fig, ax, renderer):
    items = [t for t in ax.get_xticklabels() if t.get_text()]
    # A right-hand y axis (a twinx) also hangs past the right edge. [C48]
    if ax.yaxis.get_label_position() == "right":
        items += [t for t in ax.get_yticklabels() if t.get_text()]
        if ax.yaxis.label.get_text():
            items.append(ax.yaxis.label)
    if not items:
        return None
    return max(i.get_window_extent(renderer).x1 for i in items)


def fit_left_margin(fig, ax, pad_in=LEFT_PAD_IN):
    """Set subplots_adjust(left=) so the y tick labels AND the y title just
    clear the canvas edge by `pad_in`.  Draws once, measures, shifts.
    Returns the new `left`, or None if there was nothing to measure. [C39]
    """
    fig.canvas.draw()
    renderer = fig.canvas.get_renderer()

    x0_px = _label_extent_x0(fig, ax, renderer)
    if x0_px is None:
        return None

    shift = (x0_px - pad_in * fig.dpi) / (fig.get_figwidth() * fig.dpi)
    left = fig.subplotpars.left - shift
    fig.subplots_adjust(left=left)
    return left


def fit_left_margin_multi(fig, axes, pad_in=LEFT_PAD_IN):
    """fit_left_margin() for a stack of axes: measure ALL of them, shift once. [C47]
    """
    fig.canvas.draw()
    renderer = fig.canvas.get_renderer()

    x0_px = None
    for ax in axes:
        x = _label_extent_x0(fig, ax, renderer)
        if x is not None:
            x0_px = x if x0_px is None else min(x0_px, x)
    if x0_px is None:
        return None

    shift = (x0_px - pad_in * fig.dpi) / (fig.get_figwidth() * fig.dpi)
    left = fig.subplotpars.left - shift
    fig.subplots_adjust(left=left)
    return left


def fit_bottom_margin(fig, ax, pad_in=LEFT_PAD_IN):
    """Set subplots_adjust(bottom=) so the x tick labels AND the x title just
    clear the bottom edge.  Runs twice, because moving `bottom` changes the
    axes height and the locator can move the labels. [C46]
    """
    left = None
    for _ in range(2):
        fig.canvas.draw()
        y0_px = _label_extent_y0(fig, ax, fig.canvas.get_renderer())
        if y0_px is None:
            return None
        shift = (y0_px - pad_in * fig.dpi) / (fig.get_figheight() * fig.dpi)
        left = fig.subplotpars.bottom - shift
        fig.subplots_adjust(bottom=left)
    return left


def fit_right_margin(fig, ax, pad_in=LEFT_PAD_IN):
    """Set subplots_adjust(right=) so the last x tick label (and a right-hand
    y axis, if any) clears the right edge.  Pass the RIGHTMOST axes of a row.
    Runs twice, like fit_bottom_margin(). [C49]
    """
    right = None
    for _ in range(2):
        fig.canvas.draw()
        x1_px = _label_extent_x1(fig, ax, fig.canvas.get_renderer())
        if x1_px is None:
            return None
        w_px = fig.get_figwidth() * fig.dpi
        over = x1_px - (w_px - pad_in * fig.dpi)
        if over <= 0:
            return fig.subplotpars.right
        right = fig.subplotpars.right - over / w_px
        fig.subplots_adjust(right=right)
    return right


def center_title_on_canvas(fig, ax, which="y", pad_in=LEFT_PAD_IN):
    """Centre an axis title on the CANVAS instead of on its axes, clamped so
    its ink keeps `pad_in` from both canvas edges.  For a title longer than
    its axes (2026-09-16).  Returns the axes-fraction position it set. [C43]
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    box = ax.get_window_extent(r)
    dpi = fig.dpi
    if which == "y":
        label = ax.yaxis.label
        ext = label.get_window_extent(r).height
        canvas = fig.get_figheight() * dpi
        lo, hi = box.y0, box.y1
    else:
        label = ax.xaxis.label
        ext = label.get_window_extent(r).width
        canvas = fig.get_figwidth() * dpi
        lo, hi = box.x0, box.x1
    centre = canvas / 2.0
    # clamp: ink from centre - ext/2 to centre + ext/2 must stay inside
    centre = max(ext / 2.0 + pad_in * dpi, min(canvas - ext / 2.0 - pad_in * dpi, centre))
    frac = (centre - lo) / (hi - lo)
    # Only the axes-fraction half of the label position is ours to set. [C44]
    x, y = label.get_position()
    if which == "y":
        label.set_position((x, frac))
    else:
        label.set_position((frac, y))
    return frac


def wrap_title_at_unit(text):
    """`Achieved BW (GB/s)` -> `Achieved BW\n(GB/s)`; a title with no unit is
    returned unchanged."""
    if "\n" in text or " (" not in text:
        return text
    head, unit = text.rsplit(" (", 1)
    return head + "\n(" + unit


def fit_y_title(fig, ax, axis=None, allow_in=D_TOP_PAD_IN):
    """Break a rotated y title before its unit if it overhangs its plot box by
    more than `allow_in` per end.  Returns True if it wrapped.  Call after the
    top/bottom margins and BEFORE fit_left_margin(). [C45]
    """
    yaxis = ax.yaxis if axis is None else axis
    label = yaxis.label
    text = label.get_text()
    if not text or "\n" in text:
        return False
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    box = ax.get_window_extent(r)
    lb = label.get_window_extent(r)
    over_in = (lb.height - box.height) / 2.0 / fig.dpi
    if over_in <= allow_in:
        return False
    wrapped = wrap_title_at_unit(text)
    if wrapped == text:
        return False
    label.set_text(wrapped)
    return True


# ════════════════════════════════════════════════════════════════════════════
# PART 5 — LEGENDS THAT MEASURE THEMSELVES
# ════════════════════════════════════════════════════════════════════════════

def _finite_runs(ok):
    """[(start, stop), …] for each maximal run of True in a boolean array."""
    runs, i, n = [], 0, len(ok)
    while i < n:
        if ok[i]:
            j = i
            while j < n and ok[j]:
                j += 1
            runs.append((i, j))
            i = j
        else:
            i += 1
    return runs


def polyline_clearance(fig, ax, series, samples=48):
    """f(display-space boxes) -> smallest daylight from the drawn lines, in
    canvas inches (negative when a box covers ink).

    `series` is [(xs, ys, halo_pt), ...] in DATA coordinates; `halo_pt` is the
    line's half-width (or marker radius), so daylight is measured from the edge
    of the ink.  Segments are sampled in display space, so log axes work.  The
    axes geometry must be settled before this is called. [C28]
    """
    import numpy as np

    pts, halo = [], []
    for xs, ys, h in series:
        if len(xs) == 0:
            continue
        v = ax.transData.transform(
            np.column_stack([np.asarray(xs, dtype=float),
                             np.asarray(ys, dtype=float)]))
        # A non-finite point is a gap: matplotlib lifts the pen there. [C29]
        ok = np.isfinite(v).all(axis=1)
        for lo, hi in _finite_runs(ok):
            run = v[lo:hi]
            for i in range(len(run)):
                pts.append(run[i])
                halo.append(h)
                if i + 1 < len(run):
                    for t in range(1, samples + 1):
                        f = t / float(samples)
                        pts.append(run[i] + (run[i + 1] - run[i]) * f)
                        halo.append(h)
    if not pts:
        return lambda boxes: float("inf")
    xy = np.asarray(pts, dtype=float)
    X, Y = xy[:, 0], xy[:, 1]
    H = np.asarray(halo, dtype=float) / 72.0 * fig.dpi

    def gap(boxes):
        d = None
        for b in boxes:
            o = np.maximum.reduce([b.x0 - X, X - b.x1, b.y0 - Y, Y - b.y1])
            d = o if d is None else np.minimum(d, o)
        return float((d - H).min()) / fig.dpi

    return gap


def axes_clearance(fig, *axes):
    """polyline_clearance() over ALL the ink of one or more axes: every Line2D
    (marker radius as halo) and every LineCollection (e.g. errorbar I-bars).
    Pass a twinx child alongside its host. [C30]
    """
    parts = []
    for owner in axes:
        ink = []
        for ln in owner.lines:
            xy = ln.get_xydata()
            if len(xy) == 0:
                continue
            mk = ln.get_marker()
            halo = (0.5 * ln.get_markersize() + 0.5 * ln.get_markeredgewidth()
                    if mk not in (None, "none", "None", "", " ")
                    else 0.5 * ln.get_linewidth())
            ink.append((xy[:, 0], xy[:, 1], halo))
        for coll in owner.collections:
            lw = coll.get_linewidth()
            lw = float(lw[0]) if hasattr(lw, "__len__") and len(lw) else float(lw)
            for seg in coll.get_segments():
                if len(seg):
                    ink.append((seg[:, 0], seg[:, 1], 0.5 * lw))
        if ink:
            parts.append(polyline_clearance(fig, owner, ink))
    if not parts:
        return lambda boxes: float("inf")
    return lambda boxes: min(f(boxes) for f in parts)


# The legend that sizes itself: tries every shape (one block per ncol, then an
# L-shaped corner block + one-column tail) at the family size and keeps the
# first that clears the data.  The caller supplies `clearance`. [C31]
def autosize_legend(fig, ax, handles, clearance, *,
                    loc="upper left",
                    ceiling=FS_D_LEGEND, floor=FS_D_LEGEND, step=0.5,
                    ncols=(1, 2, 3, 4, 5, 6), split_tops=None,
                    min_gap_in=0.03, legend_kw=None, handle_pt=None,
                    order=None, edge_lw=D_LEGEND_EDGE_LW, debug=False):
    """Build the biggest legend that still clears the drawn data.

    fig, ax     the axes geometry must be SETTLED first (fit margins before)
    handles     the entries, in reading order
    clearance   f(list[Bbox]) -> inches, e.g. polyline_clearance(...)
    loc         corner of the (first) block; "lower ..." hangs the tail above
    ceiling     biggest size tried (FS_D_LEGEND)
    floor       smallest size tried; defaults to the ceiling (one size rule)
    ncols       column counts for the one-block shape
    split_tops  [(columns, entries), ...] for the corner block of the L
    min_gap_in  daylight a candidate must keep, canvas inches
    legend_kw   packing overrides merged over LEGEND_KW
    handle_pt   fixed handle length in points (for dash-pattern handles)
    order       f(handles, ncol) -> handles, e.g. a row-major transpose
    edge_lw     border width, also the seam the two L blocks overlap by

    Returns (artists, fontsize, shape, gap_in); shape is ("one", ncol) or
    ("split", ncol_top, n_top).  Print it: the result is measured per panel. [C32]
    """
    import matplotlib.patches

    kw = dict(LEGEND_KW, borderaxespad=0.0)
    if legend_kw:
        kw.update(legend_kw)
    for k in ("fontsize", "ncol", "loc", "bbox_to_anchor", "bbox_transform"):
        kw.pop(k, None)
    if split_tops is None:
        split_tops = [(nc, nc * rows) for nc in (1, 2, 3) for rows in (1, 2, 3, 4)]
    right = "right" in loc
    below = not loc.startswith("lower")       # where the tail hangs
    corner = ("upper " if below else "lower ") + ("right" if right else "left")

    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    axb = ax.get_window_extent(rend)

    def _block(items, nc, fs, anchor=None):
        k = dict(kw, fontsize=fs, ncol=nc)
        if handle_pt is not None:
            k["handlelength"] = handle_pt / fs
        if anchor is None:
            k["loc"] = loc
        else:
            k["loc"] = corner
            k["bbox_to_anchor"] = anchor
            k["bbox_transform"] = ax.transAxes
        return ax.legend(handles=(order(items, nc) if order else items), **k)

    def _one(fs, nc):
        return [_block(handles, nc, fs)]

    def _split(fs, ncol_top, n_top):
        """Corner block, then a one-column tail under it, on the same side."""
        if not 0 < n_top < len(handles):
            return None
        A = _block(handles[:n_top], ncol_top, fs)
        ax.add_artist(A)                      # so the next ax.legend() keeps it
        ab = A.get_window_extent(rend)
        seam = edge_lw * fig.dpi / 72.0       # tile the faces, no hairline
        x = ((ab.x1 if right else ab.x0) - axb.x0) / axb.width
        y = ((ab.y0 + seam if below else ab.y1 - seam) - axb.y0) / axb.height
        return [A, _block(handles[n_top:], 1, fs, anchor=(x, y))]

    def _boxes(arts):
        return [a.get_window_extent(rend) for a in arts]

    def _try(build):
        arts = build()
        if arts is None:
            return None
        bb = _boxes(arts)
        # A box that leaves the plot box is never a candidate. [C33]
        out = max(max(axb.x0 - b.x0, b.x1 - axb.x1,
                      axb.y0 - b.y0, b.y1 - axb.y1) for b in bb)
        g = clearance(bb) if out <= 0.5 else -abs(out) / fig.dpi
        for a in arts:
            a.remove()
        return g

    steps = int(round((ceiling - floor) / step)) + 1
    for i in range(steps):
        fs = ceiling - i * step
        cand = [(_try(lambda: _one(fs, nc)), ("one", nc)) for nc in ncols]
        best = max(cand, key=lambda t: t[0])
        if debug:
            print("    [%4.1f pt] one: " % fs
                  + " ".join("n%d=%+.3f" % (nc, g) for g, (_, nc) in cand))
        if best[0] < min_gap_in:
            sp = [(_try(lambda: _split(fs, nc, n)), ("split", nc, n))
                  for nc, n in split_tops]
            sp = [t for t in sp if t[0] is not None]
            if debug and sp:
                print("    [%4.1f pt] L:   " % fs
                      + " ".join("%dx%d=%+.3f" % (s[1], s[2], g) for g, s in sp))
            if sp:
                best = max([best] + sp, key=lambda t: t[0])
        if best[0] >= min_gap_in:
            gap, shape = best
            break
    else:
        gap, shape = best                     # nothing cleared: take the last

    arts = (_one(fs, shape[1]) if shape[0] == "one"
            else _split(fs, shape[1], shape[2]))
    if shape[0] == "one":
        frame_legend_design(arts[0])
        arts[0].get_frame().set_linewidth(edge_lw)
    else:
        # One L-shaped outline around both blocks; their own edges are hidden. [C34]
        A, B = _boxes(arts)
        for a in arts:
            frame_legend_design(a)
            a.get_frame().set_edgecolor("none")
        inv = fig.transFigure.inverted()
        if below:
            pts = ([(A.x0, A.y1), (A.x1, A.y1), (A.x1, B.y0),
                    (B.x0, B.y0), (B.x0, A.y0), (A.x0, A.y0)] if right else
                   [(A.x1, A.y1), (A.x0, A.y1), (A.x0, B.y0),
                    (B.x1, B.y0), (B.x1, A.y0), (A.x1, A.y0)])
        else:
            pts = ([(A.x0, A.y0), (A.x1, A.y0), (A.x1, B.y1),
                    (B.x0, B.y1), (B.x0, A.y1), (A.x0, A.y1)] if right else
                   [(A.x1, A.y0), (A.x0, A.y0), (A.x0, B.y1),
                    (B.x1, B.y1), (B.x1, A.y1), (A.x1, A.y1)])
        outline = matplotlib.patches.Polygon(
            inv.transform(pts), closed=True, transform=fig.transFigure,
            fill=False, edgecolor=LEGEND_EDGE, linewidth=edge_lw, zorder=12)
        fig.add_artist(outline)
        # The outline is a FIGURE artist: remove_legend() takes it off too. [C35]
        arts[0]._autosize_outline = outline
    return arts, fs, shape, gap


def remove_legend(arts):
    """Take an autosize_legend() result off the canvas, L outline included.
    Use this, not a.remove(), when several candidates are built. [C36]
    """
    for a in arts:
        outline = getattr(a, "_autosize_outline", None)
        if outline is not None:
            outline.remove()
            a._autosize_outline = None
        a.remove()


def strip_rows_height(rows, fontsize=None):
    """Height in inches of a `rows`-row legend strip at the family size,
    measured on a throwaway figure so two panels get the same number. [C41]
    """
    import matplotlib.pyplot as plt
    from matplotlib.lines import Line2D
    fs = FS_D_LEGEND if fontsize is None else fontsize
    fig = plt.figure(figsize=(FIG_W_DESIGN, 2.0))
    handles = [Line2D([], [], color=INK, marker="o", markersize=D_MARKER_SIZE,
                      linewidth=D_DATA_LW, label="Xg") for _ in range(rows)]
    leg = fig.legend(handles=handles, loc="upper center", ncol=1,
                     fontsize=fs, **dict(LEGEND_KW, **STRIP_KW))
    leg.get_frame().set_linewidth(D_LEGEND_EDGE_LW)
    fig.canvas.draw()
    h = leg.get_window_extent(fig.canvas.get_renderer()).height / fig.dpi
    plt.close(fig)
    return h


def set_margins_in(fig, left=None, right=None, bottom=None, top=None):
    """subplots_adjust() in INCHES, for a box two panels must share. Pass it
    AFTER the fitters have measured, and let check_ink_overflow() be the
    guard: pinning a margin can only clip if a label grew. [C67]
    """
    W, H = fig.get_figwidth(), fig.get_figheight()
    kw = {}
    if left is not None:
        kw["left"] = left / W
    if right is not None:
        kw["right"] = 1.0 - right / W
    if bottom is not None:
        kw["bottom"] = bottom / H
    if top is not None:
        kw["top"] = 1.0 - top / H
    fig.subplots_adjust(**kw)


def strip_canvas(rows, base_h=None):
    """(canvas height, strip height, axes top fraction) for a figure whose key
    is a `rows`-row strip above a base_h-tall (default FIG_H_PAIR) panel."""
    base = FIG_H_PAIR if base_h is None else base_h
    strip_h = strip_rows_height(rows)
    H = base + strip_h + STRIP_GAP_IN
    top = 1.0 - (D_TOP_PAD_IN + strip_h + STRIP_GAP_IN) / H
    return H, strip_h, top


def legend_strip(fig, handles, ncol, fontsize=None, handle_pt=None,
                 band_rows=None, **kw):
    """The strip itself: a figure legend under the top pad, centred.
    band_rows: the row count the canvas reserved; a shorter key is centred
    in that band. [C42]
    """
    fs = FS_D_LEGEND if fontsize is None else fontsize
    H = fig.get_figheight()
    packing = dict(LEGEND_KW, **STRIP_KW)
    if handle_pt is not None:
        packing["handlelength"] = handle_pt / fs
    packing.update(kw)
    if band_rows is None:
        leg = fig.legend(handles=handles, loc="upper center", ncol=ncol,
                         fontsize=fs,
                         bbox_to_anchor=(0.5, 1.0 - D_TOP_PAD_IN / H),
                         **packing)
    else:
        band_h = strip_rows_height(band_rows, fs)
        leg = fig.legend(handles=handles, loc="center", ncol=ncol,
                         fontsize=fs,
                         bbox_to_anchor=(0.5, 1.0 - (D_TOP_PAD_IN + band_h / 2) / H),
                         **packing)
    frame_legend_design(leg)
    return leg


# ════════════════════════════════════════════════════════════════════════════
# PART 6 — SCRIPT HELPERS (the small things every plot script repeats)
# ════════════════════════════════════════════════════════════════════════════

def read_csv(path):
    """All rows of a CSV file, as a list of dicts."""
    import csv
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def load_module(name, path):
    """Import a .py file by its path (a sibling script that is not a package)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, str(path))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def px_to_pt(fig, px):
    """Canvas pixels -> points."""
    return px * 72.0 / fig.dpi


def px_to_in(fig, px):
    """Canvas pixels -> inches."""
    return px / fig.dpi


def pt_to_px(fig, pt):
    """Points -> canvas pixels."""
    return pt * fig.dpi / 72.0


def save_figure(fig, stem, formats=("pdf", "png"), png_dpi=300, pdf_dpi=None):
    """Write `stem`.pdf and `stem`.png (PNG at png_dpi); return the paths.
    Never uses bbox_inches="tight": the canvas size is the printed size."""
    paths = []
    for ext in formats:
        path = f"{stem}.{ext}"
        dpi = png_dpi if ext == "png" else pdf_dpi
        if dpi is None:
            fig.savefig(path)
        else:
            fig.savefig(path, dpi=dpi)
        paths.append(path)
    return paths


def check_ink_overflow(fig, prefix=""):
    """ink_overflow(), printed and asserted: stop the render if any text ink
    leaves the canvas."""
    over = ink_overflow(fig)
    if over:
        print(prefix + "INK OUTSIDE CANVAS: " + "; ".join(
            f"{t!r} {side} by {px:.1f} px" for t, side, px in over))
    assert not over, "text ink leaves the canvas — see the line above"


def check_canvas(fig, width, height):
    """Assert the canvas is exactly width x height inches (a frozen canvas,
    PLOT_STYLE.md s1b)."""
    w, h = fig.get_size_inches()
    assert (round(w, 4), round(h, 4)) == (round(width, 4), round(height, 4)), (
        f"canvas {w} x {h} in != the frozen {width} x {height} in "
        f"(PLOT_STYLE.md s1b)")


# ════════════════════════════════════════════════════════════════════════════
# PART 7 — BREAKDOWN PAPER PANELS (path1 and path2 paper cuts)
# Shared by path1/breakdown/render_ldir_breakdown.py and
# path2/breakdown/render_gdir_breakdown.py: edit a value here and both panels
# change together.
# ════════════════════════════════════════════════════════════════════════════

# ── parameters ──────────────────────────────────────────────────────────────
BD_FIG_H = 6.6777          # canvas height; matches the left column (6.4277 + 0.25 on 2026-09-16)
BD_BOTTOM_IN = 0.432       # first-guess bottom margin (then measured)
BD_TOP_IN = 0.161          # top margin
BD_LEFT, BD_RIGHT = .15, .985   # first-guess left (then measured), right
BD_PAD_IN = 0.06           # canvas edge -> outermost ink, for the margin fits
BD_Y_MIN = 200             # the axis starts at the ~200 ns the bars omit
BD_Y_STEP = 100            # y tick step, ns
BD_BAR_W = 0.95            # bar width (0.72 / 0.66 -> 0.95 on 2026-09-16, "bar加粗")
BD_SEG_EDGE_LW = .7        # white edge between stacked blocks
BD_STRIP_W = 0.13          # side strip width
BD_STRIP_GAP = 0.035       # bar -> strip, strip -> strip
BD_STRIP_EDGE_LW = .5
BD_TOR_LW = 2.4            # the TOR residency I-mark
BD_TOR_CAP = .055          # half-width of its caps, x data units
BD_TOR_OFFSET = .105       # its distance left of the bar edge, x data units
BD_XTICK_PAD = 6           # x tick label <- spine
BD_XTICK_LINESPACING = 0.85
BD_TICK_GAP_PT = 3         # least white between two x tick labels
BD_TICK_RIGHT_PT = 2       # least white right of the last x tick label
BD_MARK_PAD_PX = 2         # a TOR mark's box grows by this for the legend test
# The key: one column in the upper-left corner, tight packing.
BD_LEGEND_KW = dict(loc="upper left", ncol=1, borderaxespad=.3, borderpad=.15,
                    handlelength=.35, handletextpad=.15, columnspacing=.15,
                    labelspacing=.05)
# The digits and the key walk DOWN from FS_D_TICK one point at a time until
# they fit; never below these floors (history: path1/breakdown/log.md C9-C10).
BD_SEG_PT_FLOOR = 16.0
BD_LEG_PT_FLOOR = 16.0
BD_PNG_DPI = 300


class BdSegmentTooSmall(AssertionError):
    """A segment's digits do not fit inside its box at the size tried."""


class BdLegendTooBig(AssertionError):
    """The key or the omission note, at the size tried, lands on a bar."""


def bd_load_renderer(name, path):
    """Import a breakdown data module (breakdown/path13 or path24), set its
    font rc and switch it to the paper style."""
    renderer = load_module(name, path)
    renderer.plt.rcParams.update({
        "font.family": ["Inter", "DejaVu Sans"],
        "font.weight": "medium",
        "axes.labelweight": "medium",
        "axes.titleweight": "medium",
        "pdf.fonttype": 42,
        "ps.fonttype": 42,
    })
    renderer.set_style("paper")
    return renderer


def bd_new_panel(xlim, y_max, positions, tick_labels):
    """The canvas and axes of a breakdown paper panel: design rc, y from
    BD_Y_MIN, x ticks at `positions`, y grid only, measured left and bottom
    margins.  Returns (fig, ax)."""
    import matplotlib.pyplot as plt
    apply_design_rc()
    fig, ax = plt.subplots(figsize=(FIG_W_DESIGN, BD_FIG_H))
    fig.subplots_adjust(left=BD_LEFT, right=BD_RIGHT,
                        bottom=BD_BOTTOM_IN/BD_FIG_H,
                        top=1-BD_TOP_IN/BD_FIG_H)
    ax.set(xlim=xlim, ylim=(BD_Y_MIN, y_max), ylabel="Latency (ns)")
    ax.set_xticks(positions, tick_labels)
    ax.set_yticks(range(BD_Y_MIN, y_max+1, BD_Y_STEP))
    for tick in ax.get_xticklabels():
        tick.set_linespacing(BD_XTICK_LINESPACING)
    ax.tick_params(axis="x", pad=BD_XTICK_PAD)
    frame_axes_design(ax, grid_axis="y")
    fit_left_margin(fig, ax, pad_in=BD_PAD_IN)
    fit_bottom_margin(fig, ax, pad_in=BD_PAD_IN)
    return fig, ax


def bd_digit_font(size):
    """The font of the in-bar digits."""
    from matplotlib.font_manager import FontProperties
    return FontProperties(family=FONT_FAMILY, weight=FONT_WEIGHT, size=size)


def bd_segment(ax, font, x, bottom, ns, color, hatch=None, number=None,
               text_color="white"):
    """One stacked block from data y `bottom` (already offset by BD_Y_MIN),
    with its value centred on the digit INK (not the font box).
    Returns (patch, text, ink extents)."""
    from matplotlib.textpath import TextPath
    patch = ax.bar(x, ns, bottom=bottom, width=BD_BAR_W, color=color,
                   hatch=hatch, edgecolor="white", linewidth=BD_SEG_EDGE_LW,
                   zorder=3)[0]
    number = f"{ns:g}" if number is None else number
    ink = TextPath((0, 0), number, prop=font).get_extents()
    text = ax.annotate(number, (x, bottom+ns/2),
                       xytext=(-(ink.x0+ink.x1)/2, -(ink.y0+ink.y1)/2),
                       textcoords="offset points", ha="left", va="baseline",
                       fontproperties=font, color=text_color, zorder=4)
    return patch, text, ink


def bd_strip(ax, x, bottom, ns, color):
    """One side strip (data y from `bottom`, already offset).  Returns the patch."""
    return ax.bar(x, ns, bottom=bottom, width=BD_STRIP_W, color=color,
                  edgecolor="white", linewidth=BD_STRIP_EDGE_LW, zorder=3)[0]


def bd_tor_mark(ax, x, y0, y1):
    """The TOR residency I-mark from y0 to y1 at x.  Returns its lines."""
    lines = ax.plot([x, x], [y0, y1], color=INK, linewidth=BD_TOR_LW,
                    solid_capstyle="butt", zorder=5)
    for y in (y0, y1):
        lines += ax.plot([x-BD_TOR_CAP, x+BD_TOR_CAP], [y, y], color=INK,
                         linewidth=BD_TOR_LW, solid_capstyle="butt", zorder=5)
    return lines


def bd_legend(ax, handles, fontsize):
    """The panel key (BD_LEGEND_KW) in the design legend frame."""
    legend = ax.legend(handles=handles, fontsize=fontsize, **BD_LEGEND_KW)
    frame_legend_design(legend)
    return legend


def bd_push_ticks_inside(fig, ax, positions):
    """Keep every x tick label on the canvas at its fixed size: the labels are
    pushed left, last first, keeping BD_TICK_GAP_PT between neighbours.  Call
    after fig.canvas.draw().  Returns the new tick positions (data x)."""
    rend = fig.canvas.get_renderer()
    ticks = ax.get_xticklabels()
    widths = [tick.get_window_extent(rend).width for tick in ticks]
    gap = BD_TICK_GAP_PT*fig.dpi/72
    right = fig.bbox.x1-BD_TICK_RIGHT_PT*fig.dpi/72
    centers = [ax.transData.transform((x, 0))[0] for x in positions]
    centers[-1] = min(centers[-1], right-widths[-1]/2)
    for i in range(len(centers)-2, -1, -1):
        centers[i] = min(centers[i], centers[i+1]-(widths[i]+widths[i+1])/2-gap)
    tick_positions = [ax.transData.inverted().transform((x, 0))[0] for x in centers]
    ax.set_xticks(tick_positions, [tick.get_text() for tick in ticks])
    return tick_positions


def bd_check_digits(fig, labels, seg_pt, bleed_pt=0.0):
    """Raise BdSegmentTooSmall if a block's digits (plus 0.8 pt across,
    0.6 pt up; the height may bleed by `bleed_pt`) do not fit its box.
    `labels` is [(text, patch, ink)].  Call after fig.canvas.draw()."""
    import matplotlib.pyplot as plt
    rend = fig.canvas.get_renderer()
    for text, patch, ink in labels:
        box = patch.get_window_extent(rend)
        if not ((ink.width+.8)*fig.dpi/72 < box.width
                and (ink.height+.6-bleed_pt)*fig.dpi/72 < box.height):
            plt.close(fig)
            raise BdSegmentTooSmall((text.get_text(), seg_pt, ink.width,
                                     ink.height, box.width, box.height))


def bd_check_legend(fig, legend, note, patches, markers, leg_pt):
    """Raise BdLegendTooBig if the key or the note overlaps each other, a
    bar, a strip or a TOR mark.  Call after fig.canvas.draw()."""
    import matplotlib.pyplot as plt
    from matplotlib.transforms import Bbox
    rend = fig.canvas.get_renderer()
    legend_box = legend.get_window_extent(rend)
    note_box = note.get_window_extent(rend) if note else None
    if note_box is not None and legend_box.overlaps(note_box):
        plt.close(fig)
        raise BdLegendTooBig(("note overlaps legend", leg_pt))
    for artist in patches+markers:
        box = artist.get_window_extent(rend)
        if artist in markers:
            p = BD_MARK_PAD_PX
            box = Bbox.from_extents(box.x0-p, box.y0-p, box.x1+p, box.y1+p)
        if legend_box.overlaps(box):
            plt.close(fig)
            raise BdLegendTooBig(("legend overlaps a bar or mark", leg_pt))
        if note_box is not None and note_box.overlaps(box):
            plt.close(fig)
            raise BdLegendTooBig(("note overlaps a bar or mark", leg_pt))


def bd_check_ink(fig, leg_pt):
    """Raise BdLegendTooBig if any text ink leaves the canvas."""
    import matplotlib.pyplot as plt
    if ink_overflow(fig):
        over = ink_overflow(fig)
        plt.close(fig)
        raise BdLegendTooBig(("ink leaves the canvas", leg_pt, over))


def bd_render_walking_sizes(render, *args):
    """Call render(*args, seg_pt=, leg_pt=) from FS_D_TICK down, one point at a
    time for whichever of the digits or the key did not fit, and stop at the
    first size pair that renders.  Returns (seg_pt, leg_pt)."""
    seg_pt = leg_pt = FS_D_TICK
    while True:
        try:
            render(*args, seg_pt=seg_pt, leg_pt=leg_pt)
            return seg_pt, leg_pt
        except BdSegmentTooSmall as exc:
            print(f"  segment digits {seg_pt:g} pt: {exc.args[0][0]!r} does not fit "
                  f"its box -> trying {seg_pt - 1:g}")
            seg_pt -= 1
            if seg_pt < BD_SEG_PT_FLOOR:
                raise
        except BdLegendTooBig as exc:
            print(f"  key and note {leg_pt:g} pt: {exc.args[0][0]} {exc.args[0][2:] if len(exc.args[0]) > 2 else ''} -> trying {leg_pt - 1:g}")
            leg_pt -= 1
            if leg_pt < BD_LEG_PT_FLOOR:
                raise
