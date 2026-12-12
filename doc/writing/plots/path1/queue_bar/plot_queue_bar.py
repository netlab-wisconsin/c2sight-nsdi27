#!/usr/bin/env python3
"""queue_bar — where one request waits when its own path is at its ceiling.

Figure work order 2026-09-02 F5.  One figure per path, one horizontal stacked
bar per requester, drawn at that path's SELF-LOAD ceiling: the load is the same
kind of request, from the same requester, to the same home, on disjoint
addresses (doc/writing/understanding/log.md §1.1).  Directed pressure (sfb,
dram_rw) is a different question and stays in its own lat-bw figures.

    Host R   a host core's read, at the host read ceiling of this path
    Dev R    the CXL device's read, at the device read ceiling of this path
    Host W   a host core's WRITEBACK (CLFLUSH + MFENCE on a dirty line), at
             the host writeback ceiling of this path -- the load being 31
             cores doing the same seed-then-flush loop (2026-09-03 same-op
             self-load, doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md)
    Dev W    not measured yet

Since 2026-09-03 the PATH 2 and PATH 4 figures draw only the host READ bars;
`Dev R` and `Host W` are switched off in BARS_DRAWN, which says why.

EACH BAR HAS ITS OWN X AXIS.  On Path 2 the host bar is 408 ns and the device
bar is 13 184 ns; one shared linear scale turns the host bar into a sliver, and
a log scale would make the segment PROPORTIONS -- the only thing this figure
is for -- unreadable.  So the caption says: compare the proportions inside a
bar, never the lengths across bars.

SEGMENTS.  Every segment is a difference of NESTED counter windows, so nothing
is counted twice and the stack closes on the measured p50 exactly:

    Core       p50 minus everything the CHA windows cover: core front end + mesh
    IRQ        RxC_OCCUPANCY/INSERTS.IRQ -- waiting at the CHA before a TOR
               entry is allocated
    TOR Svc    the unloaded TOR residency: one CHA visit plus memory service
    TOR Queue  the requester CHA's TOR residency above that, minus whatever a
               nested inner window accounts for
    Home RRQ   Path 4 only: the HOME CHA's own TOR window (RRQ class), which is
               nested inside the requester's
    Home WBQ   the same idea on a WRITE bar: a far writeback reaches the home
               on the WBQ, not the RRQ
    RPQ        the memory controller's read-pending queue, nested inside that
    Other      the un-localized remainder, hatched -- and on a bar with no
               decomposition at all, the whole growth

A bar whose only segments are `Unloaded` + `Other` is not an unfinished bar.
On Path 1 and Path 3 the growth from zero load to the ceiling is 1.4-1.8 ns:
there is nothing to decompose, and that flatness is the result.

Usage:
    python3 doc/writing/plots/path1/queue_bar/extract_queue_bar.py   # freeze first
    python3 doc/writing/plots/path1/queue_bar/plot_queue_bar.py            # all four
    python3 doc/writing/plots/path1/queue_bar/plot_queue_bar.py --path 4
"""
from __future__ import annotations

import argparse
import csv
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.font_manager import FontProperties                 # noqa: E402
from matplotlib.patches import Patch                               # noqa: E402
from matplotlib.textpath import TextPath                           # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
from paperstyle import (apply_design_rc, new_figure, frame_axes_design,  # noqa: E402
                        frame_legend_design, ink_overflow, LEGEND_KW_TIGHT,
                        INK, FIG_W_DESIGN, FS_D_TICK, FS_D_INPLOT,
                        fit_left_margin_multi, fit_bottom_margin)

DATA = os.path.join(HERE, "data")

# THE SEGMENT PALETTE IS MUTED SINCE 2026-09-09 (author: "bar 的颜色换成饱和度
# 和亮度稍低的颜色，现在白色有点看不见").  Every number written inside a bar and
# every 0.9 pt seam between two segments is WHITE, and white needs a dark
# enough ground: on the old fills `TOR Svc` gave it 4.42:1 -- under the 4.5:1
# WCAG floor -- and the two light fills gave the SEAM 2.17:1 (`Core`) and
# 2.35:1 (`TOR Queue`), which is why the white lines disappeared.
#
# So each fill drops in OKLCH lightness AND chroma, keeping its hue.  MEASURED
# (validate_palette.js, light, --pairs all, and WCAG against white / INK):
#
#   key       old      new      okL          okC          white   INK
#   core      #eda100  #d0901d  .764 -> .700 .161 -> .140  2.73    7.21
#   irq       #008300  #1a7817  .529 -> .501 .180 -> .155  5.61    -
#   tor_svc   #2a78d6  #3779cc  .575 -> .575 .163 -> .145  4.40*   -
#   tor_q     #4fb3e6  #4da3cf  .728 -> .680 .118 -> .105  -       6.99
#   home_rrq  #8e2649  #892d4a  .442 -> .442 .141 -> .127  8.27    -
#   home_wbq  #c76a86  #a64f6b  .639 -> .544 .121 -> .118  5.31    -
#   unloaded  #c3c2b7  #b9b8ad  .812 -> .780 .015 -> .015  -       9.86
#
# TWO FILLS DID NOT MOVE IN THAT PASS, and that was a result, not an
# omission.  `rpq` #1a5fa8 and `other`/`inside_dev` #4a3aa7 were already the
# darkest slots (white read on them at 6.5:1 and 8.6:1), and they were what
# the palette's separation hung on: the worst pair was #4a3aa7 <-> #1a5fa8 at
# dE 4.8 (deutan), so darkening either one closed the only gap left.
# REJECTED for the same reason: darkening `tor_svc` to okL .535 (#2d6dbc),
# which would have bought white 5.2:1 but cut TOR Svc <-> RPQ from dE 9.6 to
# 5.1 (normal vision) -- a segment pair that sits side by side in every bar.
# `tor_svc` therefore loses chroma only, and its white value keeps the 4.40:1
# it always had (*).  Net against the old palette: worst deutan pair
# UNCHANGED at 4.8, worst normal-vision pair 9.6 -> 9.2, and the two
# contrast-vs-surface WARNs improve from 2.11 / 2.29 to 2.66 / 2.74.
#
# THAT WAS THE 2026-09-09 STATE.  On 2026-09-10 `rpq` left the blue family
# altogether (its own note below), so the two constraints above that named it
# -- the 4.8 dE floor against `other`, and the 9.6 -> 9.2 `tor_svc` pair --
# no longer bind.  The palette's worst pair is now `other` <-> `tor_svc`,
# deutan dE 9.6.  Nothing else in this table changed.
#
#   home_rrq  the home CHA's own window (Path 4 only).  #8e2649 was fig1b's
#             "GDir Lkup"; #892d4a is that hue with the chroma pulled in.
#   rpq       a fill on the per-path sheets (`kind=added`) and a nested
#             block on the knees / threads / chain sheets, where it is drawn
#             INSIDE `tor`.
SEG = {
    "core":       ("Core",       "#d0901d", None,   INK),
    "irq":        ("IRQ",        "#1a7817", None,   "white"),
    "tor_svc":    ("TOR Svc",    "#3779cc", None,   "white"),
    # "TOR Queue" and "Home RRQ" until 2026-09-09.  The legend is ONE ROW now
    # (see the legend block in draw()), and one row of six entries at 20 pt is
    # 9.0 in against a 6.6 in canvas: the two longest labels are what the row
    # costs, and PLOT_STYLE.md s2's rule is to abbreviate before shrinking
    # type.  Both short forms are the family's own idiom -- the knees sheet
    # already writes this same key "TOR" -- and they sit beside "IRQ" and
    # "RPQ", which were never spelled out either.  caption.tex and writing.tex
    # follow the legend, per VOCABULARY.md.
    "tor_q":      ("TOR Q",      "#4da3cf", None,   INK),
    "home_rrq":   ("RRQ",        "#892d4a", None,   "white"),
    # TEAL, NOT BLUE, SINCE 2026-09-10 (author, on
    # `path2/figs/selfload_pair_path2.pdf`: "change the color of RPQ, not
    # blue").  `rpq` is NEVER drawn on the page: it is a nested block, so it
    # is drawn on top of another fill, and it has TWO grounds.  On the Path 2
    # sheets that ground is `tor` #3779cc, and #1a5fa8 was that same blue one
    # step darker -- normal-vision dE 9.2, the palette's worst normal pair and
    # the only one whose halves touch.  On the Path 4 sheets the ground is
    # `home_rrq` #892d4a, because `rpq` nests inside the home window, not
    # beside it.  So the hue had to clear a blue AND a wine, which is what
    # ruled the purples out: the best of them (#782e77, okL .435 / okC .140 /
    # okH 328) scored CVD 8.2 / normal 8.4 and its worst pair was `home_rrq`
    # -- it fixed Path 2 by breaking Path 4, and the rendered P4 threads sheet
    # showed the sliver sinking into the wine.
    # CHOSEN BY SWEEP, NOT BY EYE (validate_palette.js's own math over OKLCH
    # L .435-.76 x C .10-.19 x H, blue and cyan H 205-300 excluded by the
    # author, scored twice: against the fills that share a SHIPPING sheet with
    # `rpq` -- `core` `irq` `tor` `home_rrq` `home_wbq` `unknown`, i.e.
    # queue_bar_path{2,4}_threads, queue_bar_path2_knees and
    # selfload_pair_path{2,4} -- and again against `tor_q` `wpq` `other`,
    # which only meet it on the demoted per-path and chain sheets).
    # #3fa38a is okL .650 / okC .100 / okH 174.  MEASURED: on the shipping set
    # worst CVD dE 9.9 (`home_wbq`) and worst normal dE 17.2 (`irq`); on the
    # variant set 9.8 / 10.7 (`tor_q`); tritan 7.3; INK reads on it at 6.39:1
    # and it clears the surface floor at 3.00:1 -- better than the three fills
    # already carrying that WARN (2.32 / 2.66 / 2.74).  Against #1a5fa8's
    # 4.8 / 9.2 / 4.0 it clears the CVD target (8.0) the old fill never met,
    # and on its two grounds it goes from dE 9.2 (`tor`) and 22.0
    # (`home_rrq`) to 18.0 and 30.8.
    # IT IS A TEAL, NOT A SECOND GREEN.  That objection retired #7fbf7f on
    # 2026-09-03 for `home_wbq`, and it was right there: that candidate sat at
    # `irq`'s own hue.  This one is 31 degrees off it with normal dE 17.2 and
    # 0.15 of okL between them, the two never touch on a bar (`irq` is the
    # first added segment, `rpq` hangs at the end of `tor`), and no other hue
    # family clears both grounds.
    # REJECTED, with numbers, in log.md: the light rose band at H 0-6 (the
    # best score of all -- CVD 11.2 -- but it is `home_wbq`'s hue and
    # ROLE_HUE's `host_wr_rfo`, so a lighter tint of it would claim a role
    # this segment does not have); the H 302-316 violets (CVD 13.7 on the
    # shipping set, but 6-8 against `other` #4a3aa7 on the per-path sheets);
    # olive H 100-130 (CVD 5.9, and 10.6 normal against `irq`); the browns at
    # H 40-60 (protan 2.1 against `irq`, deutan 2.3 against the residual red:
    # they collapse onto both); the dark teals at okL .50 (okC .086, under the
    # 0.10 chroma floor -- the validator calls them gray); and the vivid
    # magenta #870379 (CVD 9.0 but okC .190, louder than every other fill on
    # a family the 2026-09-09 pass had just muted).
    "rpq":        ("RPQ",        "#3fa38a", None,   INK),
    # The write-side twin of RRQ, same role and same nesting: a far WRITEBACK
    # arrives at the home CHA on the WBQ, not the RRQ.  #a64f6b is a LIGHTER
    # TINT OF THE SAME HUE, so "the home's own queue" reads as one idea across
    # the read and write bars while the label says which queue it is; the two
    # never appear in one bar.  validate_palette.js, 2026-09-03 on the
    # pre-mute pair and re-run 2026-09-09 on this one: vs RRQ dE 19.0
    # (deutan), vs TOR Svc -- its neighbour on the P4 write bar -- 13.1
    # (protan), and it adds no new failure to the worst pair above.
    # REJECTED: #7fbf7f (a green: passes CVD at dE 21.0 against IRQ but puts
    # two greens in one legend AND trips the contrast-vs-surface floor at
    # 2.12); #e0a3b4 (dE 3.3 against the Unloaded gray -- worse than anything
    # already in the palette).
    "home_wbq":   ("WBQ",        "#a64f6b", None,   "white"),
    # An UNSPLIT bar's unloaded part spans Core AND TOR Svc, so it must not
    # reuse either of their fills -- an identical swatch under two names is
    # the one thing the archived figure's palette note forbids.  #b9b8ad is
    # that figure's own neutral, muted with the rest, and it carries no
    # category on purpose.
    "unloaded":   ("Unloaded (unsplit)", "#b9b8ad", None, INK),
    "host_prq":   ("Host PRQ",   "#1a7817", None,   "white"),
    "inside_dev": ("Inside device", "#4a3aa7", "\\\\", "white"),
    "other":      ("Other",      "#4a3aa7", "//",   "white"),
}
# THE HATCH IS DARK SINCE 2026-09-09, and it was the worst of the white-on-
# white the author reported.  A hatch takes the patch's EDGE colour
# (matplotlib Patch._set_edgecolor -> _hatch_color), and this figure strokes
# every segment with a white seam, so `Other` was white lines over a violet
# fill with a WHITE number written across them -- on the Path 2 HDM bar the
# "957" was drawn straight through its own hatch.  #2b1474 is #4a3aa7's own
# hue at okL .30: 1.7:1 against the fill, so the texture still reads, and the
# white value now sits on a solid dark ground everywhere it lands.
# The fill's edge stays white -- the hatch is a SECOND patch over the first.
HATCH_INK = "#2b1474"
HATCH_LW = 1.6          # design canvas: prints at 0.8 pt
ORDER = ["core", "unloaded", "irq", "host_prq", "tor_svc", "tor_q",
         "home_rrq", "home_wbq", "rpq", "inside_dev", "other"]

BAR_H = 0.62
TOP_IN = 0.04           # PLOT_STYLE.md s1's headroom over the legend
TOTAL_PAD_FRAC = 0.008  # canvas fractions kept right of the last total label
# THE DESIGN-CANVAS TYPE BLOCK (PLOT_STYLE.md s2 / s2b), 2026-09-08.  This
# sheet is 6.6 in wide -- a design canvas -- but it called apply_paper_rc()
# and carried print-size numbers, so its ticks, its x title and its legend
# were drawn at 7.0 and printed at 3.5 pt, and its in-bar values at 9.0 (4.5
# pt printed).  Both are far under PLOT_STYLE.md s2's 6.0 pt floor.  The row
# label is an AXIS TITLE (set_ylabel), so it takes the shared size like every
# other word on the axes.
#
# ONE SIZE ON THE WHOLE SHEET SINCE 2026-09-09 (author: "bar 里的字字号也是 20,
# 和 x y legend 都一样").  The in-bar value and the total beside the bar were
# FS_D_INPLOT = 19 -- the design family's in-plot LABEL size -- while every
# word on the axes and in the legend was FS_D_TICK = 20.  A 1 pt difference is
# not a difference in KIND, and on a sheet whose only content is a bar and its
# own numbers it reads as a mistake, so the two in-plot sizes come UP to the
# shared 20.  Nothing else on the sheet moves.  The cost is paid in bar
# thickness, which the block below re-solves.
FS_BAR = FS_D_TICK
FS_ROW = FS_D_TICK
FS_TOT = FS_D_TICK

# ── HOW THICK A BAR HAS TO BE TO HOLD ITS OWN NUMBER, 2026-09-08 ────────────
# A value written INSIDE a bar is only legible while the bar is taller than the
# digit's ink.  Where it is not, the glyph's top and bottom fall on the white
# ground -- and these numbers are written in WHITE on the dark segments, so the
# part that overhangs simply disappears and the reader sees a clipped digit.
# That is a PLACEMENT fault, not a type-size one (PLOT_STYLE.md s1b: the size
# is not in the budget), so it is fixed by giving the bar the row's spare
# height and, where the row has none to give, by not writing the number.
#
# The three numbers below are MEASURED, not assumed from the point size:
#   BAR_EDGE_IN    every bar patch strokes a 0.9 pt white edge OVER its own
#                  fill, so 0.9 pt of the patch is not coloured.
#   digit_ink_in() the font's own ink box for the digits -- 0.2076 in for
#                  Inter at FS_BAR = 20, which is the number PLOT_STYLE s2's
#                  shared type size costs in HEIGHT.
#   VALUE_*        the daylight between the digit's ink and the fill's edge:
#                  what a bar is grown to give (WANT), and the least a number
#                  will be written into (MIN).
#   BAR_PANEL_MIN  2026-09-09 (author: "bar 变宽").  The thickness above was a
#                  FLOOR only -- a bar grew to what its digit needed and no
#                  further -- so on a panel the one-row legend has just made
#                  taller the bar stayed the same 0.24 in and the extra room
#                  became white space above and below it.  A rule-less bar now
#                  takes at least this fraction of its panel, which is the
#                  only lever left: the canvas is frozen (PLOT_STYLE.md s1b)
#                  and BAR_H is a share of a window this pass re-solves.
BAR_EDGE_LW = 0.9                       # the bar patch's white edge, pt
BAR_EDGE_IN = BAR_EDGE_LW / 72.0
VALUE_DAYLIGHT_IN = 0.020               # wanted, each side
VALUE_MIN_DAYLIGHT_IN = 0.004           # required, each side
BAR_PANEL_MIN = 0.72                    # of a panel a rule-less bar always takes
BAR_PANEL_MAX = 0.90                    # of a panel a rule-less bar may take
_INK_CACHE = {}


def digit_ink_in(fs=FS_BAR):
    """The ink height of a digit at `fs` points, in inches, from the font.

    Keyed on the FAMILY as well as the size: the rc is applied inside draw(),
    so a caller that touches this before then would otherwise cache the
    fallback font's metrics for the rest of the process.
    """
    fam = tuple(plt.rcParams["font.family"])
    if (fs, fam) not in _INK_CACHE:
        fp = FontProperties(family=list(fam), size=fs)
        _INK_CACHE[(fs, fam)] = (TextPath((0, 0), "0123456789", prop=fp)
                                 .get_extents().height / 72.0)
    return _INK_CACHE[(fs, fam)]


def bar_want_in(fs=FS_BAR):
    """The bar thickness that holds a digit with the daylight we want."""
    return digit_ink_in(fs) + 2.0 * VALUE_DAYLIGHT_IN + BAR_EDGE_IN


def value_fits(bar_in, fs=FS_BAR):
    """Is a bar `bar_in` inches thick able to hold its own number?"""
    return (bar_in - BAR_EDGE_IN
            >= digit_ink_in(fs) + 2.0 * VALUE_MIN_DAYLIGHT_IN)


# WHICH BARS EACH PATH FIGURE DRAWS (author, 2026-09-03).
#
# The frozen CSVs under data/ keep every bar; this set says which of them reach
# the canvas, so putting one back is deleting one string -- no re-extraction,
# no number moves.  Path 1 and Path 3 are untouched (they are not listed, and
# an unlisted path draws everything its CSV holds).
#
# Path 2 and Path 4 drop `Dev R` and `Host W`, the same two series the bwlat
# curves drop (path2/bwlat/plot_gdir_bwlat.py, PATH_SERIES_DRAWN), because this
# figure decomposes the top of that curve and the two must agree on what they
# show:
#
#   Dev R    almost the whole bar is `Inside device` -- 12 249 of 13 184 ns on
#            Path 2 -- because the host counters stop at the device IP.  It is
#            a statement about the DCOH, not about a host queue, and it is the
#            bar that forces the per-bar x axis.
#   Host W   its load stops at 16.9 / 8.1 GB/s on CLFLUSH's ordering rule, so
#            it is not the path's ceiling the other bars are drawn at.
#
# Both keep their homes: doc/closed_issues/device_bw_lat/README.md and
# doc/opened_issues/wr_selfload/README.md.
BARS_DRAWN = {
    2: ["Host R", "Host R (HDM)"],
    4: ["Host R"],
}


def load(path_id):
    f = os.path.join(DATA, "segments_path%d.csv" % path_id)
    keep = BARS_DRAWN.get(path_id)
    bars = {}
    order = []
    for r in csv.DictReader(open(f, newline="")):
        b = r["bar"]
        if keep is not None and b not in keep:
            continue
        if b not in bars:
            bars[b] = {"segs": [], "meta": r}
            order.append(b)
        bars[b]["segs"].append((r["segment"], float(r["ns"])))
    return [(b, bars[b]) for b in order]


def nice_ticks(hi, n=4):
    import math
    raw = hi / n
    mag = 10 ** math.floor(math.log10(raw))
    for m in (1, 2, 2.5, 5, 10):
        if m * mag >= raw:
            step = m * mag
            break
    ticks, t = [], 0.0
    while t <= hi + step * 0.01:
        ticks.append(t)
        t += step
    return ticks


def fit_ticks(ax, total, hi, gap_pt=6.0):
    """nice_ticks(), thinned until the labels clear each other on THIS panel."""
    fig = ax.get_figure()
    fig.canvas.draw()
    aw = ax.get_window_extent().width
    for n in (4, 3, 2, 1):
        ticks = nice_ticks(total, n)
        probe = ax.text(0.0, 0.0, "%g" % ticks[-1], fontsize=FS_D_TICK)
        fig.canvas.draw()
        w = probe.get_window_extent().width
        probe.remove()
        step = (ticks[1] - ticks[0]) if len(ticks) > 1 else hi
        if step / hi * aw >= w + gap_pt * fig.dpi / 72.0:
            return ticks
    return ticks


def draw(path_id, out_png=True):
    apply_design_rc()
    bars = load(path_id)
    n = len(bars)
    height = 0.60 * n + 1.05            # room for the legend row and x titles
    fig, axes = plt.subplots(n, 1, figsize=(FIG_W_DESIGN, height))
    if n == 1:
        axes = [axes]

    used, totals, values, spans, panels = [], [], [], [], []
    for ax, (label, rec) in zip(axes, bars):
        segs = sorted(rec["segs"], key=lambda s: ORDER.index(s[0]))
        total = float(rec["meta"]["total_ns"])
        x = 0.0
        for key, ns in segs:
            if ns <= 0:
                continue
            lab, fill, hatch, ink = SEG[key]
            ax.barh([0], [ns], left=[x], height=BAR_H, color=fill,
                    edgecolor="white", linewidth=BAR_EDGE_LW, zorder=3)
            # THE HATCH IS A SECOND PATCH, 2026-09-09.  matplotlib takes a
            # patch's hatch colour from its EDGE colour, and the seam between
            # two segments has to stay white, so one patch cannot have a white
            # seam and a dark hatch.  This one has no edge (linewidth 0) and no
            # fill, and carries the texture alone.
            if hatch:
                ax.barh([0], [ns], left=[x], height=BAR_H, color="none",
                        hatch=hatch, edgecolor=HATCH_INK, linewidth=0,
                        zorder=3.5)
            if key not in used:
                used.append(key)
            # In-bar value, only where it fits.  THE THRESHOLD IS THE
            # NUMBER'S OWN WIDTH SINCE 2026-09-08 and the numbers are drawn in
            # a SECOND PASS, after the margins and the legend are final, so
            # the width is measured on the box the sheet actually prints.  It
            # was a flat 5.5 % of the total, which at FS_BAR = 9.0 happened to
            # be about right and at FS_D_INPLOT is not -- the 28 / 29 / 64 ns
            # segments of the Path 2 host bar each printed a number wider than
            # the segment it sat in.
            values.append((ax, x + ns / 2.0, ns, ink))
            x += ns
        # The p25-p75 rule can reach PAST the median-stacked bar -- on a
        # bimodal write bar the p75 is 40 % beyond it -- so the axis has to
        # hold the rule, not just the stack.  Clipping it would hide exactly
        # the asymmetry the rule is there to show.
        p25m, p75m = rec["meta"].get("p25_ns"), rec["meta"].get("p75_ns")
        span = max(total, float(p75m) if p75m else 0.0)
        hi = span * 1.10
        ax.set_xlim(0, hi)
        # TIGHTER SINCE 2026-09-08, and it is free: the old window left 0.29
        # units of empty canvas under the bar and 0.30 over the p25-p75 rule,
        # which is 30 % of the panel height.  Reclaiming it makes the bar
        # 1.43x thicker on the SAME canvas -- move 3 in PLOT_STYLE.md s1b --
        # which is what the 19 pt in-bar digits need.  The bar spans -0.31 to
        # 0.31 and the rule's caps reach 0.558, so this keeps 0.07 / 0.08 of
        # daylight at each end.
        ax.set_ylim(-0.38, 0.64)
        # A PANEL THAT DRAWS NO p25-p75 RULE KEEPS NONE OF THAT ROOM, and the
        # window is re-solved for it in the second pass, once the panel's own
        # height in inches is final.  Path 2 and Path 4 carry no p25/p75 in
        # their frozen CSVs, so on those two sheets the 0.33 units above the
        # bar were reserved for a rule that is never drawn -- 0.111 in of the
        # Path 2 panel's 0.283 -- while the bar itself was too thin to hold a
        # 19 pt digit.  Path 1 and Path 3 DO carry p25/p75, so they keep the
        # window above unchanged and their bars do not move.
        panels.append((ax, bool(rec["meta"].get("p25_ns")
                                and rec["meta"].get("p75_ns"))))
        ax.set_yticks([])
        # THE TICK COUNT IS MEASURED SINCE 2026-09-08, in the second pass
        # below with the in-bar values: four ticks of 20 pt digits need 2.6 in
        # and the panel is 2.7 in wide once the row label has taken its share,
        # so `0 1000 2000 3000` ran together into one word.  Fewer ticks is a
        # legal move (PLOT_STYLE.md s1b: the axis), shrinking the digits is not.
        spans.append((ax, total, hi))
        frame_axes_design(ax, grid_axis="x")
        # ANCHOR THE TOTAL TO THE SPINE, not to the data.  In data
        # coordinates a 13 184 ns label starts inside the axes and runs off
        # the canvas; matplotlib clips it silently.
        end = "%.0f ns" % total
        sf = rec["meta"].get("stall_frac")
        if sf and float(sf) > 0.02:
            end += " (%.0f %%)" % (100.0 * float(sf))
        totals.append(ax.text(1.008, 0.5, end,
                              transform=ax.transAxes, ha="left", va="center",
                              fontsize=FS_TOT, color=INK,
                              fontweight="semibold", zorder=6, clip_on=False))
        # A bimodal bar says so on its face.  The rule above it is the
        # SAMPLE-level p25-p75, not the spread of the repetition medians, and
        # without the stall share a reader would take the median for the
        # typical case -- which on the write bars it is not.

        # ONE LINE SINCE 2026-09-08, and the stall share moved to the total.
        # The label was two lines (three on a bimodal bar); at FS_D_TICK two
        # lines are 0.56 in against a panel that this canvas leaves 0.28 in
        # tall, so the second line landed in the next panel.  One line is
        # 0.26 in and fits, and it pays in left margin, which fit_left_margin
        # solves.  A bimodal bar still says so on its face -- the share is a
        # bare parenthetical after the total now, the idiom the knees sheet
        # already uses.
        ax.set_ylabel("%s  %.0f GB/s" % (label, float(rec["meta"]["load_gb_s"])),
                      rotation=0, ha="right", va="center",
                      fontsize=FS_ROW, labelpad=8)
        # The sample-level p25/p75, where the source carries it.  It is the
        # spread of the loaded samples, not of the repetition medians, and it
        # is what says whether a flat bar is flat or bimodal.
        p25, p75 = p25m, p75m
        if p25 and p75:
            lo, hi2 = float(p25), float(p75)
            ax.plot([lo, hi2], [BAR_H * 0.78] * 2, color=INK, lw=1.1, zorder=7,
                    solid_capstyle="butt")
            for xx in (lo, hi2):
                ax.plot([xx, xx], [BAR_H * 0.66, BAR_H * 0.90], color=INK,
                        lw=1.1, zorder=7)
    # "Latency (ns) - each bar has its own scale" until 2026-09-08.  At
    # FS_D_TICK the sentence is 5.9 in wide against a 4.6 in plot box, so it
    # ran off both ends of the canvas.  PLOT_STYLE.md s2: cut the label, do
    # not shrink it -- the per-bar scale is stated in the caption instead,
    # where it always also was.
    axes[-1].set_xlabel("Latency (ns)")

    def _handle(k):
        # A hatched swatch takes the same dark texture the bar does, and no
        # edge: an edge would draw the hatch's colour around the swatch and
        # give that one entry a border no other entry has.
        fill, hatch = SEG[k][1], SEG[k][2]
        return Patch(facecolor=fill, hatch=hatch, label=SEG[k][0],
                     edgecolor=(HATCH_INK if hatch else "white"),
                     linewidth=(0 if hatch else 1.0))

    handles = [_handle(k) for k in ORDER if k in used and k != "unloaded"]
    if "unloaded" in used:
        handles.insert(0, _handle("unloaded"))
    # THE LEGEND IS ONE ROW, AND THE PACKING IS MEASURED (2026-09-09, author:
    # "图例改成一排").  It wrapped to two rows on Path 2 and Path 4 because the
    # 2026-09-08 walk started at six columns with ONE packing and dropped
    # columns the moment the row overran the canvas.  A second row costs the
    # sheet 0.32 in -- more than a whole bar -- on a canvas whose height is
    # mostly legend already.
    #
    # So the walk now searches the PACKING at one row first, and only falls
    # back to fewer columns when even the tightest packing overruns.  Every
    # width below is measured at FS_D_LEGEND = 20 on the 6.6 in canvas:
    #
    #   pack   handlelen  P2 (6 entries)  P4 (6 entries)
    #   0      1.2 em     8.38 in         8.21 in
    #   1      0.9 em     7.34            7.17
    #   2      0.7 em     6.61            6.44   <- P4 fits
    #   3      0.6 em     6.33            6.16   <- P2 fits
    #
    # Nothing here shrinks type: PLOT_STYLE.md s2 keeps the legend at the
    # sheet's one size, and the two long labels were abbreviated instead (see
    # SEG).  With the full "TOR Queue" / "Home RRQ" the tightest packing is
    # still 7.27 / 7.30 in, so one row at 20 pt is not reachable with them.
    # A bar with more segments (Path 1, Path 3) can still take two rows --
    # they are not paper panels, and the fallback says so on stdout.
    LEG_PACKS = [
        dict(handlelength=1.2, handletextpad=0.40, columnspacing=0.80,
             borderpad=0.30),
        dict(handlelength=0.9, handletextpad=0.30, columnspacing=0.55,
             borderpad=0.25),
        dict(handlelength=0.7, handletextpad=0.22, columnspacing=0.38,
             borderpad=0.20),
        dict(handlelength=0.6, handletextpad=0.18, columnspacing=0.28,
             borderpad=0.16),
    ]
    fig.canvas.draw()

    def _legend(nc, pack):
        # borderaxespad=0 and the anchor carries the gap instead: on the
        # 1.65 in Path 4 canvas the default 0.55 em is 0.15 in, 9 % of the
        # whole figure, spent on white above a legend that is already anchored
        # to the canvas edge.  Legend packing is PLOT_STYLE.md s1b's move 1.
        leg = fig.legend(handles=handles, loc="upper center", ncol=nc,
                         bbox_to_anchor=(0.5, 1.0 - TOP_IN / height),
                         **dict(LEGEND_KW_TIGHT, borderaxespad=0.0, **pack))
        fig.canvas.draw()
        if leg.get_window_extent().width <= fig.get_figwidth() * fig.dpi:
            return leg
        leg.remove()
        return None

    leg = None
    for pack in LEG_PACKS:                      # one row, packing tightening
        leg = _legend(len(handles), pack)
        if leg is not None:
            break
    if leg is None:                             # then, and only then, wrap
        for nc in range(len(handles) - 1, 0, -1):
            leg = _legend(nc, LEG_PACKS[-1])
            if leg is not None:
                break
        print("  legend did NOT fit one row: %d entries wrapped to %d columns"
              % (len(handles), leg._ncols))
    frame_legend_design(leg)

    # The legend's own bottom edge, not its height: loc="upper center" with a
    # figure bbox_to_anchor still applies borderaxespad, which at FS_D_LEGEND
    # is 0.15 in of gap the height alone does not account for.
    fig.subplots_adjust(left=0.155, right=0.845, hspace=0.80,
                        top=(leg.get_window_extent().y0 / fig.dpi - TOP_IN)
                        / height,
                        bottom=0.46 / height)

    fit_bottom_margin(fig, axes[-1])
    fit_left_margin_multi(fig, axes)
    # The total is anchored at 1.008 in AXES fractions with ha="left", so the
    # room it needs on the canvas depends on the axes width it is measured
    # against: with `a` the axes width in figure fractions,
    #     left + 1.008 a + w_frac <= 1 - pad.
    fig.canvas.draw()
    w_frac = max(t.get_window_extent().width for t in totals) / (
        fig.get_figwidth() * fig.dpi)
    left = fig.subplotpars.left
    a = (1.0 - TOTAL_PAD_FRAC - left - w_frac) / 1.008
    if left + a < fig.subplotpars.right:
        fig.subplots_adjust(right=left + a)
    # SECOND PASS: the ticks, the bar thickness and the in-bar values, now
    # that every box is final.
    fig.canvas.draw()
    for ax, total, hi in spans:
        ticks = fit_ticks(ax, total, hi)
        ax.set_xticks(ticks)
        ax.set_xticklabels(["%g" % t for t in ticks])
    # THE BAR TAKES THE PANEL A RULE-LESS SHEET DOES NOT NEED, 2026-09-08.
    # The bar is BAR_H of the y window, so the thickness it PRINTS at is
    # BAR_H / (window) x (panel height), and the window is the only one of the
    # three this sheet may still move: the canvas is frozen (PLOT_STYLE.md
    # s1b) and the panel is what the legend and the x titles leave.  So the
    # window is solved backwards from the thickness a 19 pt digit needs --
    # bar_want_in() -- and clamped to BAR_PANEL_MAX of the panel so the bar
    # never runs into the frame.  MEASURED: the Path 2 bar goes 0.172 ->
    # 0.234 in and the Path 4 bar 0.117 -> 0.174 (its panel is 0.193 in tall,
    # so it hits the clamp and stays under what a digit needs -- see below).
    for ax, has_rule in panels:
        if has_rule:
            continue
        panel_in = ax.get_window_extent().height / fig.dpi
        want = max(bar_want_in(), panel_in * BAR_PANEL_MIN)
        want = min(want, panel_in * BAR_PANEL_MAX)
        rng = BAR_H * panel_in / want
        ax.set_ylim(-rng / 2.0, rng / 2.0)
    fig.canvas.draw()
    dropped = 0
    for ax, cx, ns, ink in values:
        # The bar's printed thickness, and whether the digit's ink fits inside
        # it.  A number that does not fit is NOT written: it is white on a
        # dark segment, so the overhang lands on the white ground and the
        # reader sees a digit with its head and feet cut off.  PLOT_STYLE.md
        # s2's rule for a label that does not fit is to cut the label -- the
        # axis and data/segments_path<N>.csv both still carry the value.
        lo, hi_y = ax.get_ylim()
        panel_in = ax.get_window_extent().height / fig.dpi
        bar_in = BAR_H / (hi_y - lo) * panel_in
        if not value_fits(bar_in):
            dropped += 1
            continue
        probe = ax.text(0.0, 0.0, "%.0f" % ns, fontsize=FS_BAR)
        fig.canvas.draw()
        w_ns = (probe.get_window_extent().width
                / ax.get_window_extent().width) * (ax.get_xlim()[1])
        probe.remove()
        if ns >= w_ns:
            # BASELINE, NOT va="center", SINCE 2026-09-08.  va="center"
            # centres the font's LAYOUT box, which for digits (no descender)
            # sits below the ink, and the -0.06 units that used to correct for
            # it was a constant on a window this pass now changes.  The ink
            # box is measured, so the digit is centred on the bar exactly.
            ink_y = digit_ink_in() / panel_in * (hi_y - lo)
            ax.text(cx, -ink_y / 2.0, "%.0f" % ns, ha="center", va="baseline",
                    fontsize=FS_BAR, color=ink, zorder=5)
    if dropped:
        print("  %d in-bar value(s) not written: the bar is thinner than a "
              "%.0f pt digit" % (dropped, FS_BAR))

    bad = ink_overflow(fig)
    if bad:
        print("  INK OVERFLOW: %s" % bad)
    out = os.path.join(HERE, "queue_bar_path%d.pdf" % path_id)
    fig.savefig(out)
    if out_png:
        fig.savefig(out.replace(".pdf", ".png"), dpi=200)
    plt.close(fig)
    print("wrote %s (%d bars, overflow=%d)"
          % (os.path.relpath(out, os.path.dirname(os.path.dirname(HERE))), len(bars), len(bad)))
    return len(bad)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--path", type=int, choices=[1, 2, 3, 4], default=None)
    a = ap.parse_args()
    bad = 0
    for p in ([a.path] if a.path else [1, 2, 3, 4]):
        bad += draw(p)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
