#!/usr/bin/env python3
"""queue_bar_knees -- the AVERAGE request at several points of one ladder.

Six rows on ONE shared latency axis.  TWO KINDS OF SHEET come out of this one
script, chosen by --data / --stem:

    queue_bar_path{2,4}_threads.pdf   the THREAD ladder at three points --
        the elbow, the bulge and the top -- for `Host R' and `Host NT W'.
        FIGURE OF RECORD since 2026-09-04 (author: "path24 的 breakdown 图不用
        这个，用新画的那些"), panel (e) of the Path 2 and Path 4 floats.  It
        replaced queue_bar_path{2,4}.pdf, which split one rung of the PACED
        ladder and therefore came from a different run than the bw-lat curve
        beside it; this sheet splits the SAME ladder that curve is drawn from.
    queue_bar_path2_knees.pdf         the paced ladder at its knees and
        ceilings.  Asked for 2026-09-03, preview-only.

CANVAS AND FORM, 2026-09-04 (author: "图的大小按照 PLOT_STYLE.md 规定，形式
按照 path1/breakdown/path1_latency_breakdown_p1.png").  6.6 x 3.55 in, the
frozen design canvas, with the breakdown twin's furniture: the legend inside
the box, the design-canvas type block, two-line row labels, one shared x axis.
What that cost and how each number was measured is at the geometry block below.

THE BAR IS THE AVERAGE REQUEST OF THE LOADED TRAFFIC, built from the counter
windows (author's definition, 2026-09-03).  The probe's MEAN -- the y of the
bwlat curve at that load -- is drawn as a black marker on the same row, so
the reader can see where one low-rate sample falls against the average.  The
thin rule above a bar is the probe's sample-level p25-p75.

THE MARKER IS THE MEAN SINCE 2026-09-04 (author: "breakdown 那个线也不要用
p50，用 mean+p25p75").  Bars are means by construction (Little's law), so a
median marker was the one non-mean on the row, and a bar between the probe's
median and its mean read as "longer than the probe".  The frozen CSVs carry
`probe_mean_ns` beside `probe_p50_ns`; a sheet whose rows all carry the mean
draws it and labels the legend "Probe mean", a sheet without it (a stale
freeze) draws the p50 and SAYS SO in the legend -- never silently.  The mean
can sit outside the p25-p75 rule on a right-tailed rung; the rule is drawn as
the absolute span, unchanged.

SINCE 2026-09-03 THE WRITE ROWS ARE THE SAME REQUEST AS THEIR MARKER.  They
used to draw the average NT STORE against a marker that was the probe's
CLFLUSH writeback -- two opcodes on one row.  The pressure is now the probe's
own operation (--pressure-dir wb), so the bar and the marker describe one kind
of request and they agree to about 1 %.

Why one axis here when the figure of record gives every bar its own: that
figure holds a 13 184 ns device bar next to a 379 ns host bar.  These five
are all host TSC / uncore-clock frames on one socket and the question is how
much the wait grows from knee to ceiling -- a question about LENGTH.

Segments: Core, IRQ, one TOR segment (Svc and Queue merged, 2026-09-03
evening -- it is the TOR residency), and on the read rows the RPQ drawn INSIDE
the TOR segment (a read's TOR entry lives until the data returns).
On a cross-socket row the home CHA's own window is drawn inside the TOR too,
and WHICH ONE depends on the kernel: a read reaches the far home on the RRQ,
a streaming store on the WBQ.  Since 2026-09-06 the extractors agree on that
(extract_queue_bar_threads.py, NESTED_HOME); before it the threads sheets took
the RRQ for both, so the Path 4 write rows drew the read-side window.

THE WRITE ROWS HAVE NO WPQ SEGMENT ANY MORE, and that is a measurement.  They
used to draw the iMC write-pending queue AFTER the TOR and add it, on the
event-11 reading that a write's TOR entry ends at the WPQ-accept ack.  Under
the same-op load that overshoots the probe's own p50 by 58 %, while Core + IRQ
+ TOR closes on it to within 1 %.  So CLFLUSH + MFENCE retires at the point of
coherence and the WPQ's 60 ns drains after the probe has stopped timing; the
number is in the row's note, not in the bar.  The `wpq` colour key is kept in
SEG so the superseded CSVs still render.

Colors and the in-bar/rule/row-label conventions come from plot_queue_bar.py.
A row with no bar is a rung where the needed counter groups were not run; the
reason is in `data/segments_path2_knees.csv` (`note`).

Usage:
    python3 doc/writing/plots/path1/queue_bar/extract_queue_bar_knees.py
    python3 doc/writing/plots/path1/queue_bar/plot_queue_bar_knees.py
"""
from __future__ import annotations

import csv
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.lines import Line2D                                # noqa: E402
from matplotlib.patches import Patch                               # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from paperstyle import (apply_paper_rc, frame_axes_design,               # noqa: E402
                        frame_legend_design, ink_overflow, LEGEND_KW,
                        INK, RESIDUAL, FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_LEGEND,
                        FS_D_INPLOT, FS_D_ANNOT)
from plot_queue_bar import SEG as SEG_REC, ORDER as ORDER_REC, \
    nice_ticks, digit_ink_in, bar_want_in, value_fits, \
    BAR_EDGE_IN                                                    # noqa: E402

DATA = os.path.join(HERE, "data")
# The default is the 2026-09-03 knees variant this script was written for.
# --data / --stem point it at another segments CSV of the same schema; the
# thread-ladder breakdown (extract_queue_bar_threads.py) uses that.
STEM = "queue_bar_path2_knees"
DATA_CSV = "segments_path2_knees.csv"

SEG = {
    "core": SEG_REC["core"],
    "irq":  SEG_REC["irq"],
    "tor":  ("TOR", SEG_REC["tor_svc"][1], None, "white"),
    # THE INK COMES FROM SEG_REC TOO SINCE 2026-09-10.  It was the literal
    # "white" while `rpq` was a dark blue; the fill is a light teal now, and a
    # white value on it would read at 3.08:1.
    "rpq":  ("RPQ", SEG_REC["rpq"][1], None, SEG_REC["rpq"][3]),
    # CYAN, NOT #8e2649.  That was this key's colour until 2026-09-04 and it is
    # `home_rrq`'s -- which no sheet had ever drawn beside it, because no sheet
    # drew `wpq` at all (no segments CSV used the key).  The chain variant's
    # Path 4 sheet draws both, so the legend had two entries with one swatch.
    # Chosen by scripts/validate_palette.js over an OKLCH sweep, not by eye:
    # worst CVD dE 12.5 against every other hue this sheet draws, worst normal
    # dE 17.4, chroma 0.13 (the first pick, #48b7bd, sat exactly on the 0.10
    # chroma floor and the validator called it gray).  log.md lists what else
    # the sweep returned and why the green-teal candidates were dropped.
    "wpq":  ("WPQ", "#09b7dc", None, INK),
    # The home CHA's own window on a cross-socket row.  Nested, because the
    # requester is still holding its TOR entry while the home works -- the
    # home's window is INSIDE the requester's, not after it.
    "home_rrq": ("Home RRQ", SEG_REC["home_rrq"][1], None, "white"),
    "home_wbq": ("Home WBQ", SEG_REC["home_wbq"][1], None, "white"),
    # ── the CHAIN variant's two extra keys (ds 2026-09-04) ──────────────
    # `mesh` is EVERY segment of the chain that is not the core, the ingress
    # or the TOR, summed: the six mesh pairs, the M2M's ingress and write
    # tracker, and on the far arm the whole cross-socket leg.  Each of them
    # is 0.4 to 6.6 ns against an axis that runs to 948, so drawn apart they
    # are sub-pixel slivers costing six legend entries to say they are
    # small.  The hatch is what says "several things summed" -- the same
    # idiom SEG_REC uses for `other` and `inside_dev`, and it borrows that
    # entry's registered hue rather than picking an eleventh colour.
    # extract_queue_bar_chain.py lists the components per row.
    # NEUTRAL PLUS TEXTURE, which is a decision and not a leftover.  The first
    # render used SEG_REC["other"]'s #4a3aa7 and the validator put it 4.8 dE
    # from `rpq` #1a5fa8 under deuteranopia -- below even the 6-8 floor band,
    # and a hatch does not buy back a gap that size.  The sweep then found no
    # pair of new hues that cleared both the fixed set AND each other outside
    # the green family, where a bright green-teal would have sat next to
    # `irq`.  So this slot takes the treatment a categorical palette reserves
    # for a composite: a neutral with a texture, which competes for no hue and
    # is exempt from the separation check.  (BOTH NUMBERS ABOVE ARE HISTORY
    # SINCE 2026-09-10: `rpq` is no longer #1a5fa8, and the teal it moved to
    # is the very hue this sweep could not afford -- it could not, because it
    # needed TWO free hues at once and `rpq` needed one.  The decision does
    # not change: a neutral with a texture is still the right reading for
    # nine queues summed.)  It is also the right reading -- the
    # block is nine tiny segments summed, not one queue -- and it is never more
    # than about 1 % of a bar, so it carries no number.  The hue budget goes to
    # `wpq`, which does.
    "mesh": ("Interconnect", SEG_REC["unloaded"][1], "//", INK),
    # THE HOLE.  Red is reserved for residuals (PLOT_STYLE.md Part B) and
    # this is the residual: probe p50 minus everything the counters could
    # account for.  Drawing it as a segment rather than as the space between
    # a short bar and the probe tick is the whole change of shape in this
    # variant -- the reader gets a length and a number instead of a gap.
    "gap": ("Unknown", RESIDUAL, None, "white"),
    # THE `_threads` SHEETS' HOLE (author, 2026-09-04: "把 core 拿掉，然后把 bar
    # 到 mean 的那部分补成 unknown").  Same meaning as `gap` -- the part of
    # the probe's mean that no counted queue covers -- same reserved red,
    # same word in the legend.  A separate key only because `gap` is what
    # selects the chain LAYOUT (chain_rows below), and the six-row thread
    # sheets keep their own.
    "unknown": ("Unknown", RESIDUAL, None, "white"),
}
ORDER = ["core", "mesh", "irq", "tor", "rpq", "home_rrq", "home_wbq", "wpq",
         "gap", "unknown"]
# NO "(in TOR)" / "(after TOR)" ON ANY SHEET (author, 2026-09-06: "不用 (in
# TOR)").  It used to be the full name on the threads and knees sheets and a
# SEG_SHORT override on the chain sheets, which needed the width; now the
# short name is the only name, so the two kinds of sheet cannot drift apart.
# The nesting is already drawn -- a nested segment is a SHORTER bar inside the
# enclosing one -- and caption.md says so in words.
LEGEND_CHAIN_NCOL = 3
PROBE_LABEL = {"probe_mean_ns": "Probe mean", "probe_p50_ns": "Probe p50"}


def tick_key(bars):
    """Which probe statistic this sheet's rows carry: the mean when every row
    has it (2026-09-04+ freezes), else the p50 -- and the legend says which."""
    have = [bool(rec["meta"].get("probe_mean_ns")) for _, rec in bars]
    if all(have):
        return "probe_mean_ns"
    if any(have):
        raise SystemExit("some rows carry probe_mean_ns and some do not -- "
                         "re-run the extractor")
    return "probe_p50_ns"
MISSING_NOTE = "no counter bar: only the TOR-occupancy group was run at this rung"

# ── the canvas: THE FROZEN DESIGN CANVAS, 6.6 x 3.55 in ──────────────────────
# 2026-09-04 (author: "图的大小按照 PLOT_STYLE.md 规定，形式按照
# path1/breakdown/path1_latency_breakdown_p1.png").  This sheet used to derive
# its own height from the row count and came out 5.07 in, which PLOT_STYLE.md
# s1b tolerates only for the STACKED multi-panel queue-bar sheets; a single
# panel of six bars is the same shape as the breakdown twin, so it takes the
# same canvas.  Everything else here follows from that one decision.
#
# THE ROW PITCH IS DERIVED, NOT CHOSEN -- the same rule the breakdown pair
# uses.  With the height fixed, the pitch is whatever the bar count leaves;
# draw() measures it and asserts it against this table, so a margin edit that
# quietly re-thicknessed the bars is caught instead of shipped.
FIG_W = FIG_W_DESIGN
PLOT_H = FIG_H_PAIR
# measured 2026-09-04; the knees and threads sheets have 6.  The chain
# variant's Path 2 has SEVEN -- the P2 NT write has a fourth loaded rung, the
# plateau at N = 8 -- so the same 3.55 in leaves a smaller pitch.  MEASURED
# from a rendered sheet, not derived: 6/7 of 0.373 is 0.320 and the sheet came
# back 0.296, because GROUP_GAP is a fixed 0.30 ROWS and a seventh row makes
# it a smaller share of the height.
# KEYED ON (bars, legend entries), and the second half is not decoration.
# The legend sits INSIDE the box and draw() grows the y-limit until it clears
# the top row's ink, so a taller legend spreads the SAME box height over more
# y-units and every bar gets thinner.  The chain variant draws two segments
# the other sheets do not -- `mesh` and `gap` -- so its Path 4 sheet has six
# bars like the knees sheet and a different pitch (0.313 against 0.373).  One
# number per bar count would have made this assert unsatisfiable.
# The chain variant's two entries are with the SHORT legend labels: five
# columns fit in two rows, so its Path 4 sheet lands back on the twin's
# 0.373 pitch and its seven-row Path 2 sheet on 0.322.
# RE-KEYED 2026-09-04 when the probe tick left the thread and chain sheets:
# every one of them lost its "Probe mean" legend entry, so (6,5)->(6,4),
# (6,10)->(6,9) and (7,8)->(7,7).  The measured pitches came back UNCHANGED at
# six rows -- one legend row still fits four to nine entries in three or five
# columns -- and the seven-row chain sheet moved 0.322 -> 0.324.  The old keys
# stay listed: the knees sheet still draws its tick and lands on (6,5).
# RE-MEASURED 2026-09-06, when TS_LEGEND went 12.0 -> 16.0.  A legend that
# sits INSIDE the box trades directly against bar thickness, so a taller
# legend is a thinner bar, and 16 pt entries are taller than 12 pt ones:
#   threads / knees  0.373 -> 0.351 at the same three columns.  FIVE columns
#                    would put four or five entries in ONE row and give 0.391
#                    -- thicker bars than the breakdown twin -- but the P4
#                    threads sheet has SIX entries since the `home_wbq` fix in
#                    extract_queue_bar_threads.py, and five of them in a row
#                    overflowed the canvas by 9 px.  It would then be the only
#                    sheet on two legend rows, so the two paths' panel (e)
#                    would print at two different bar thicknesses.  Three
#                    columns everywhere, one pitch.
#   chain            nine or ten entries: five columns of 16 pt labels
#                    overflowed the P4 sheet by 101 px, so LEGEND_CHAIN_NCOL
#                    went 5 -> 3 and the pitch pays for the extra legend rows:
#                    0.373 -> 0.310 (P4, six bars) and 0.324 -> 0.269 (P2,
#                    seven bars).  Both are preview-only sheets.
# (6, 6) is new: the P4 threads sheet's sixth entry, `Home WBQ`.
# RE-MEASURED 2026-09-08, when the legend went 16.0 -> FS_D_LEGEND = 20.0 and
# the row label went to one line at FS_D_TICK.  The legend sits inside the box,
# so a taller legend is a thinner bar and nothing else changed:
#   threads          0.351 -> 0.322, still three columns inside the box
#   knees            0.351 -> 0.270, two columns (three no longer fit its box)
#   chain, six rows  0.310 -> 0.268;  chain, seven rows  0.269 -> 0.233, both
#                    with the legend moved ABOVE the frame
# RE-MEASURED 2026-09-08 (second round, the in-bar digit repair): the knees
# sheet's legend went 2 columns x 3 rows -> 3 x 2 on the tighter packing the
# legend search now falls back to, and a legend row inside the box is bar
# thickness, so (6, 5) 0.270 -> 0.333.  No other key moved: the threads and
# chain sheets' legend shapes are unchanged.
# RE-MEASURED 2026-09-09, when the two THREADS sheets' legend moved to the
# lower right (LEGEND_BOTTOM).  Their y window is no longer grown to clear an
# in-box legend at the top, so it is the one the rows themselves ask for --
# 6.50 rows against 8.98 -- and the whole 2.89 in box is spread over it:
#   threads  0.322 -> 0.445 in, both paths, and the bar with it (BAR_ROW_MIN).
# Nothing else moved: the knees sheet and the two chain sheets keep the legend
# where it was, so they keep their pitch.  The two keys are no longer the
# breakdown twin's 0.322 and are not meant to be -- these two sheets print
# SIX bars where the twin prints seven or more, and what they now match is
# their own row count.
ROW_PITCH_IN = {(6, 4): 0.445, (6, 5): 0.333, (6, 6): 0.445,
                (6, 9): 0.268,
                (7, 7): 0.233}
ROW_TOL_IN = 0.012
BAR_H = 0.62            # rows; the FLOOR, and what the y-window solve reserves
NESTED_F = 0.78         # a nested segment is shorter, so it reads as "inside"
GROUP_GAP = 0.30        # extra space between the read group and the write group

# ── THE ROW BUDGET, 2026-09-08: one row holds the bar, its whisker and the
#    daylight between them, and the bar takes whatever the other two leave ───
# A value written inside a bar is legible only while the bar is thicker than
# the digit's ink -- 0.1972 in for Inter at FS_D_INPLOT = 19, measured off the
# font by plot_queue_bar.digit_ink_in().  At BAR_H = 0.62 rows the bars of
# THIS family printed 0.187 in of fill (0.62 x 0.322 in of pitch, less the
# 0.9 pt white edge the patch strokes over its own fill), so every white digit
# on them lost its head and its feet to the white ground.  Growing the bar
# inside the FROZEN canvas is the legal fix (PLOT_STYLE.md s1b: the canvas is
# not a layout tool, the row's own budget is), and what it is grown against is
# measured here rather than declared:
#
#     bar  <=  pitch - 2 x BAR_GAP_IN - (the furniture above the bar)
#
# The furniture is the p25-p75 rule where the sheet draws one (its own 3.0 pt
# thickness plus WHISK_OUT_IN of cap at each end) and the probe tick where it
# does not (TICK_OUT_IN past the bar at each end).  Both used to be written as
# multiples of BAR_H -- BAR_H*0.78, BAR_H*0.90, BAR_H*0.62 -- which made them
# grow WITH the bar and cancel the growth; they are absolute inches now, so
# the whisker keeps the height it prints today (0.070 in over the rule's
# 0.042) whatever the bar does.
#
# The bar never shrinks below BAR_H: on the two chain sheets the budget is
# already spent (0.233 / 0.268 in of pitch against a 0.197 in digit), and
# there the numbers go instead -- see the value pass in draw().
BAR_GAP_IN = 0.010      # daylight, bar <-> whisker and whisker <-> next bar
WHISK_OUT_IN = 0.014    # the p25/p75 cap, past the rule, each end
TICK_OUT_IN = 0.014     # the probe tick, past the bar, each end
BAR_CEIL = 0.82         # rows; bars in adjacent rows must still read apart
# THE BAR TAKES THE ROW, 2026-09-09 (author: "调整 bar 消除上面的空白").  Moving
# the threads sheets' legend out of the headroom gave those sheets 2.5 rows of
# y window back, so the pitch went 0.322 -> 0.445 in.  bar_want_in() is what a
# 19 pt DIGIT needs (0.234 in) and it is a floor, not a target: at the new
# pitch it left 0.21 in of white above and below every bar, i.e. the void
# moved from the top of the box into the rows.  So the bar takes this share of
# its own row as well, the same lever plot_queue_bar.py's BAR_PANEL_MIN pulls
# on the paced sheets (same day, same words from the author), and BAR_CEIL
# still keeps adjacent rows apart.
BAR_ROW_MIN = 0.72      # rows; the least of its row a bar takes

# ── THE PAIR FIGURE'S TWO OVERRIDES, 2026-09-10 (author, on
#    `_all_figs/selfload_pair_path{2,4}.pdf`: "bar 都粗一点，Home RRQ Home WBQ
#    不变，这样能体现出后面几个 queue 的时间在 tor 时间之内") ────────────────
# The complaint is about the NESTING, not about bar thickness for its own
# sake.  A nested block is drawn shorter than the segment it sits in, and that
# shortness is the only thing that says "inside": `home_rrq` / `home_wbq` were
# NESTED_F = 0.78 of the bar, which is 22 % -- little enough that the home
# window read as a segment AFTER the TOR window rather than one inside it.
# (`rpq` never had that problem: it is a rank-1 nest at 0.78 x 0.72 = 0.56.)
#
# Two module globals, both no-ops unless a caller sets them, so ONLY the pair
# figure moves and the five standalone sheets render byte-identical:
#
#   BAR_ROW_MIN        raised to BAR_CEIL by the pair, which makes row_budget
#                      hand the bar the whole row budget instead of this
#                      floor.  It is a floor into a min(), so the physical
#                      budget still caps it: MEASURED 0.720 -> 0.795 rows on
#                      the Path 2 panel (bar 0.316 -> 0.349 in) and 0.720 ->
#                      0.784 on Path 4 (0.299 -> 0.326 in).
#   NESTED_HOLD_ROWS   the bar share the held blocks keep being sized against.
#                      The pair passes 0.72 -- what the bar took before -- so
#                      `home_rrq` and `home_wbq` print at exactly the height
#                      they print today while the bar around them grows.  The
#                      two effects compound: the home block goes from 78 % of
#                      the bar to 71 % (Path 2 panel) / 72 % (Path 4).
NESTED_HOLD_ROWS = None     # rows; None = every block scales with the bar
NESTED_HOLD_KEYS = ()       # which segment keys that hold applies to


def row_budget(pitch, has_whisk, has_tick):
    """The bar's thickness in rows, and how far the row's ink reaches above
    its centre, for a sheet printing at `pitch` inches per row.

    Called twice per sheet -- once by the y-window solve, which needs to know
    where the ink is before it can place the window, and once by the pass that
    actually re-sizes the artists.  One function so the two cannot drift.
    """
    whisk_in = LW_RULE / 72.0 + 2.0 * WHISK_OUT_IN
    if has_whisk:
        # rule + caps sit ABOVE the bar; the daylight is paid twice, once
        # under the whisker and once between it and the next row's bar.
        top_in = BAR_GAP_IN + whisk_in
        budget_in = pitch - 2.0 * BAR_GAP_IN - whisk_in
    elif has_tick:
        # the probe tick is centred ON the bar and overhangs both ends.
        top_in = TICK_OUT_IN
        budget_in = pitch - BAR_GAP_IN - 2.0 * TICK_OUT_IN
    else:
        top_in = 0.0
        budget_in = pitch - BAR_GAP_IN
    bar_rows = min(max(bar_want_in(TS_SEG) / pitch, BAR_ROW_MIN),
                   budget_in / pitch, BAR_CEIL)
    bar_rows = max(bar_rows, BAR_H)
    return bar_rows, top_in

# ── type sizes, the DESIGN-canvas block (PLOT_STYLE.md s2 / s2b) ────────────
# ONE SIZE CARRIES THE SHEET SINCE 2026-09-08 (author: "x y and legend should
# share the same font size and font style ... this font size should apply to
# EVERY plot in default").  The x ticks, the y tick row labels, the x axis
# title and the legend are all FS_D_TICK; nothing here picks its own number.
# What that replaced: TS_ROW 14.0, TS_ROW_CHAIN 13.0 and TS_LEGEND 16.0, i.e.
# three sizes sitting next to 20.0 x ticks on one canvas.  What it cost is
# measured below -- ROW_LABEL_ONE_LINE (two lines of 20 pt do not fit a
# 0.35 in pitch), LEFT_* (a one-line label is wider), LEGEND_NCOL (20 pt
# entries need more columns' worth of width than 16 pt ones) and ROW_PITCH_IN
# (a taller legend thins the bars).
TS_X_TICK = FS_D_TICK        # 20.0 -> 10.1 pt printed
TS_AXIS = FS_D_X_AXIS        # = FS_D_TICK since 2026-09-08
TS_ROW = FS_D_TICK           # the y tick row labels, every sheet
# The in-plot LABEL size (PLOT_STYLE.md s2): a value read off the axis inside
# a bar segment, and the total written beside the bar.  19.0 -> 9.6 pt printed.
# It was 16.0 (12.0 before 2026-09-06).  Wider digits drop more numbers, which
# is what the measured `label_min` in draw() re-derives.
# STILL 19 HERE, AND IT IS THE ROW THAT SAYS SO (2026-09-09).  The paced sheet
# took its in-bar value up to the sheet's shared 20 that day
# (plot_queue_bar.py, author: "bar 里的字字号也是 20").  This family cannot
# follow: its rows carry a p25-p75 whisker above every bar, which costs
# 0.090 in of each row, and on the PAIR figure -- the panel the paper prints,
# where this draw() is composed into a 2.85 in box shared with the bw-lat
# curve -- that leaves the bar 0.226 in of fill against the 0.229 a 20 pt
# digit needs.  MEASURED: at 20 all eleven of that panel's numbers are
# dropped, at 19 all eleven are written.  A number that is drawn beats a
# number that matches the ticks, so this size stays where the row can hold it.
TS_SEG = FS_D_INPLOT         # value inside a segment -> 9.6 pt
TS_END = TS_SEG              # the total beside the bar
TS_LEGEND = FS_D_LEGEND      # legend entries -> 10.1 pt
# The "no counter bar at this rung" note is a footnote-weight caveat written
# on the canvas, so it takes the in-plot ANNOTATION size, not the label one.
FS_NOTE = FS_D_ANNOT

# THE RULES AND TICKS GET THE DESIGN CANVAS'S WEIGHT, 2026-09-06 (author: "线加
# 粗").  1.1 and 1.6 were print-size numbers left on a design canvas: they print
# at 0.56 and 0.81 pt, under and barely over the frame's own 0.91 (D_SPINE_LW
# 1.8).  A p25-p75 rule that prints lighter than the box it sits in reads as a
# hairline artefact; these put it a shade ABOVE the frame.
# RAISED AGAIN 2026-09-06 (author: "线加粗一些"), and the earlier arithmetic
# on this line was wrong: 2.2 does NOT print at 1.11 pt.  That is the 0.505
# scale of a full-column figure; this sheet goes into a path float at 0.2527
# (measured, log.md s17.5), so 2.2 printed at 0.56 pt and 1.8 -- the frame's
# own weight -- at 0.45.  The values below print at 0.76 and 0.91 pt.
LW_RULE = 3.0                # the p25-p75 rule and its two end caps
LW_TICK = 3.6                # the probe tick (knees sheet only)

# In-bar numbers only where the segment is at least as wide as the number.
# THIS IS MEASURED PER SHEET SINCE 2026-09-08, not a hand-tuned constant.  It
# was one number for the whole family (0.069 at TS_SEG 16, 0.052 at 12, 0.032
# at 9), derived from one sheet's box and copied to the rest.  Two things move
# it at once now: TS_SEG went to FS_D_INPLOT = 19, so three digits are 0.436 in
# instead of 0.367; and the one-line row label widened the LABELLED sheets'
# left margin, so their box fell from 5.35 in to 4.15 while the two threads
# sheets kept 6.22.  One constant covering both is wrong in one direction or
# the other -- at 0.105 (the narrow box's own value) the P4 threads sheet lost
# the `free` test on its two short rows and printed `238` on top of `139`.
# draw() measures the digits against the box it actually has instead.
LABEL_PAD = 1.0         # the number must clear the segment by this factor
FREE_MIN = 1.0          # ... and the free part of an enclosing segment, exactly
TOTAL_PAD = 0.012       # bar end -> total label, as a share of the axis span

# ── margins, measured on the 6.6 x 3.55 in canvas ───────────────────────────
# left: "Host NT W" at TS_ROW is 1.02 in wide with the 6 pt tick pad --
#       MEASURED by ink_overflow(), which reported 0.099 in of spill at
#       0.152 and none at 0.170.
# bottom: a TS_X_TICK tick row (0.28 in) over a TS_AXIS title (0.29 in).
# top: PLOT_STYLE.md s1's 0.04 in.
# SHEETS THAT DRAW NO ROW LABEL AT ALL (author, 2026-09-06: "去掉 queue split
# 的 y 轴的坐标。比如去掉 host R 什么的").  Keyed by STEM so the render command
# alone reproduces the sheet -- there is no flag to remember and no default to
# get wrong.  What identified a row moves to the pair figure's leader lines
# (plot_selfload_pair.py), which run from the circled point on the bw-lat panel
# to that row's spine; a sheet rendered on its own therefore has SIX unnamed
# bars and is only readable beside its twin, which is why the preview-only
# knees and chain sheets are NOT in this set.
NO_ROW_LABELS = {"queue_bar_path2_threads", "queue_bar_path4_threads"}
# SHEETS WHOSE LEGEND SITS AT THE BOTTOM RIGHT, 2026-09-09 (author: "把 legend
# 放到右下角，然后调整 bar 消除上面的空白，然后不遮 bar").  An in-box legend is
# paid for in blank rows -- the solve under the legend block grows the y window
# until the block clears the bars -- and at the TOP those rows are the void
# over the sheet's cheapest rung, which is what the author is pointing at.  At
# the BOTTOM they cost nothing on these two sheets: the last two rows are the
# read ladder's elbow and its bottom rung, 256 and 161 ns on Path 2 and 250 and
# 212 on Path 4, against a 1168 / 1100 ns axis, so the block sits BESIDE them
# in space no bar reaches.  The solve is still run -- it just finds nothing to
# fix -- and if a future freeze lengthens those rows it buys blank rows BELOW
# the last bar instead of above the first.
#
# Only these four.  The knees sheet writes a total label at the end of every
# row, which reaches furthest on exactly the low rows the block would cover;
# the two chain sheets do not fit an in-box legend at all and put it above the
# frame.  Both are preview-only, so they keep the placement they were measured
# at.
LEGEND_BOTTOM = {"queue_bar_path2_threads", "queue_bar_path4_threads",
                 "selfload_pair_path2", "selfload_pair_path4"}
# RE-MEASURED 2026-09-08, when the row label went to one line at FS_D_TICK.
# "Host R  135 GB/s" at 20 pt spilled 1.164 in past the old 0.170 margin
# (ink_overflow, 100 dpi), which is 0.176 of the canvas; 0.352 leaves the
# 0.015 in pad and reports no spill.
LEFT = 0.352
# With no row label the left margin only has to hold the "0" tick, which is
# TS_X_TICK and did not change.  MEASURED 2026-09-06 by ink_overflow():
# 0.030 spilled 0.006 in, 0.038 spilled none.
LEFT_NO_LABELS = 0.038
# The chain variant's row name is longer -- "Host NT W  118 GB/s" against the
# knees sheet's "Host R  135 GB/s" -- so it needs its own margin.  At 20 pt it
# spilled 0.885 in past the old 0.300 (P2, seven rows; P4 spilled 0.761), i.e.
# 0.134 of the canvas, so 0.438 for both sheets.  These two are preview-only,
# which is why the box may be this narrow: the paper's sheets draw no row
# label at all and keep the whole width.
LEFT_CHAIN = 0.438
RIGHT = 0.980
# The chain variant's top row ends at 948 ns, so its total label is anchored
# further right than any other sheet's and overflowed by 0.9 px at 0.980.
# Measured, one render.
RIGHT_CHAIN = 0.975
TOP_IN = 0.04
BOTTOM_IN = 0.62
# NOT ONE ROW, AND THAT IS MEASURED (2026-09-09).  The paced-ladder sheet's
# legend went to one row that day (plot_queue_bar.py) and this one cannot
# follow, because the two sheets do not carry the same entries.  The P2 threads
# sheet has four (IRQ / TOR / RPQ / Unknown) and would fit -- its pitch goes
# 0.322 -> 0.373 in, i.e. thicker bars.  The P4 threads sheet has SIX, and its
# two extra ones are the longest labels in the family: one row of them is
# 8.24 in at 20 pt against a 6.22 in box, and the only way in is to shorten
# `Home RRQ` / `Home WBQ`, which understanding/writing.tex names in prose
# ("The read rows label this interval \texttt{Home RRQ}").  A one-row P2 panel
# beside a two-row P4 panel is worse than two matching two-row panels, so both
# stay as they are until that sentence is revisited.
LEGEND_NCOL = 3
# The widest legend block draw() will try, and the two limits that reject one:
# it has to fit inside the plot box and it may not take more than this share
# of the box's height (PLOT_STYLE.md s5's quarter-of-the-plot rule, relaxed to
# 0.40 because these sheets' top row is always the ladder's cheapest rung and
# leaves the upper strip empty).  A sheet where no block passes puts the
# legend above the frame instead.
LEGEND_MAX_H = 0.40
LEGEND_ABOVE_PAD_IN = 0.03
# DAYLIGHT BETWEEN A ROW'S INK AND THE LEGEND'S FRAME, 2026-09-09, on the
# design canvas.  "不遮 bar" is not "overlaps by zero": a whisker cap that
# stops on the legend's rule reads as one mark, and this figure is included at
# 0.2527, so 0.09 in of the 6.6 in canvas is 0.023 in on the page -- about the
# width of the frame rule it has to stay off.
#
# IT DECIDES A REAL CHOICE, so it is written down rather than left implicit.
# On the Path 4 threads sheet the ink below the block stops at 262.5 ns of a
# 1100 ns axis and the third packing's block starts at 276.8 -- 14.3 ns, which
# is 0.081 in of canvas and 0.021 in on the page.  That is under this bar, so
# the search takes the fourth packing instead (starts at 308.7, i.e. 46 ns)
# and the sheet keeps the whole box: pitch 0.445 in against the 0.397 the
# third packing would have priced at.
LEGEND_CLEAR_IN = 0.09
# Daylight between the topmost ink and the frame's top rule, in rows.  With
# the legend above the box there is no legend height to supply it, so the
# headroom solve would otherwise put the top row's label exactly on the rule.
TOP_PAD_ROWS = 0.06


# WHICH GROUP OF BARS COMES FIRST (author, 2026-09-06: "breakdown 那里把 ntw 和
# w 换一下位置 这样线就不会太缠绕").  The frozen CSV keeps the run's own order,
# `Host R` then `Host NT W`; this is a DRAWING decision and it lives here, not
# in the freeze.
#
# It exists for the pair figure's leaders.  Latency climbs the bw-lat panel,
# so the NT store's three rungs are the HIGH points and the read's are the low
# ones; with the read group on top, every NT leader had to dive past every read
# leader.  Putting the NT store on top pulls the two bundles apart -- counted
# on the Path 2 sheet, the leaders cross 9 times instead of 12.
#
# THE RUNGS INSIDE A GROUP ARE REVERSED FOR THE SAME REASON, and the group swap
# does not work without it.  MEASURED on the Path 2 sheet, counting how many
# leader pairs cross:
#
#     read group on top, rungs elbow -> top      12   (before)
#     NT group on top,   rungs elbow -> top       9   (the swap alone --
#                                                     the two bundles now cross
#                                                     each other in one X)
#     NT group on top,   rungs top -> elbow       3   (drawn)
#
# The rule that gives 3 is one sentence: put the rows in the order their points
# appear DOWN the bw-lat panel, keeping a group together.  Latency climbs that
# panel, so that is descending probe mean, groups first.
#
# Reversing the rungs used to cost the reading order every caption in this
# family states ("the elbow, the bandwidth peak and the top").  It costs
# nothing now: since 2026-09-06 the rows carry no label, so their order is not
# a statement the reader can misread -- the leader is what says which rung a
# bar is.  The captions say "the three ringed rungs" instead of listing them in
# sheet order.
BAR_GROUP_ORDER = ["Host NT W", "Host R"]


def load():
    f = os.path.join(DATA, DATA_CSV)
    bars, order = {}, []
    for r in csv.DictReader(open(f, newline="")):
        k = (r["bar"], r["load_gb_s"])
        if k not in bars:
            bars[k] = {"segs": [], "meta": r}
            order.append(k)
        bars[k]["segs"].append((r["segment"], float(r["ns"]), r["kind"]))
    # Untouched unless EVERY label is one this table names, so the knees and
    # chain sheets (whose labels differ, or whose rung set does) keep the CSV's
    # own order.
    rank = {lab: i for i, lab in enumerate(BAR_GROUP_ORDER)}
    if all(k[0] in rank for k in order):
        tk = tick_key([(k[0], bars[k]) for k in order])
        order.sort(key=lambda k: (rank[k[0]], -float(bars[k]["meta"][tk])))
    return [(k[0], bars[k]) for k in order]


def draw(out_png=True, ax=None, no_labels=None):
    """Render one sheet.

    @ax        draw into this Axes instead of owning a Figure.  The caller then
               owns the canvas, the margins and the file, so this function
               skips its own subplots_adjust, the pitch assert and savefig --
               all three are statements about a canvas it no longer owns.
               plot_selfload_pair.py is the caller.
    @no_labels override the NO_ROW_LABELS lookup (the pair figure always wants
               the labels off, whatever STEM says).
    """
    if ax is None:
        # The rc must be set BEFORE the Figure exists, so a composing caller
        # has already done it -- calling it again here would reset the block
        # under the caller's own axes.
        apply_paper_rc()
    bars = load()
    # The chain variant is the sheet that draws a `gap` segment; nothing else
    # does.  Decided before the row loop because the row LABEL shape depends
    # on it (see below), not only the legend.
    chain_rows = any(seg == "gap"
                     for _, b in bars for seg, _, _ in b["segs"])
    # THE PROBE TICK AND THE END TOTAL ARE DRAWN ONLY WHERE THEY SAY SOMETHING
    # THE BAR DOES NOT (author, 2026-09-04: "queue breakdown 去掉 bar 顶数字和
    # probe mean 那个竖线").
    #
    # A sheet that draws a residual segment -- `unknown` on the thread sheets,
    # `gap` on the chain sheets -- closes its stack ON the probe's own mean by
    # construction.  There the tick lands exactly on the end of the bar and the
    # total repeats the axis: two marks and a number for one quantity the
    # reader can already read off the frame.  Dropping them also gives the
    # bars the whole box, because the axis no longer has to be widened to fit
    # a right-anchored label (the solve under `ax.set_xlim` below).  MEASURED
    # on all four sheets: both Path 2 sheets came in 17 % (threads 1417.7 ->
    # 1167.1 ns, chain 1402.3 -> 1168.1), so the longest bar went from 75 % of
    # the axis to 91 %.  Neither Path 4 sheet moved -- its axis is set by a
    # p75 whisker that already reaches past every bar.
    #
    # THE KNEES SHEET KEEPS BOTH, and that is the same rule, not an exception:
    # its bar is the counters' sum and does NOT reach the probe, so the gap
    # between the bar end and the tick is the whole point of that variant.
    #
    # What the end label used to carry besides the total was the stall share,
    # `(63 %)`.  It is not lost: every row's `stall_frac` is in the frozen CSV
    # and the twelve values are tabulated in log.md §15.
    closes_on_probe = any(seg in ("unknown", "gap")
                          for _, b in bars for seg, _, _ in b["segs"])
    show_probe = not closes_on_probe
    # (text artist, its data-x anchor before the pad) for the total labels, so
    # the axis can be widened to FIT them instead of clipping them.  See the
    # solve below `ax.set_xlim`.  Empty when show_probe is off.
    ys, y, prev = [], 0.0, None
    for label, _ in bars:
        d = label.split()[1]
        if prev is not None and d != prev:
            y -= GROUP_GAP
        ys.append(y)
        y -= 1.0
        prev = d
    y_lo, y_hi = min(ys) - 0.60, max(ys) + 0.60
    own_fig = ax is None
    if own_fig:
        fig, ax = plt.subplots(figsize=(FIG_W, PLOT_H))
    else:
        fig = ax.get_figure()
    if no_labels is None:
        no_labels = STEM in NO_ROW_LABELS
    # THE MARGINS ARE SET BEFORE ANYTHING IS MEASURED, moved here 2026-09-08.
    # They used to be applied at the end, after the total-label solve below and
    # after the legend-headroom solve -- so both of those measured the DEFAULT
    # box and not the one the sheet prints on.  It did not show while the row
    # label was narrow; with the label at FS_D_TICK the left margin nearly
    # doubles, and the knees sheet's "362 ns" total then ran 3.4 px off the
    # right edge because the widening solve had been given a box 1.2 in too
    # wide.  Setting the geometry first makes every later measurement the real
    # one.
    if own_fig:
        fig.subplots_adjust(left=(LEFT_CHAIN if chain_rows else
                                  (LEFT_NO_LABELS if no_labels else LEFT)),
                            right=(RIGHT_CHAIN if chain_rows else RIGHT),
                            top=1.0 - TOP_IN / PLOT_H,
                            bottom=BOTTOM_IN / PLOT_H)

    tkey = tick_key(bars)
    # THE SPAN COUNTS ONLY WHAT IS DRAWN.  The probe statistic is in it when
    # its tick is (the knees sheet, where the tick can sit past the bar); on a
    # sheet that closes on the probe the bar already carries it, and counting
    # it again would only widen the axis.
    span = 0.0
    keys = ("total_ns", tkey, "p75_ns") if show_probe else ("total_ns", "p75_ns")
    for _, rec in bars:
        m = rec["meta"]
        for k in keys:
            if m.get(k):
                span = max(span, float(m[k]))
    hi = span * 1.05
    ticks = nice_ticks(hi)
    # The in-bar number's own width, in the axis's ns, measured on THIS box.
    # The geometry above is already final, so the width is the printed one.
    fig.canvas.draw()
    _probe = ax.text(0.0, 0.0, "888", fontsize=TS_SEG)
    fig.canvas.draw()
    label_min = (_probe.get_window_extent().width * LABEL_PAD
                 / ax.get_window_extent().width) * hi
    _probe.remove()

    used, row_labels, probe_drawn = [], [], False
    # THE ARTISTS THE ROW-BUDGET PASS RE-SIZES, 2026-09-08.  The bars are laid
    # out at BAR_H here and grown to the row's real budget at the bottom of
    # this function, because that budget is `pitch` -- inches per row -- and
    # the pitch is not known until the legend headroom solve has set the y
    # window.  Re-sizing a Rectangle is exact and costs one pass; drawing the
    # whole sheet twice to learn its own pitch would not be.
    bar_art = []            # (patch, yy, height factor of the bar, seg key)
    whisk_art = []          # (rule line, [cap lines], yy)
    tick_art = []           # (line, yy)
    value_art = []          # (cx, yy, ns, ink) -- written in the same pass
    totals = []
    for (label, rec), yy in zip(bars, ys):
        m = rec["meta"]
        segs = [s for s in sorted(rec["segs"], key=lambda s: ORDER.index(s[0])
                                  if s[0] in ORDER else 99) if s[0] != "missing"]
        total = float(m["total_ns"])
        # NESTED SEGMENTS ARE CONCENTRIC, NOT SIBLINGS.  Every one of them is
        # anchored at the end of the enclosing segment, so two of them (the
        # home RRQ window and the iMC RPQ inside it, on a cross-socket read)
        # start at the same x.  Drawn at one height the second simply covers
        # the first, and the reader sees one queue where two were measured.
        # Widest first, each one shorter and above the last, so the picture
        # says "inside" the way the numbers mean it.
        nested = sorted([s for s in segs if s[2] == "nested"],
                        key=lambda s: -s[1])
        nest_rank = {id(s): i for i, s in enumerate(nested)}
        widest_nest = nested[0][1] if nested else 0.0
        # WHERE the nested blocks hang: at the running end of the added
        # segment ORDER puts them behind, which is the TOR on every sheet.
        # Only THAT segment's number has to dodge them -- the IRQ before it
        # and the Unknown after it are clear, and testing them against the
        # row's widest nested block dropped their numbers for no reason.
        nest_end, _xr = 0.0, 0.0
        for _k, _n, _kd in segs:
            if _n <= 0:
                continue
            if _kd == "nested":
                nest_end = _xr
                break
            _xr += _n
        x = 0.0
        for seg in segs:
            key, ns, kind = seg
            if ns <= 0:
                continue
            lab, fill, hatch, ink = SEG[key]
            if kind == "nested":
                i = nest_rank[id(seg)]
                f, x0, z = NESTED_F * (0.72 ** i), x - ns, 4 + i
            else:
                f, x0, z = 1.0, x, 3
            h = BAR_H * f
            # NO WHITE EDGE ON A NESTED BLOCK, 2026-09-08.  The edge is
            # stroked over the patch's own boundary, so on a nested block it
            # lays 0.9 pt of WHITE across the enclosing segment's fill -- and
            # the nested block's value is written in white.  At FS_D_INPLOT
            # the digit is 0.200 in and the tallest nested block this family
            # draws is 0.181, so the glyph's head and feet landed exactly on
            # that white hairline and vanished.  Without it the overhang lands
            # on the ENCLOSING segment's fill, which is dark, so the digit
            # reads whole.  Nothing else is lost: the nested block is a
            # different registered hue AND a shorter bar, which is what says
            # "inside" (the outline never did).
            b = ax.barh([yy], [ns], left=[x0], height=h, color=fill,
                        hatch=hatch,
                        edgecolor=("none" if kind == "nested" else "white"),
                        linewidth=0.9, zorder=z)
            bar_art.append((b[0], yy, f, key))
            if key not in used:
                used.append(key)
            # An enclosing segment's number is centred in the part of it the
            # nested blocks do NOT cover; otherwise the two numbers sit side
            # by side and read as one (measured: "202" beside "128" rendering
            # as 202128).  WHEN THE FREE PART CANNOT HOLD IT THE NUMBER IS
            # DROPPED, not centred on the whole segment -- that fallback was
            # a guaranteed collision, and at TS_SEG = 19 it fired on the P4
            # threads sheet's two short read rows and printed "205" over
            # "129".  FREE_MIN is 1.0 and stays there: a number wider than the
            # free part overhangs it at both ends, and the left overhang lands
            # on white ground in the white ink the enclosing segment writes
            # in, i.e. it disappears.  So the number goes or it fits.
            cx = x0 + ns / 2.0
            draw_num = ns >= label_min
            if (draw_num and kind != "nested" and widest_nest > 0.0
                    and abs(x0 + ns - nest_end) < 1e-6):
                free = ns - widest_nest
                draw_num = free >= label_min * FREE_MIN
                cx = x0 + free / 2.0
            if draw_num:
                # DEFERRED to the row-budget pass below: whether a number can
                # be written at all is a question about the bar's THICKNESS,
                # and the bar is not its final thickness yet.
                value_art.append((cx, yy, ns, ink))
            if kind != "nested":
                x += ns
        # The probe's tick (mean since 2026-09-04, see tick_key): one sample
        # of this traffic, from the bwlat curve.  The local name stays p50
        # for the geometry comments below, which were measured with it.
        p50 = float(m[tkey])
        if segs and show_probe:
            # The total label steps past the marker when the marker sits at
            # or beyond the bar end (135 GB/s: bar 362, marker 379).
            #
            # THE STALL SHARE MOVED IN HERE 2026-09-04, with the frozen canvas.
            # It was the row label's third line; six rows in 3.55 in leave a
            # 0.428 in pitch and three lines of TS_ROW need 0.58 in, so the
            # label is two lines now -- the same shape as the breakdown twin's.
            # A parenthetical after the total is where that figure puts its own
            # second number, so the reader meets the idiom once.
            end = "%.0f ns" % total
            sf = m.get("stall_frac")
            if sf and float(sf) > 0.02:
                # A BARE NUMBER IN BRACKETS, not "(6 %% stalled)".  The word ran
                # the top row's label under the legend, and the breakdown twin
                # already prints an unexplained parenthetical the same way -- so
                # the caption defines it once, as it does there.  It is the share
                # of probe samples past three times the unloaded median.
                end += " (%.0f %%)" % (100.0 * float(sf))
            anchor = max(x, p50) if p50 > x - 0.01 * hi else x
            t = ax.text(anchor + TOTAL_PAD * hi, yy, end,
                        ha="left", va="center", fontsize=TS_END, color=INK,
                        fontweight="semibold", zorder=6)
            totals.append((t, anchor))
        if show_probe:
            ln, = ax.plot([p50, p50], [yy - BAR_H * 0.62, yy + BAR_H * 0.62],
                          color=INK, lw=LW_TICK, zorder=8,
                          solid_capstyle="butt")
            tick_art.append((ln, yy))
            probe_drawn = True
        if not segs:
            # A rung with no counter bar still says so, and it is anchored at
            # the probe whether or not the tick is drawn.
            ax.text(p50 + TOTAL_PAD * hi, yy, MISSING_NOTE, ha="left",
                    va="center", fontsize=FS_NOTE, color="#666666", zorder=6)
        # The probe's sample-level p25/p75 where the source carries it.
        p25, p75 = m.get("p25_ns"), m.get("p75_ns")
        if p25 and p75:
            lo, hi2 = float(p25), float(p75)
            yr = yy + BAR_H * 0.78
            rule, = ax.plot([lo, hi2], [yr, yr], color=INK, lw=LW_RULE,
                            zorder=7, solid_capstyle="butt")
            caps = []
            for xx in (lo, hi2):
                cap, = ax.plot([xx, xx],
                               [yy + BAR_H * 0.66, yy + BAR_H * 0.90],
                               color=INK, lw=LW_RULE, zorder=7,
                               solid_capstyle="butt")
                caps.append(cap)
            whisk_art.append((rule, caps, yy))
        # ONE LINE ON EVERY SHEET SINCE 2026-09-08, and the shared 20 pt type
        # size is why.  The label was two lines everywhere except the chain
        # variant; at TS_ROW = 14.0 two lines needed about 0.47 in of design
        # canvas against a 0.351 in six-row pitch and already only just fitted.
        # At FS_D_TICK = 20.0 one line alone is 0.33 in, so two are 0.67 --
        # nearly twice the pitch -- and PLOT_STYLE.md s2 forbids paying for
        # that with type size.  So the label takes the chain variant's form on
        # every sheet and pays in LEFT MARGIN instead, which is the cheap
        # direction here: the bars start at 0 and the widest one ends well
        # short of the axis.
        row_labels.append("%s  %.0f GB/s" % (label, float(m["load_gb_s"])))

    ax.set_xlim(0, hi)

    # MAKE ROOM FOR THE TOTAL LABELS BY MEASURING THEM, not by padding a
    # guessed fraction.  Each label is anchored in DATA coordinates at
    # `anchor + TOTAL_PAD * hi` with ha="left", so widening the axis slides the
    # anchor left while the label's PIXEL width stays put.  In axes fractions
    # the label's right edge is therefore
    #     anchor / hi + TOTAL_PAD + w_frac  <=  1
    # which solves in one step to  hi >= anchor / (1 - TOTAL_PAD - w_frac).
    #
    # It became necessary on 2026-09-03: the write rows moved to the same-op
    # ladder and dropped from 652 ns to 100, so the axis span is now set by a
    # 395 ns read bar whose "395 ns" label ran 20 ns off the canvas.  The old
    # rows' 740 ns p75 rule had been hiding the problem by making the axis
    # wide enough for free.
    fig.canvas.draw()
    aw = ax.get_window_extent().width
    need = hi
    for t, anchor in totals:
        w_frac = t.get_window_extent().width / aw
        room = 1.0 - TOTAL_PAD - w_frac
        if room > 0.05:
            need = max(need, anchor / room)
    if need > hi * 1.001:
        hi = need
        ticks = nice_ticks(hi)
        ax.set_xlim(0, hi)
        for t, anchor in totals:
            t.set_x(anchor + TOTAL_PAD * hi)

    # THE ROW STRIP IS CENTRED IN THE WINDOW, 2026-09-09.  y_lo and y_hi were
    # set half a row past the outermost row's CENTRE, which was even-handed
    # while the bar was BAR_H: it is not at BAR_ROW_MIN, because the ink is not
    # symmetric about a row.  The top row's whisker reaches 0.539 rows over its
    # centre and the bottom row's bar only 0.360 under its own, so the same
    # 0.60 leaves 0.061 rows of daylight above the strip and 0.240 below it --
    # the strip sits high in the box it was just given.  The window's SIZE does
    # not move here (ROW_PITCH_IN is a statement about it, and the legend solve
    # below is the only thing allowed to change it); only where the rows sit
    # inside it.
    _pitch0 = ax.get_window_extent().height / fig.dpi / (y_hi - y_lo)
    _bar0, _top0 = row_budget(_pitch0, bool(whisk_art), bool(tick_art))
    _over = _bar0 / 2.0 + _top0 / _pitch0
    _slack = (y_hi - y_lo) - (max(ys) - min(ys)) - _over - _bar0 / 2.0
    if _slack > 0.0:
        y_hi = max(ys) + _over + _slack / 2.0
        y_lo = min(ys) - _bar0 / 2.0 - _slack / 2.0
    ax.set_ylim(y_lo, y_hi)
    ax.set_yticks(ys)
    ax.set_yticklabels([] if no_labels else row_labels, fontsize=TS_ROW)
    ax.tick_params(axis="y", length=0, pad=6)
    ax.set_xticks(ticks)
    ax.set_xticklabels(["%g" % t for t in ticks])
    ax.tick_params(axis="x", labelsize=TS_X_TICK)
    ax.set_xlabel("Latency (ns)", fontsize=TS_AXIS, color=INK)
    frame_axes_design(ax, grid_axis="x")

    # HOW FAR EACH ROW'S INK REACHES, in the axis's ns.  The x window is final
    # here (the total-label solve above was the last thing that could move it),
    # so this is measured once and used by the legend solve below to answer one
    # question: would the block cover a bar?  Everything a row can draw is in
    # it -- the stack, the p25-p75 rule's right cap, the probe tick, and the
    # total label's own printed width.
    fig.canvas.draw()
    ns_per_px = hi / ax.get_window_extent().width
    row_ink = {}
    for patch, yy, _f, _k in bar_art:
        row_ink[yy] = max(row_ink.get(yy, 0.0), patch.get_x() + patch.get_width())
    for rule, _caps, yy in whisk_art:
        row_ink[yy] = max(row_ink.get(yy, 0.0), max(rule.get_xdata()))
    for ln, yy in tick_art:
        row_ink[yy] = max(row_ink.get(yy, 0.0), max(ln.get_xdata()))
    for t, anchor in totals:
        yy = t.get_position()[1]
        row_ink[yy] = max(row_ink.get(yy, 0.0),
                          anchor + TOTAL_PAD * hi
                          + t.get_window_extent().width * ns_per_px)

    # THE LEGEND SITS INSIDE THE BOX, UPPER RIGHT -- the breakdown twin's
    # placement (author 2026-09-04: "形式按照 path1_latency_breakdown_p1.png").
    # It fits there because the top row is always the ladder's cheapest rung,
    # so its bar and whisker end in the left third of the axis.  White and
    # opaque so it covers the grid; no bbox_to_anchor, so its two insets stay
    # equal (PLOT_STYLE.md s6).
    # THE FOUR SHEETS IN LEGEND_BOTTOM PUT IT AT THE LOWER RIGHT INSTEAD, so
    # the headroom it is paid in is not the void over the top row.  Same
    # chrome, same search, same insets -- only `loc` moves.
    # THE COLUMN COUNT IS MEASURED SINCE 2026-09-08, not declared.  It was
    # three on every sheet, chosen at TS_LEGEND = 16.0; at FS_D_LEGEND = 20.0
    # a three-column block is 473-657 px wide while the LABELLED sheets' box
    # is only 354-415 -- the one-line row label took the width -- so the block
    # hung out past the left spine, over the row labels.  A legend that leaves
    # the frame reads as a mistake (paperstyle.autosize_legend says so), and
    # PLOT_STYLE.md s2 forbids paying for the fit with type size, so the SHAPE
    # pays: draw() walks the columns down and takes the widest block that
    # fits inside the box and stays under LEGEND_MAX_H of its height.
    chain = chain_rows
    # Several source classes can share one displayed metric, e.g. the
    # remote TOR window measured separately for reads and writes.
    legend_styles = dict.fromkeys(SEG[k][:3] for k in ORDER if k in used)
    handles = [Patch(facecolor=fill, hatch=hatch, edgecolor="white", label=label)
               for label, fill, hatch in legend_styles]
    if probe_drawn:
        handles.append(Line2D([0], [0], color=INK, lw=LW_TICK,
                              label=PROBE_LABEL[tkey]))
    pack = dict(handlelength=1.1, handletextpad=0.4, columnspacing=0.9,
                labelspacing=0.28, borderpad=0.30,
                **dict(LEGEND_KW, borderaxespad=0.30))
    # THE SECOND PACKING, TRIED ONLY WHERE THE FIRST DOES NOT FIT, 2026-09-08.
    # A legend that costs one more ROW costs every bar on the sheet its
    # thickness -- the block sits inside the box, so the headroom solve buys
    # its height out of the bars (knees: 3 rows of legend put the pitch at
    # 0.270 in, and a 19 pt digit needs a 0.210 in bar that a 0.270 in pitch
    # cannot give once the whisker is placed).  Packing is move 1 in
    # PLOT_STYLE.md s1b and type size is not in the budget at all, so the
    # swatch and the gaps give way first.  MEASURED on the knees sheet, whose
    # box is 4.145 in wide: the three-column block is 4.727 in at the packing
    # above and 4.071 at this one, so the sheet goes 2 columns x 3 rows ->
    # 3 x 2 and its pitch 0.270 -> 0.332 in.  Nothing else in the family
    # reaches for it: the threads sheets already fit three columns, and the
    # chain sheets' nine and ten entries fit no in-box block either way.
    pack_tight = dict(pack, handlelength=0.8, handletextpad=0.28,
                      columnspacing=0.45, labelspacing=0.22, borderpad=0.20)
    # TWO MORE RUNGS OF THE SAME LADDER, 2026-09-09, and only the LEGEND_BOTTOM
    # sheets walk them.  There the packing buys something the sheets with the
    # legend on top cannot use: a block narrow enough to miss the bottom rows'
    # ink is a sheet that needs NO blank rows at all, i.e. the whole box goes
    # to the bars.  MEASURED on the Path 4 threads sheet, whose six entries
    # carry the family's two longest labels: at three columns the block is
    # 0.877 / 0.772 / 0.735 / 0.706 of the box wide and prices at 0.319 /
    # 0.330 / 0.397 / 0.445 in of pitch, so the two rungs added here are worth
    # 0.048 in of bar between them and the fourth is the one that costs the
    # sheet nothing at all.  The Path 2 threads sheet clears at the FIRST
    # packing, so it keeps the loosest block; the pair figure's narrower panels
    # land on the second (Path 2) and on two columns (Path 4).  The knees and
    # chain sheets do not see these rungs: their legend is not at the bottom,
    # so a tighter block would only change how they look, for nothing.
    pack_min = dict(pack, handlelength=0.7, handletextpad=0.22,
                    columnspacing=0.32, labelspacing=0.18, borderpad=0.16)
    pack_floor = dict(pack, handlelength=0.6, handletextpad=0.18,
                      columnspacing=0.24, labelspacing=0.16, borderpad=0.12)
    ncol_pref = LEGEND_CHAIN_NCOL if chain else LEGEND_NCOL
    bottom_leg = STEM in LEGEND_BOTTOM
    loc = "lower right" if bottom_leg else "upper right"
    packs = ((pack, pack_tight, pack_min, pack_floor) if bottom_leg
             else (pack, pack_tight))
    fig.canvas.draw()
    ab = ax.get_window_extent()

    box_h_in = ab.height / fig.dpi
    clear_ns = LEGEND_CLEAR_IN / (ab.width / fig.dpi) * hi

    def in_box(cand):
        lb = cand.get_window_extent()
        return lb.width <= ab.width and lb.height <= LEGEND_MAX_H * ab.height

    def window_under(f_top, x0):
        """The y_lo this block leaves the rows, in row units.

        `f_top` is where the block's top edge sits as a share of the box,
        measured from the box's bottom, and `x0` is its left edge in the
        axis's ns.  Both are PIXEL geometry, so neither moves when the solve
        moves the y limits -- which is what lets a candidate be priced without
        being committed to.

        A row is covered if its ink reaches into the block AND its bar's
        underside is below the block's top; the answer is then the y_lo that
        puts the block's top under the lowest such bar, which is one step
        (see the mirrored solve below).  Iterated because the bar's thickness
        is a function of the pitch this is setting.
        """
        lo = y_lo
        for _ in range(6):
            bar, _t = row_budget(box_h_in / (y_hi - lo),
                                 bool(whisk_art), bool(tick_art))
            top = lo + f_top * (y_hi - lo)
            cov = [yy for yy in ys if row_ink.get(yy, 0.0) + clear_ns > x0
                   and yy - bar / 2.0 < top]
            if not cov or f_top >= 0.9:
                break
            new = ((min(cov) - bar / 2.0 - TOP_PAD_ROWS - f_top * y_hi)
                   / (1.0 - f_top))
            if new >= lo - 1e-9:
                break
            lo = new
        return lo

    leg, above, best = None, False, None
    if bottom_leg:
        # THE SHAPE IS PRICED, NOT RANKED, 2026-09-09.  With the block at the
        # bottom right, "does it fit inside the box" no longer decides
        # anything worth having: every shape fits, and what separates them is
        # how many BLANK ROWS the sheet has to buy so the block misses the
        # rows' ink -- which is bar thickness, the one quantity the frozen
        # canvas leaves to this function.  So every (columns, packing) that
        # fits is priced by the y window it leaves and the cheapest wins;
        # ties go to the first one tried, i.e. the widest and shortest block,
        # which is the family's own preference.
        #
        # MEASURED, the two panels this matters on.  On its own 6.217 in box
        # the Path 4 threads sheet's three-column block clears the bars at the
        # fourth packing and buys nothing: pitch 0.445 in.  Inside the pair
        # figure the same panel is 5.742 in, NO shape clears, and the prices
        # run 0.312 / 0.324 / 0.329 / 0.395 at three columns against 0.377 /
        # 0.398 / 0.408 / 0.415 at two -- so the block goes 3 x 2 -> 2 x 3 and
        # the panel keeps 0.415.  First-fit would have taken the 0.312 and
        # printed the pair's bars THINNER than before this change.
        for nc in range(ncol_pref, 0, -1):
            for pk in packs:
                cand = ax.legend(handles=handles, fontsize=TS_LEGEND, ncol=nc,
                                 loc=loc, **pk)
                fig.canvas.draw()
                lb = cand.get_window_extent()
                if in_box(cand):
                    lo = window_under((lb.y1 - ab.y0) / ab.height,
                                      (lb.x0 - ab.x0) / ab.width * hi)
                    if best is None or lo > best[0] + 1e-6:
                        best = (lo, nc, pk)
                cand.remove()
            if best is not None and best[0] >= y_lo - 1e-9:
                break                   # costs no rows; nothing narrower can
        if best is not None:
            leg, ncol = ax.legend(handles=handles, fontsize=TS_LEGEND,
                                  ncol=best[1], loc=loc, **best[2]), best[1]
            fig.canvas.draw()
    else:
        for nc in range(ncol_pref, 0, -1):
            for pk in packs:
                cand = ax.legend(handles=handles, fontsize=TS_LEGEND, ncol=nc,
                                 loc=loc, **pk)
                fig.canvas.draw()
                if in_box(cand):
                    leg, ncol = cand, nc
                    break
                cand.remove()
            if leg is not None:
                break
    if leg is None and not own_fig:
        # COMPOSED: the caller owns the canvas, so moving the legend outside
        # this Axes is not this function's decision.  Take the narrowest block
        # and leave it inside.  No sheet reaches here today -- the pair
        # figure's right panel is 5.74 in and its three columns fit.
        leg, ncol = ax.legend(handles=handles, fontsize=TS_LEGEND, ncol=1,
                              loc=loc, **pack), 1
    if leg is None:
        # NO BLOCK FITS INSIDE THE BOX -- the two chain sheets, which carry
        # nine and ten entries beside the widest row label in the family.  The
        # legend then goes ABOVE the frame, where it has the whole 6.6 in
        # canvas instead of the 3.5 in box, and the plot box gives up its
        # height for it.  Same chrome, same size, same packing; only the
        # anchor moves.  Preview-only sheets, so the form may differ from the
        # paper's; the alternative was a one-column block covering three bars.
        for nc in range(ncol_pref, 0, -1):
            cand = fig.legend(handles=handles, fontsize=TS_LEGEND, ncol=nc,
                              loc="upper center", bbox_to_anchor=(0.5, 1.0),
                              **pack)
            fig.canvas.draw()
            if cand.get_window_extent().width <= fig.get_figwidth() * fig.dpi:
                break
            cand.remove()
        leg, ncol, above = cand, nc, True
    frame_legend_design(leg)
    leg.set_zorder(10)
    if above and own_fig:
        fig.subplots_adjust(top=1.0 - (leg.get_window_extent().height / fig.dpi
                                       + TOP_IN + LEGEND_ABOVE_PAD_IN) / PLOT_H)

    # THE LEGEND GETS ITS OWN HEADROOM, and it is solved, not guessed.
    # An end label is anchored in DATA coordinates while the legend is pinned
    # to the axes' corner, so a legend that overlaps the top row hides that
    # row's label -- and widening the axis to slide the label out from under it
    # is not a fix: on Path 4 the two clear each other only past 2.4x the data
    # span, which squeezes every bar into the left third.  So the axis keeps
    # the span the data asks for and the LEGEND gets blank rows above the top
    # bar instead.  The legend's height is fixed in inches, so its share `f` of
    # the axes is fixed too, and the y range that puts the top whisker under it
    # solves in one step:  H >= T / (1 - f),  T = top whisker - y_lo.
    fig.canvas.draw()
    ab = ax.get_window_extent()
    if loc == "upper right":
        lb = leg.get_window_extent()
        # +2 px: the frame's own line
        f = 0.0 if above else (lb.height + 2.0) / ab.height
        # THE ROW LABEL, NOT THE BAR, IS THE TOP INK ON A LABELLED SHEET.  At
        # FS_D_TICK a one-line label is taller than its own row, so it reaches
        # above the p25-p75 rule and it is what has to clear the legend.
        # Solved twice because the label's height in y-units depends on the y
        # range the solve is setting.
        for _ in range(2):
            top_ink = max(ys) + BAR_H * 0.95   # the p25-p75 rule sits highest
            if not no_labels and ax.get_yticklabels():
                per_row = ab.height / (y_hi - y_lo)
                half = 0.5 * max(t.get_window_extent().height
                                 for t in ax.get_yticklabels()) / per_row
                top_ink = max(top_ink, max(ys) + half)
            T = top_ink + TOP_PAD_ROWS - y_lo
            if f < 0.9 and T / (1.0 - f) > (y_hi - y_lo):
                y_hi = y_lo + T / (1.0 - f)
                ax.set_ylim(y_lo, y_hi)
                fig.canvas.draw()
                ab = ax.get_window_extent()
    elif best is not None and best[0] < y_lo - 1e-9:
        # THE SAME SOLVE, MIRRORED, 2026-09-09 -- and already done, by
        # window_under() above, which had to price this block to choose it.
        # What it buys is blank rows BELOW the last bar, so the block's top
        # edge sits under the lowest bar whose ink reaches into it.  On the two
        # standalone threads sheets nothing is bought: their bottom rows end at
        # a quarter of the axis and the block starts past that, so the window
        # stays the one the rows asked for and the void over the top row is
        # simply gone.  The pair figure's Path 4 panel is 0.475 in narrower and
        # does buy rows -- 0.36 of them, y_lo -5.81 -> -6.17.
        y_lo = best[0]
        ax.set_ylim(y_lo, y_hi)
        fig.canvas.draw()
        ab = ax.get_window_extent()

    # THE PITCH IS MEASURED AND ASSERTED, not chosen -- see ROW_PITCH_IN.
    # Only on a sheet that owns its canvas: the table's numbers are inches of
    # THIS canvas, and a composed figure's axes is a different height.
    fig.canvas.draw()
    box_in = ax.get_window_extent().height / fig.dpi
    pitch = box_in / (y_hi - y_lo)

    # ── THE ROW BUDGET, 2026-09-08: the bar takes what the row does not need,
    #    and the numbers are written only into a bar that can hold them ─────
    # `pitch` is inches per row and it is only known here, so this is where
    # the bar's real thickness is decided.  The row has to hold, from the top
    # of one bar to the top of the next: this bar, the furniture above it, the
    # daylight around that furniture, and the next bar.  Everything left over
    # is the bar's, floored at BAR_ROW_MIN of the row and at what a 19 pt digit
    # needs (bar_want_in(), 0.234 in).  The arithmetic is in row_budget(),
    # because the y-window solve above has to ask the same question.
    bar_rows, top_in = row_budget(pitch, bool(whisk_art), bool(tick_art))
    # THE GROWN BAR DOES NOT REACH HIGHER THAN THE OLD ONE DID, so the legend
    # headroom solve above -- which reserves BAR_H * 0.95 = 0.589 rows of ink
    # over the top row -- still clears it.  That is not luck: the whisker used
    # to be pinned to BAR_H (rule at 0.78, caps to 0.90, plus half of a 3.0 pt
    # projecting cap = 0.648 rows over the row's centre), and it is pinned to
    # INCHES now, so the taller bar pushes it up by less than the old
    # multiples did.  MEASURED, rows over the centre, old -> new: threads
    # 0.648 -> 0.608, knees 0.648 -> 0.629, chain P4 0.648 -> 0.629, chain P2
    # 0.648 -> 0.652 (its bar is already at the floor, so only the 0.004 rows
    # = 0.001 in of a slightly taller cap move).  The assert below is what
    # catches a future sheet that breaks this.
    top_rows = bar_rows / 2.0 + top_in / pitch
    old_top = (BAR_H * 0.90 + LW_RULE / 144.0 / pitch if whisk_art else
               BAR_H * 0.62 if tick_art else BAR_H / 2.0)
    assert top_rows <= old_top + 0.01, (
        "the row furniture now reaches %.3f rows over the row centre against "
        "the %.3f the BAR_H-pinned geometry reached: the top row would climb "
        "into the legend headroom the solve above already fixed"
        % (top_rows, old_top))
    for patch, yy, f, key in bar_art:
        # A HELD BLOCK KEEPS ITS PRINTED HEIGHT WHILE THE BAR GROWS -- that
        # difference is what says the home window is INSIDE the TOR window.
        rows = (NESTED_HOLD_ROWS if (key in NESTED_HOLD_KEYS
                                     and NESTED_HOLD_ROWS is not None)
                else bar_rows)
        h = rows * f
        patch.set_height(h)
        patch.set_y(yy - h / 2.0)
    half_whisk = (LW_RULE / 72.0 / 2.0 + WHISK_OUT_IN) / pitch
    for rule, caps, yy in whisk_art:
        yr = yy + bar_rows / 2.0 + BAR_GAP_IN / pitch + half_whisk
        rule.set_ydata([yr, yr])
        for cap in caps:
            cap.set_ydata([yr - half_whisk, yr + half_whisk])
    for ln, yy in tick_art:
        half = bar_rows / 2.0 + TICK_OUT_IN / pitch
        ln.set_ydata([yy - half, yy + half])
    # THE NUMBER GOES IN ONLY IF THE FILL CAN HOLD IT.  These digits are white
    # on the dark segments, so a glyph taller than the bar loses its head and
    # its feet to the white ground -- it reads as a clipped digit, not as a
    # label that overhangs.  PLOT_STYLE.md s2's rule for a label that does not
    # fit is to cut the label, and the value is not lost: the axis carries the
    # segment's length and data/ carries the number.
    bar_in = bar_rows * pitch
    if value_fits(bar_in, TS_SEG):
        ink_rows = digit_ink_in(TS_SEG) / pitch
        for cx, yy, ns, ink in value_art:
            # BASELINE, NOT va="center": va="center" centres the font's layout
            # box, which for digits (no descender) sits below the ink, and the
            # `yy - 0.06` that used to correct for it was a constant chosen on
            # one sheet's pitch.  The ink box is measured, so the digit is
            # centred on the bar exactly, on every sheet.
            ax.text(cx, yy - ink_rows / 2.0, "%.0f" % ns, ha="center",
                    va="baseline", fontsize=TS_SEG, color=ink, zorder=5)
    elif value_art:
        print("  %d in-bar value(s) not written: the bar prints %.3f in of "
              "fill and a %.0f pt digit needs %.3f"
              % (len(value_art), bar_in - BAR_EDGE_IN, TS_SEG,
                 digit_ink_in(TS_SEG)))

    if own_fig:
        want = ROW_PITCH_IN.get((len(bars), len(handles)))
        if want is not None:
            assert abs(pitch - want) < ROW_TOL_IN, (
                "row pitch %.3f in for %d bars and %d legend entries, table "
                "says %.3f (tol %.3f): the margins moved, so this sheet would "
                "print its bars at a different thickness than the breakdown "
                "twin" % (pitch, len(bars), len(handles), want, ROW_TOL_IN))

    if not own_fig:
        # What the caller needs to draw a leader to a row: the row's y in DATA
        # coordinates, in the order the CSV lists the bars.
        return [(label, yy, rec["meta"]) for (label, rec), yy in zip(bars, ys)]

    bad = ink_overflow(fig)
    if bad:
        print("  INK OVERFLOW: %s" % bad)
    out = os.path.join(HERE, STEM + ".pdf")
    fig.savefig(out)
    if out_png:
        fig.savefig(out.replace(".pdf", ".png"), dpi=200)
    plt.close(fig)
    w, h = fig.get_size_inches()
    assert (round(w, 3), round(h, 3)) == (FIG_W_DESIGN, FIG_H_PAIR), (w, h)
    print("wrote %s (%d rows, %.2f x %.2f in, pitch %.3f in, overflow=%d)"
          % (os.path.relpath(out, os.path.dirname(os.path.dirname(HERE))),
             len(bars), w, h, pitch, len(bad)))
    return len(bad)


if __name__ == "__main__":
    import argparse
    _ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    _ap.add_argument("--data", default=DATA_CSV,
                     help="segments CSV in data/, same schema as the knees one")
    _ap.add_argument("--stem", default=STEM,
                     help="output file stem, written beside this script")
    _a = _ap.parse_args()
    DATA_CSV, STEM = _a.data, _a.stem
    sys.exit(1 if draw() else 0)
