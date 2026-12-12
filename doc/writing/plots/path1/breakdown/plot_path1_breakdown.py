#!/usr/bin/env python3
"""path1_latency_breakdown - what a read costs when a CORE holds the line dirty.

The forward half of the two-panel breakdown pair.  Its twin,
../../path2/breakdown, draws the same four topologies for a line
NOBODY holds, where the home has to read memory; this figure draws them for a
line a core holds Modified, where the home snoops that core and takes its
forward instead.  Same canvas, same x axis, same bucket colours, same label
rules, so a bar here may be compared with the bar of the same name there.

THE FIGURE IS A CONTRAST BETWEEN TWO HALVES, split by a dashed rule
(re-cut 2026-09-01, user: "path1 的图变成现在 path1 图的 intraC interD，和
gdir 图后两个 bar 拼在一起"; numbering corrected the same day: "这个图是 path1
path3", the twin being path2 / path4):

    Path 1   the holder is a core on the HOME socket.  The home CHA pokes it
             directly: one CHA visit, one snoop, no UPI and no second visit.
    Path 3   the holder is a core on the OTHER socket.  The request crosses
             UPI to the home, opens a SECOND TOR transaction there, and only
             then is the snoop sent.

SIX BARS PER PATH since 2026-09-03 (user), host before device inside each
half; a host requester draws R over W, a device requester its two READ
opcodes over its two WRITE opcodes, and the ONE BAR THE MODEL CANNOT SPLIT
sits last:

    Path 1   IntraC R              S1.S1_M.S1_R              host TSC frame
             IntraC W              S1.S1_M.S1_W              host TSC frame
             InterD Rd             S1.S1_M.CXL_R-shared      device (400 MHz) frame
             InterD RdOwn          S1.S1_M.CXL_R-owned       device (400 MHz) frame
             InterD NC Push        S1.S1_M.CXL_W-nc_push     device (400 MHz) frame
             InterD NC             S1.S1_M.CXL_W-nc          device (400 MHz) frame
    Path 3   the same six on S1.S0_M.*, requesters InterC / InterC/D

THE OPCODE LINE IS THE HINT, NOT THE D2H OPCODE (user 2026-09-03: "rdshared
-> rd, rdown -> rdown, itomwr -> nc push, wowrinvf -> nc").  The bars keep
their D2H opcode as their KEY -- in `bar`, in data/write_segments.csv, in
data/tor_residency.csv and in the CSV this script writes -- and only the y
tick label is rewritten, through OPCODE_DISPLAY.  So a rename is a label
change and never a re-freeze.

(History: four read bars 2026-08-31; eight with one write bar each on
2026-09-02, F1; twelve with three device write opcodes the same day, D8c;
fourteen with the RdOwn read bar and that order on 2026-09-03; twelve again
the same day, when RdOwnNoData was withdrawn -- see DROPPED_OPCODES.)

THE WRITE BARS ARE THE READ BARS PLUS A RESIDUAL, and that is the finding, not
a shortcut.  A store to a line a core holds Modified walks the same path as the
load: the same home CHA visit, the same UPI crossing, and a snoop that changes
from SnpData to SnpInv without changing price (event_latency.md s5, events
24 / 21).  There is NO T_own on any bar here -- the ownership grant is the
I-state RFO premium (event 28) and it lives on the twin's I-state write bars.
The device push write (`nc_push` = ItoMWr) does not allocate in the device's
host-memory cache, so it carries no HMC Fill.

NOTHING IS DRAWN AS A RESIDUAL ANY MORE (user 2026-09-03: "remove all residual
bars in the figure", "remove the numbers on the bar's top").  Every bar drawn
in segments is a MODEL bar and ends where the model ends; the red block, the
measured tick and the "<measured> (<measured - model>) [TOR residency]" end
label are all gone from the canvas.  None of those quantities is lost: they
stay in data/path1_segments.csv (model / measured / residual / tor_res_ns),
in the stdout audit table, and in caption.md.  The one bar whose measurement
the model cannot account for is not given a residual either -- it is drawn
undivided, see below.

THE `nc` WRITE BAR IS NOT SPLIT (user 2026-09-03: "I decide to give up
explaining and breakdown the wowrinvf case ... move it down to the bottom.
and do not split it, write a unexplained on the bar").  WOWrInvF is the last
bar of each half and is drawn as ONE undivided block at its MEASURED length
with the word "unexplained" in it -- no segments, no strips, no number.  What
was drawn there until this date, and is now withdrawn as a claim: a second CXL
Cross after the push on Path 1 (the data-and-ExtCmp round trip the write
barrier waits for) plus a Mem Wr strip from the end of the snoop, and on
Path 3 the strip alone.  The segments are still in data/write_segments.csv,
so restoring the split is a one-line change here; the reason it is withdrawn
is in log.md.

WRITE-BAR HEIGHT USES ONE CONVENTION FOR ALL FOUR (understanding/log.md D8):
`median - 25`, host and device alike.  The READ bars do not: they drop 25 on a
host bar and 3 on a device bar, because a device request pays no core pipeline
stall.  So the device write bar and the device read bar above it are NOT on the
same height convention -- flagged to the author in log.md, and switchable with
extract_write_data.py --dev-drop 3.

STRIPS ON WRITE BARS: the LDir strip hangs under every SPLIT bar, read or
write (the CHA visit resolves the local directory whichever the request is).
The GDir / HitMe / RDir strips hang under the Path-3 READ bars only (work
order F1: "strip only under P3's read bar").  The Mem Wr strip was the two
WOWrInvF bars' (D8d) and goes with the split: the undivided bar carries no
strip.

THE GDir UPDATE (D8i, 2026-09-03, user: "put an extra ~50ns GDir update in
path3 rdshared rdownnodata wowrinvf and itomwr").  On Path 3 the far holder's
dirty line, and the directory bits that ride on it, is written to memory after
the snoop returns and before the home answers the device.  The Path-3 device
bars that are still split carry it as a serial 50 ns segment between the return
UPI leg and the return CXL leg: RdShared (from the reducer,
reduce_fwd_hitme.T_DIRUPD) and ItoMWr (extract_write_data.py).  RdOwn does NOT: an owning read
forwards the dirty line to the device, writes nothing and leaves the directory
as it was, so that bar now draws RdShared's segments MINUS the update.  The
host bars carry none either (the host read's write-back is posted, the host
write makes no memory write), and Path 1 carries none.  Canon 50 = event
11-12, the same exposed DRAM write Mem Wr prices; not fitted.  The evidence,
run by run, is doc/opened_issues/path3_holder_writeback.md.

A BAR NAME SAYS WHICH CROSSINGS ARE IN THE BAR, and the two halves name them on
two different axes -- this is the one trap of the figure and the caption must
carry it.  On the Path-1 bars Intra/Inter is the requester->home axis the rest
of the paper uses (IntraC crosses nothing, InterD crosses CXL).  On the Path-3
bars it is the HOLDER->requester axis (user decision 2026-08-28, ds §11.2 /
§12.8): InterC means a socket-0 core holds the line and a socket-1 core reads
it.  Under the requester->home axis those two bars would read IntraC and
InterD, because their home is the requester's own socket.  A label alone does
not identify a bar across the two halves; the caption carries the corner.
A REPEATED-LABEL CUT WAS DRAWN AND REVERTED on 2026-09-01: both halves briefly
read IntraC / InterD, with the Path number carrying the holder's socket.  The
user took it back the same day -- "这 2 个图的 y 轴应该还是 intraC interD
interC interCD" -- so the 2026-08-28 naming stands and so does its trap.

WHAT MOVED IN (2026-09-01, user request).  The two Path-3 bars, their
GDir / HitMe / RDir strips, and the whole August fwd_hitme_breakdown freeze
(extract_fwd_data.py, data/fwd_segments.csv, data/fwd_result.csv,
data/provenance.json) came here from the twin's directory.  The pair now splits
along the mechanism -- a forwarded read here, a memory read there -- instead of
along the socket.  The two bars this figure gave up in exchange, InterC
S1.S1_S.S0_R and InterC/D S0.S0_S.CXL_R-shared, were clean-Shared reads with no
snoop in them at all; the twin's I-state bars now carry the "nobody hands the
line over" story for the whole pair.

TWO RUNS IN ONE FIGURE.  The Path-1 bars are derived here from the June
cacheline_state_lat sweep (see build_bars); the Path-3 bars are read from
data/fwd_segments.csv, which extract_fwd_data.py froze through the reducer from
log/fwd_hitme_breakdown/20260828_0630.  The two runs agree on every corner they
share -- freeze_i_bars.py in the twin's directory asserts three of them before
it writes -- and the only cross-run quantities are measured totals, never a
drawn segment: HMC Lkup 120, CXL Cross 168 and HMC Fill 127 are derived from
the June run here and reproduce the August freeze exactly (asserted below).

EACH PATH-3 BAR STANDS FOR BOTH `--m-construct` REGIMES AT ONCE, because the
two draw the same serial path: same buckets, same values, same model total
(load_fwd_bars() asserts all three).  The GDir-vs-HitMe contrast was never in
the bar, so it is drawn where it belongs -- as the two PARALLEL strips under
those bars -- and the two measured totals stay separate in the audit table and
the CSV.  `dram` is a plain store from the S0 core: its RFO is served from
memory and the home allocates no HitMe entry.  `fwd` puts a HOME-socket store
in front of it, so the S0 store's RFO is a cache-to-cache forward, which is the
one construction that allocates an entry on this part (hitme_remote_m_oracle
README §3b).  The Path-1 bars carry no such strips: their holder is on the home
socket, so no HitMe entry is ever consulted.

EVERY LOOKUP IS DRAWN PARALLEL, NOT IN SERIES.  The 22 ns segment is named TOR
Insertion -- the request-class CHA visit (mesh in, queue, a TOR entry, the
pipeline pass, data service on a hit) -- and the LOOKUPS that resolve inside
that visit hang under it as thin strips starting at the segment's middle: the
green LDir strip on every bar, plus, on the two Path-3 bars, the hatched HitMe
strip (same pass, no memory) and the flat GDir strip, whose end sits at the
middle of UPI because the home issues the memory access speculatively and it
returns once the snoop is already on the wire.  None is added to the model.
GDir and HitMe share one colour because they are one job; hatch vs flat,
because they are two structures.  Under the Snp segment of a Path-3 bar sits
the RDir strip: the holder socket's own tag/SF pass, real (tor_ipq = 1/op
there) and free (~0 exposed ns).

THE 2026-08-31 "RDir 22 + Snoop 16" SPLIT IS RETRACTED (2026-09-01), refuted by
this figure's own Path-1 control: the snoop is ONE canon 38 (event 21), and the
peer CHA's SF pass rides IPQ inside it at ~0 exposed ns -- it opens no TOR
transaction of its own.  Only a REQUEST crossing pays a far-end TOR insertion,
which is why the Path-3 bars carry a second 22 and the snoop path does not.

BOTH STRIPS ARE SPANS, NOT DURATIONS, and none may be measured against the x
axis (this is why none carries a number).  Each marks WHEN its lookup is
outstanding, not how long it takes.

WHICH STATISTIC - not one statistic for all four bars.  The two host bars are
true medians of per-op TSC samples; the two device bars come from
dev_measure_page(), which times a 64-line batch as ONE serialized task and
returns cycles/64, so every device sample is already an arithmetic MEAN.  The
two frames may share a ns axis and may never be subtracted.

Data: results/cacheline_state_lat_20260615_new_s_construction/chart/
(chart_M_R.csv + chart_S_R.csv + chart_E_R.csv `median_ns`) for the Path-1 read
bars, data/fwd_segments.csv + data/fwd_result.csv (data/provenance.json) for
the Path-3 read bars, and data/write_segments.csv (data/provenance_write.json,
frozen by extract_write_data.py) for the write bars.

Outputs (this directory): path1_latency_breakdown.{png,pdf} (all twelve bars)
plus path1_latency_breakdown_p1.{png,pdf} and _p3.{png,pdf} (one path each,
work order rule 9 -- splitting the figure is a LAYOUT choice the author makes),
and data/path1_segments.csv.

THE CANVAS IS FROZEN AT 6.6 x 3.55 in ON EVERY PAPER RENDER (user 2026-09-03:
"the size is fixed as mod_sf/figs/ws_residency.pdf").  PLOT_STYLE.md s1b names
THIS FIGURE in its table at 475.2 x 255.6 pt, beside ws_residency and
path2_bw_saturation, and the paper renders are exactly that whatever the bar
count.  The 2026-09-02 write bars had grown the height by one row per extra
bar; that is withdrawn.

What that costs and what it buys.  The height no longer absorbs bars, so the
ROW PITCH is derived from the bar count instead of fixed: six bars give
0.401 in against the four-bar 0.572, and the bar drops from 0.332 to 0.233 in.
TS_SEG pays for it -- 19 -> 13 pt, which is 6.6 pt printed, the family's own
in-plot size (it was 9.6, oversized) -- and the figure gets MORE accurate for
it: the label-fit minimum falls from 66 ns to 48, so 50 and 56 are drawn to
scale now instead of being inflated to hold their digits.  Nothing else moves;
the width is untouched, so the LaTeX include scale 3.335/6.6 and every printed
type size are what they were.

THE COMBINED RENDER IS NOT A PAPER FIGURE and is exempt.  figs/, _all_figs/ and
figure_plan.zh.md all name the per-path PDFs; only the retired _backup/ trees
reference the combined one.  Twelve bars do not fit 3.55 in -- measured, the y
tick blocks overlap by 0.119 in and the legend covers two bars -- so it keeps
growing by ROW_IN and is a working preview for choosing the layout, nothing
more.

Usage:  python3 plot_path1_breakdown.py            # all three renders
        python3 plot_path1_breakdown.py --path 1   # just the Path-1 pair
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import os
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.font_manager import FontProperties
from matplotlib.patches import Patch
from matplotlib.textpath import TextPath

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[4]

# frame / grid / legend furniture is shared by every paper figure — spec in
# doc/writing/plots/PLOT_STYLE.md, code in doc/writing/plots/paperstyle.py
sys.path.insert(0, str(HERE.parents[1]))
from paperstyle import (INK, LEGEND_KW, frame_axes, ink_overflow,  # noqa: E402
                        FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_LEGEND, FS_D_INPLOT)
RUN = REPO / "results/cacheline_state_lat_20260615_new_s_construction"
FWD = HERE / "data" / "fwd_segments.csv"        # the two Path-3 READ bars
WRT = HERE / "data" / "write_segments.csv"      # all four WRITE bars
FRAME = {"S1.S0_M.S1_R": "host TSC", "S1.S0_M.CXL_R-shared": "device clock",
         "S1.S1_M.S1_R": "host TSC", "S1.S1_M.CXL_R-shared": "device clock",
         # the RdOwn read bars (user 2026-09-03), June sweep, both paths
         "S1.S1_M.CXL_R-owned": "device clock",
         "S1.S0_M.CXL_R-owned": "device clock"}
# where each bar's MEASURED total comes from.  The model segments are shared;
# only these medians are cross-run.  THE WRITE BARS ARE ALL ONE RUN -- the June
# sweep -- while the Path-3 READ bars are the August one, so a Path-3 read bar
# and the write bar under it are a cross-run comparison and the caption says so
# (the same note the two halves of the figure already carry).
SOURCE_RUN = {"IntraC R": "cacheline_state_lat_20260615_new_s_construction",
              "InterD RdShared": "cacheline_state_lat_20260615_new_s_construction",
              "InterC R": "fwd_hitme_breakdown/20260828_0630",
              "InterC/D RdShared": "fwd_hitme_breakdown/20260828_0630",
              "IntraC W": "cacheline_state_lat_20260615_new_s_construction",
              "InterC W": "cacheline_state_lat_20260615_new_s_construction",
              # THE RdOwn READ BARS (user 2026-09-03) are June on BOTH paths:
              # the August fwd_hitme run has no owned-hint cell, so on Path 3
              # RdOwn beside RdShared is a cross-run pair, like the write bars.
              "InterD RdOwn": "cacheline_state_lat_20260615_new_s_construction",
              "InterC/D RdOwn": "cacheline_state_lat_20260615_new_s_construction"}
# D8c: the three device write opcodes, all from the same June sweep.
for _op in ("ItoMWr", "WOWrInvF", "RdOwnNoData"):
    for _req in ("InterD", "InterC/D"):
        SOURCE_RUN[f"{_req} {_op}"] = \
            "cacheline_state_lat_20260615_new_s_construction"

# ── palette ─────────────────────────────────────────────────────────────────
# ONE FAMILY FOR THE WHOLE path1 SET (unified 2026-08-25, user: "统一一下
# 风格 ... 颜色"), and shared verbatim with the twin
# ../../path2/breakdown since 2026-08-27 ("配色和样式和
# path1对齐").  The other three figures in doc/writing/plots/path1/
# draw the low-saturation blue / red / green / brown set that ws_residency
# settled ("颜色要低饱和低亮度" then "参考 ws_residency 这个配色").
#
# The buckets are encoded as GROUPS rather than unrelated hues:
#
#     purple #7b4b94   TOR Insertion   the request-class CHA visit
#     green  #468f63   LDir Lkup     the requester/home CHA's own tag/SF pass
#     pink   #c374b1   RDir Lkup     the same pass one socket over.  NOT a
#                                    second green since 2026-09-01: the two
#                                    sit on one bar and read as one colour --
#                                    see the bucket entry for the numbers
#     warm trio        the three TRANSPORT legs
#       gold #bd8a20     UPI Cross
#       red  #924239     CXL Cross   (the dominant leg, so it takes the dark one)
#       orange #bc582f   Snp
#     blue pair        the device HOST-MEMORY CACHE, one structure, two visits
#       deep  #236292    HMC Lkup
#       light #4c96d1    HMC Fill
#     charcoal #55534e the DIRECTORY-SOURCE strips, GDir flat / HitMe hatched
#
# The four base hexes are ws_residency's, verbatim.  #4c96d1 is a LIGHTER STEP
# OF THE SAME BLUE, not a new hue: OKLCh H 245 exactly like #236292, L 0.651 vs
# 0.480, C 0.115 — inside the family's own 0.100-0.129 chroma band, which the
# light blues that merely LOOK muted are not (#6f9dc4 C 0.076, #7ba7cd 0.073,
# #82aed2 0.071 all FAIL the 0.10 chroma floor and read as gray; #4e8ab8 keeps
# the chroma but drops to dE 13.3 against #236292, under the hard 15
# normal-vision floor).  The old sky #4fb3e6 passes too but sits at L 0.728,
# well above the family's 0.666 ceiling — it is the one that looked out of
# place.
#
# Validated as ONE five-colour set, all pairs (2026-08-25):
#   node validate_palette.js "#236292,#4c96d1,#bd8a20,#468f63,#924239" \
#        --mode light --pairs all
#   PASS lightness band / chroma floor / CVD separation (worst all-pairs
#   #468f63 vs #bd8a20 dE 8.0 protan, i.e. AT the 8.0 target) / normal-vision
#   floor (dE 16.0); WARN contrast 3.0:1 on the gold, relieved by the value
#   label drawn inside every segment.
# The four later additions (purple, orange, light green, charcoal) were each
# measured on their REAL edges in this figure with the repo's check_palette.py;
# the numbers are at their BUCKET entries below.
#
# TEXT ON FILL IS WHITE ON EVERY SEGMENT (user 2026-08-25: "bar 里的字变成
# 白色").  It was picked per bucket by WCAG contrast until then, which put
# black digits on the light fills and white on the dark ones — segments of one
# bar carrying two ink colours, which reads as two objects.
#
# What that costs, measured against #ffffff (the WCAG body-text bar is 4.5:1,
# the large-text bar 3:1; these digits print at 9.6 pt, so 4.5 is the honest
# one to compare against):
#   #924239  6.86  ✓          #236292  6.49  ✓        #7b4b94  6.41  ✓
#   #55534e  7.68  ✓          #bc582f  4.59  ✓
#   #468f63  3.91  under 4.5    #4c96d1  3.19  under 4.5
#   #bd8a20  3.08  under 4.5   <- the weakest, and the one to watch in print
# All clear 3:1.  The relief is that these are not prose: each is a 2-3 digit
# number at 19 pt drawn, isolated in its own block of flat colour, with a
# 1.2 pt white separator on each side.  If the gold reads washed out on paper
# the fix is to darken that fill a step, NOT to put the black back.
INK2 = "#52514e"
MUTED = "#898781"
BASE = "#c3c2b7"

# ── the residual mark (EVERY bar since 2026-09-03; write bars only before) ──
# PLOT_STYLE.md sC3 reserves #d03b3b for "measured minus modelled" and forbids it as
# a data-bucket hue, so the block is drawn as WHITE fill + red hatch + red edge:
# it is visibly not one of the nine coloured buckets.  The sign picks the
# pattern (the fig1 convention, memory `paper-figure-workflow`):
#     model > measured   red diagonal hatch, from measured back to model
#     model < measured   red dots,           from model out to measured
# SINCE 2026-09-02 (second round) THE DEVICE WRITE BARS CARRY "Dev Data Push"
# AS A NAMED SEGMENT, so the block is what is left AFTER it: 0 on the anchor
# bar InterD W (by construction, no block drawn), +59 on InterC/D W.  The
# host write bars are unchanged (+2, +31).  The slash branch exists so a
# re-freeze cannot silently draw an over-model as an under-model.
# A BLACK TICK marks the measured median at the far edge of the block.  It is
# not redundant with that edge: every segment on this figure is drawn at a
# label-fit MINIMUM width, so the bar's drawn length is not its model total,
# and the tick is the one mark on the bar whose x position a reader may trust
# against the axis.
# The block is NOT NAMED and NOT IN THE LEGEND: it is what the model still
# does not account for once Dev Data Push is in it.  It carries no number
# either -- at 2 to 59 ns the block is narrower than its own digits.
RESID_INK = "#d03b3b"
RESID_HATCH = {"over": "///", "under": "..."}
RESID_LW = 1.2          # design canvas, i.e. 0.6 pt printed

BUCKET = {
    # key: (label for legend, fill, hatch, text-ink-on-fill)
    "frame":  ("Core Stall", "#eceae4", "//", INK2),
    "fe":     ("L1/L2 Lkup", "#eceae4", None, INK2),
    "upi":    ("UPI Cross", "#bd8a20", None, "white"),
    # THE 22 ns SEGMENT'S REAL NAME (renamed 2026-09-01, user; every 22 here
    # was "LDir Lkup" or "LLC Lkup" before).  The canon 22 (T_llc,
    # r_llc - r_l2) prices a REQUEST-CLASS CHA VISIT -- mesh in, queue, a TOR
    # entry of the request's own, the pipeline pass, data service on a hit --
    # not the SF/LLC lookup inside that pass (an SRAM tag read is single-digit
    # ns; event 2's ~23 carries a ~14 ns mesh swing).  The lookups are strips
    # under the segment now: they happen, they order, they take no length.
    # The control that settled it is this figure's own Path-1 IntraC: with the
    # SF lookup provably inside the first 22, the remaining leg still measures
    # ~42 = the whole Snoop, not 38 - 22.  Full write-up: log.md 2026-09-01.
    # COLOUR #7b4b94 -- the retired RDir purple, reused on purpose: same
    # bucket, same name, same colour in both breakdown panels.
    # Validated 2026-09-01 (check_palette.py) on this figure's real edges:
    #   tor|upi 28.1 worst-CVD / tor|snp 20.0 (13.7 tritan) /
    #   link|tor 14.4 normal 11.4 protan (tritan 7.7, recorded not fixed --
    #   the canonical validator does not gate on tritan) /
    #   tor over its strips: green 23.8/14.0, charcoal 14.1/11.2.
    #   White digits 6.41:1.  All-pairs tor-vs-hmc_rd 1.8 protan is a
    #   long-recorded never-adjacent pair (CXL red always between them).
    "tor":    ("TOR Insertion", "#7b4b94", None, "white"),
    # STRIP-ONLY since 2026-09-01: the CHA tag/SF (local directory) lookup,
    # drawn under the second half of every TOR Insertion visit.  Green as
    # always; it no longer takes bar length.
    "uncore": ("LDir Lkup", "#468f63", None, "white"),
    # THE LLC data-array lookup HAD A BUCKET HERE (added 2026-08-31 as a
    # segment, made strip-only 2026-09-01, REMOVED 2026-09-01 on user
    # request: "去掉 llc lkup").  One CHA visit resolves the snoop filter
    # AND the LLC data array in ONE pipeline pass (event_latency.md
    # events 3-4, merged, canon `T_llc` = 22 ns), so the two lookups were
    # never separable in time -- drawing both as stacked strips said the
    # same thing twice.  ONE strip is kept, the LDir one, because the
    # directory OUTCOME is what decides whether a snoop follows; the LLC
    # half is prose now, in caption.md.  Its retired colour #c46ea1 and the
    # seven-adjacency palette work that picked it are in log.md.
    #
    # THE HOLDER SOCKET'S OWN CHA PASS, strip-only (added 2026-09-01, user:
    # "38 下面画一个 rdir lookup").  The arriving snoop walks the remote
    # tag/SF before any core is poked.  It is REAL (tor_ipq = 1/op at the
    # holder socket) and it is FREE (exposes ~0 ns -- the whole point of the
    # same-day retraction), so it is a strip under the Snp segment, never a
    # length.  Drawn over the FIRST half of that segment: the pass happens
    # when the snoop lands, before the core poke -- a span marking WHEN, not
    # how long.  Path-3 bars only: on a Path-1 bar the home CHA and the
    # holder's CHA are the same CHA, and its pass is already the LDir strip.
    # COLOUR #c374b1 -- A PINK, NOT A SECOND GREEN (user 2026-09-01: "rdir 换一
    # 个能和其他 bar 分辨出来的颜色").  It was the LIGHTER STEP OF THE LDir
    # GREEN, #6fae8c, on the family's one-structure-two-instances idiom (HMC
    # Lkup #236292 / HMC Fill #4c96d1).  MEASURED and dropped: the dataviz
    # skill's validate_palette.js reads #6fae8c vs #468f63 at normal-vision
    # dE 10.9, under the HARD floor of 15 -- the two strips are hard to tell
    # apart even with full colour vision, which is exactly what the user saw --
    # and #6fae8c also failed the chroma floor (C 0.082, reads gray) and the
    # 3:1 contrast floor (2.52 on the surface), so on a 0.06 in strip it was
    # washed out as well.  The idiom does not survive here because the two
    # instances SIT ON ONE BAR a few ns apart, where the twin's do not.
    #
    # #c374b1 measured 2026-09-01 on its real edges (validate_palette.js,
    # min(protan, deutan) / normal / tritan):
    #   rdir|uncore   10.8 / 23.8 / 20.7   the pair that was broken
    #   rdir|tor      15.2 / 17.3 / 17.9   the segment the strip hangs under
    #   rdir|gdir     20.1 / 25.7 / 24.4
    #   rdir|upi      17.2 / 20.1 /  3.5   tritan recorded, not chased
    #   rdir|snp      16.3 / 16.9 / 11.2   the twin's edge
    #   rdir|hmc_fill  6.0 / 17.3 / 21.6   NEVER ADJACENT, and not a legend
    #                                      neighbour either -- recorded
    #   L 0.664, C 0.126, contrast 3.17 -- inside the family's own band
    #   (L <= 0.666, C 0.100-0.129) and above the 3:1 floor the old green
    #   missed.
    # REJECTED, all measured the same day: #6fae8c (above); #c46ea1, path1's
    # retired LLC-strip pink, normal 14.6 against the Snp orange; #cc71a4,
    # only 9.6 against the LDir green; #bc76be, 4.7 against HMC Fill; every
    # low-chroma mauve (e.g. #a3789c, C 0.073) fails the chroma floor AND the
    # CVD target.  A grid over the whole hue circle inside the family's L/C
    # band returns pinks and nothing else: green, gold, orange and red all
    # collapse onto one axis under protan/deutan, and blue is the HMC pair's.
    "rdir":   ("RDir Lkup", "#c374b1", None, "white"),
    # THE SNOOP: the whole holder-side round trip, canon 38 ns = event 21
    # T_edwn (route 12-15 + the serial wait + the joint pipeline remainder;
    # event 22: forwarding DIRTY data adds nothing on top).  ONE SEGMENT on
    # BOTH halves since 2026-09-01 -- the 2026-08-31 "RDir Lkup 22 + Snoop
    # 16" split of the Path-3 bundle is RETRACTED, refuted by this figure's
    # Path-1 control (the pure poke, with the SF pass provably already paid,
    # still measures ~42; a serial 22 at the peer CHA would put InterC at
    # ~146 against its measured 126).  The peer CHA's SF pass is real but
    # rides IPQ as a sub-action of the home's open TOR transaction.  The
    # retraction lives in the reducer (reduce_fwd_hitme.py T_SNP = 38); this
    # file only draws it.
    # This-run cross-checks of the canon 38 (printed by build_bars): host
    # on-die M-S = 42, E-S = 39; device-path M-S = 40, E-S = 37.
    #
    # COLOUR #bc582f, chosen by MEASUREMENT on 2026-08-31 with the repo's
    # validator (doc/writing/plots/_archive/path2_bw_lat_curve/check_palette.py,
    # the stand-in for the dataviz skill's validate_palette.js) and re-checked
    # 2026-09-01 on the post-merge edges: upi->snp is a real adjacency
    # (12.6 normal / 11.9 protan / 8.3 deutan / 10.9 tritan, PASS),
    # uncore->snp 8.2 deutan / 20.3 normal, and snp->hmc_fill 23.3.  Same
    # warm "transport leg" group as UPI/CXL, which is what the segment is.
    # LABEL "Snp", not "Snoop" (user 2026-09-01, with the 3-3-4 legend): the
    # short form is what lets the fourth entry fit the legend's last column.
    # Prose keeps the full word and notes the legend abbreviation once.
    "snp":    ("Snp", "#bc582f", None, "white"),
    # the two device-internal segments: the host-memory-cache self-hit
    # endpoint (120) leading, the cacheable install (127) trailing.  Same hue,
    # two steps of lightness, because they are the same structure.
    "hmc_rd": ("HMC Lkup", "#236292", None, "white"),
    "hmc_fill": ("HMC Fill", "#4c96d1", None, "white"),
    # DEV DATA PUSH (named 2026-09-02, user; it was the unnamed red residual
    # block until then).  The device-side tail of a push write: the host
    # answers an ItoMWr with one GO_WritePull (CXL 4.0 transaction layer
    # s3.2.4.2.11, table 3-23 -- no ExtCmp, no separate GO), then the DCOH
    # pulls the 64 B out of the AXI write buffer, sends it D2H and returns B,
    # waiting for nothing more.  Priced once, on the anchor bar InterD W of
    # this figure (extract_write_data.py: 407 - 3 - 348 = 56), and drawn at
    # that one value on every device write bar of both panels.
    # ITS OWN BLUE, FLAT, NO HATCH (user 2026-09-02, third round: "颜色换一个，
    # 也是蓝色系，和另两个 hmc 不一样。不要加斜杠").  The first cut drew it as
    # the HMC Fill blue with a back-slash hatch (the Own idiom); the user
    # wants a third blue instead.  #4956fa is OKLCh L 0.55 / C 0.24 / H 272,
    # a royal blue against the family's two steel-blue steps (#236292 H 245
    # L 0.48, #4c96d1 H 245 L 0.65), and it is the CALMEST blue that clears
    # the validator's two floors: a grid over H 200-300, L 0.43-0.72,
    # C 0.10-0.27 (validate_palette.js's own OKLab / Machado math, white
    # digits >= 3:1) finds nothing under C 0.24 that keeps normal-vision
    # dE >= 15 against BOTH HMC blues -- the two sit on either side of it in
    # lightness, so only chroma and a 27-degree hue swing can separate it.
    # Measured: worst normal 17.2 (vs HMC Lkup), worst CVD 15.1 (vs HMC Fill),
    # tritan 7.0, white digits 5.3:1.  Rejected: every blue with C <= 0.21
    # (best worst-normal 13.5 at #006dec); the H 286-292 periwinkles that pass
    # at C 0.205 (#8664f3, normal 15.3 vs TOR) read as purple, not blue.
    # Numbers and the search in log.md 2026-09-02 third round; PLOT_STYLE.md sC4.
    "push":   ("Dev Data Push", "#4956fa", None, "white"),
    # D8c (2026-09-02, user): the two segments only a WOWrInvF / RdOwnNoData
    # write bar draws.  No ninth or tenth hue exists for this figure (PLOT_STYLE.md
    # sC4, the Own precedent: a grid over the whole circle returns nothing that
    # clears the normal-vision floor of 15 against the buckets already here), so
    # each takes the hue of the STRUCTURE IT NAMES and a back-slash hatch says
    # "the write-side twin of that structure".
    #
    # Mem Wr = one DRAM write, req->ack, canon 50 (event 11-12).  It is the
    # home's memory access on the write side, so it is GDir Lkup's grey.
    # A STRIP since D8d (2026-09-03, user): the memory writes run under the
    # ExtCmp round trip, off the critical path, so on this figure the bucket is
    # hung under the WOWrInvF bar from the end of Snp; the twin still draws it
    # in-bar on Path 2 / 4.  Same swatch either way.
    # Ink #8f8c86, the LIGHTER step of that grey, the Own idiom exactly:
    # measured 2026-09-02 with the dataviz skill's validate_palette.js,
    # ΔE 19.8 normal / 19.8 CVD from the fill and 3.27:1 against white (the
    # family's white hatch would erase the white value digit).  Rejected:
    # #9a978f, ΔE 23.4 but only 2.84:1 against white.
    "mem_wr":      ("Mem Wr",      "#55534e", "\\\\", "white"),
    # HMC Install = the device installs the line in its host-memory cache and
    # sends no data, canon 85 (event 19 T_fill).  Same structure as HMC Fill, so
    # HMC Fill's blue.  Ink #164a68 is a DARKER step of that blue, not the
    # lighter one the Own idiom prescribes, and the reason is measured: #4c96d1
    # is already a light blue, so every lighter step fails the 3:1-against-white
    # floor long before it reaches ΔE 15 (best #93bfe4, ΔE 14.2 and 1.89:1;
    # #a9cbe8 ΔE 18.6 but 1.65:1; #82b4df 10.5 / 2.14:1 -- all rejected,
    # measured 2026-09-02).  #164a68 measures ΔE 26.4 normal / 26.0 CVD from the
    # fill and 9.24:1 against white, both floors cleared.  Its recorded risk is
    # ΔE 9.4 against HMC Lkup #236292, the darkest step of the same hue: the two
    # are NEVER ADJACENT on a bar (CXL Cross, TOR Insertion and Snp lie between
    # them) and the reader sees a light-blue patch with dark strokes against a
    # solid dark block, not two blocks.  Rejected for the same reason from the
    # other direction: #1a5273 (ΔE 6.5 from HMC Lkup), #22688f (2.0), #1f5a86
    # (2.9); and every hex the whole-circle grid returns that clears all three
    # floors sits at H 266-275 / C >= 0.22, i.e. on top of Dev Data Push.
    "hmc_install": ("HMC Install", "#4c96d1", "\\\\", "white"),
    # GDir UPDATE (D8i, 2026-09-03, user).  The home's memory WRITE after the
    # far holder answers -- the directory bits and, on an M holder, the dirty
    # line with them -- serial, in the bar, on the four Path-3 device bars
    # that write memory (RdShared, RdOwnNoData, WOWrInvF, ItoMWr).  Canon 50
    # (event 11-12, reduce_fwd_hitme.T_DIRUPD), not fitted.  See the module
    # docstring and doc/opened_issues/path3_holder_writeback.md.
    # COLOUR: the structure it names is the in-memory directory, so it takes
    # GDir Lkup's charcoal #55534e (no twelfth hue exists, PLOT_STYLE.md sC4), and
    # the TEXTURE tells the three charcoal buckets apart: GDir Lkup flat,
    # HitMe Lkup "//" in white, Mem Wr "\\" in #8f8c86, GDir Update "x" in
    # the same #8f8c86 (validated for this fill on 2026-09-02: dE 19.8 from
    # the fill, 3.27:1 against white, so the white "50" survives the hatch).
    # A cross, not a third slash: at the legend's 6 pt a back-slash and a
    # forward-slash swatch already sit in this cabinet, and a cross is the
    # one hatch a reader can name without comparing it to its neighbour.
    "gdir_upd":    ("GDir Update", "#55534e", "x", "white"),
    # the CXL crossing takes the DARK warm slot: it is the dominant leg of
    # both device bars, and a dark block is what says so.
    "link":   ("CXL Cross", "#924239", None, "white"),
    # THE HOME'S MEMORY ACCESS, STRIP-ONLY IN THIS FIGURE.  On a forwarded
    # read the access still happens -- speculatively -- but only the directory
    # bits come out of it and none of its time is exposed, so it takes no bar
    # length.  The twin draws the SAME bucket as an in-bar segment, because
    # there the access is what returns the data.  One name, one colour, one
    # legend entry, whichever way it is drawn.
    # NAME (user decision 2026-08-21, renamed from "DRAM Read"): "GDir Lkup" =
    # the GLOBAL directory lookup, the deliberate counterpart of "LDir Lkup" =
    # the LOCAL directory (the CHA tag/SF) lookup.  THE NAME IS HALF RHETORIC
    # AND EVERY CITING SENTENCE MUST SAY SO: the event is the whole home memory
    # service (M2M entry + iMC scheduling + DRAM media read + the directory
    # read), and the DIRECTORY part of it is 0 ns INCREMENTAL -- the two bits
    # ride the same DRAM data/ECC access (event_latency.md §5 row 7-10).  Never
    # write "a global directory lookup costs 67 ns".  Scope: host-DRAM homes
    # only; an HDM line has no host-side in-ECC directory (CXL spec A.3.1).
    "gdir":   ("GDir Lkup", "#55534e", None, "white"),
    # THE HitMe ENTRY LOOKUP.  SAME COLOUR AS THE GDir STRIP IT IS STACKED
    # WITH, AND THAT IS THE POINT -- the two are the same job (get the
    # directory bits for this line) served by two different structures, so
    # they are one colour, and the HATCH is what separates them: HitMe
    # hatched, GDir flat (user 2026-08-31).  Neither is ever summed into the
    # model; both are strips under the two Path-3 bars.
    "hitme":  ("HitMe Lkup", "#55534e", "//", "white"),
}
# hatch ink, where it is not the family's white (matplotlib paints a hatch
# in the EDGE colour, so a bucket listed here draws its patch with this edge
# and no separator, and gets the white 1.2 pt separator back as a second,
# unfilled rectangle on top).  Empty since the third round of 2026-09-02:
# "Dev Data Push" is a flat blue now; the machinery stays for the next hatched
# bucket, and the twin panel's Own uses it.  D8c (2026-09-02) put two buckets
# back in it: the two write-only segments, each a step of the hue of the
# structure it names.  Measured numbers and the rejected candidates are in the
# BUCKET comments above and in log.md / PLOT_STYLE.md §C4.
HATCH_INK = {"mem_wr": "#8f8c86", "hmc_install": "#164a68",
             "gdir_upd": "#8f8c86"}      # D8i: same ink as Mem Wr, same fill
# THE LEGEND IS LAID OUT 3-3-4 BY ROWS (user 2026-09-01: "第三行放4个"), AND
# IT IS TWO LEGEND ARTISTS, NOT ONE (same day, third round: "只缩短第三行
# 图例的间距，第一行第二行不变").  A single matplotlib legend packs
# full-height columns, so a fourth column for RDir Lkup charges its width on
# EVERY row -- that version overlapped the top bar by 0.39 in at 18 pt and
# forced the whole legend down to 14 pt.  Splitting lets row 3 carry its own
# tighter packing while rows 1-2 keep the family packing and the family size:
#   TOP block, ncol=3, 2 rows:   TOR Insertion | GDir Lkup  | UPI Cross
#                                LDir Lkup     | HitMe Lkup | CXL Cross
#   BOTTOM block, ncol=4, 1 row: HMC Lkup | HMC Fill | Snp | RDir Lkup
# Both lists are column-major for their own block.
# RE-CUT 2026-09-02 (second round, "Dev Data Push" named): eleven entries.
# A fifth entry on the tight bottom row overran the top block's width
# ("HMC Lku|HMC Fi|Dev Data Pus|Snp", measured on the p1 render), and the
# 13-character label cannot join a top-block column without widening it past
# the +0.369 in of horizontal daylight the p3 top bar leaves.  So the top
# block grows a THIRD ROW instead, taking the device pair and the snoop --
# its column widths are unchanged, because "HMC Lkup" / "HMC Fill" / "Snp" are
# all narrower than the labels already heading their columns -- and the
# bottom row keeps the two entries that fit: the push, leftmost, and the RDir
# strip.  The last row is therefore where the write-only segment lives, in
# both panels of the float (the twin's last row is "Dev Data Push | Own").
#   TOP block, ncol=3, 3 rows:   TOR Insertion | GDir Lkup  | UPI Cross
#                                LDir Lkup     | HitMe Lkup | CXL Cross
#                                HMC Lkup      | HMC Fill   | Snp
#   BOTTOM block, 1 row:         Dev Data Push | RDir Lkup
# RE-CUT 2026-09-02 (D8c, the three device write opcodes): thirteen entries.
# The bottom block takes the two new write-only segments and goes to ncol=3,
# two rows, so the write-only buckets still all sit together on the last rows:
#   BOTTOM block, ncol=3, 2 rows: Dev Data Push | HMC Install | RDir Lkup
#                                 Mem Wr        |             |
LEGEND_TOP = ["tor", "uncore", "hmc_rd", "gdir", "hitme", "hmc_fill",
              "upi", "link", "snp"]
# D8i (2026-09-03): fourteen entries.  "GDir Update" joins the bottom block,
# which stays ncol=3: matplotlib gives the first divmod(5, 3) = 2 columns two
# entries and the third one, so the rows read
#   BOTTOM block, ncol=3, 2 rows: Dev Data Push | HMC Install | RDir Lkup
#                                 Mem Wr        | GDir Update |
# -- the two charcoal write swatches side by side on the last row, and the
# column widths unchanged ("GDir Update" is as wide as "HMC Install").
LEGEND_BOT = ["push", "mem_wr", "hmc_install", "gdir_upd", "rdir"]

# Buckets taken OUT of the figure entirely (user request 2026-08-13): the core
# pipeline stall (22) and the L1/L2 lookup (3) are the core-side entry cost of a
# load, not coherence-path work.  "Out" means all three of: out of the legend,
# out of the drawn bar, and out of the total — so a bar's measured total (the
# caption's number, no longer drawn) is the measured latency MINUS these
# segments.  build_bars() drops them last, after the model sum, so the residual
# is unchanged by construction (both sides lose the same ns) and the audit
# trail survives in data/path1_segments.csv as dropped_ns / measured_full.
DROPPED = ("frame", "fe")

# ── the RdOwnNoData bar, withdrawn 2026-09-03 (user) ────────────────────────
# "remove rdownnodata bar, write to a doc or log saying rdownnodata is just a
# no data resp rdown (which is also truth)".  RdOwnNoData is the D2H opcode a
# device write with the `owned` hint emits: it is the SAME ownership request
# RdOwn makes, answered without data because the device is about to overwrite
# the whole line.  It is not a fifth mechanism, so the figure draws RdOwn and
# says what the no-data variant is in prose.  The row is untouched in
# data/write_segments.csv and in data/tor_residency.csv, and putting the bar
# back is deleting a name from this tuple.
# Where the prose lives: log.md "RdOwnNoData 是没有数据回程的 RdOwn", the two
# breakdown captions, and doc/opened_issues/device_write_opcodes/README.md.
DROPPED_OPCODES = ("RdOwnNoData",)

# ── the bar the model does not split (user 2026-09-03) ──────────────────────
# "I decide to give up explaining and breakdown the wowrinvf case ... do not
# split it, write a unexplained on the bar."  One undivided block at the
# MEASURED length -- no segments, no strips, no value labels, no residual.
# The fill is BASE, the palette's neutral: it is deliberately none of the nine
# bucket hues, so a reader cannot mistake it for a named event, and it takes
# no legend entry for the same reason.
UNEXPLAINED_OPCODES = ("WOWrInvF",)
UNEXPLAINED_TEXT = "unexplained"
UNEXPLAINED_FILL = BASE

# ── what the y tick's second line says (user 2026-09-03) ────────────────────
# "rdshared->rd rdown -> rdown itomwr -> nc push wowrinvf -> nc".  The keys are
# the D2H opcodes the data files use; the values are what the figure prints.
# An opcode with no entry prints itself, and a host bar keeps R / W.
OPCODE_DISPLAY = {"RdShared": "Rd", "RdOwn": "RdOwn",
                  "ItoMWr": "ItoMWr", "WOWrInvF": "WOWrInvF"}


def load_medians() -> dict[str, float]:
    meas = {}
    for f in ("chart_S_R.csv", "chart_E_R.csv", "chart_M_R.csv"):
        with open(RUN / "chart" / f, newline="") as fh:
            for row in csv.DictReader(fh):
                try:
                    meas[row["corner"]] = float(row["median_ns"])
                except (KeyError, ValueError):
                    continue
    return meas


def build_bars(meas):
    """The two PATH-1 bars: the holder is a core on the HOME socket.

    Derived from the June cacheline_state_lat sweep.  Canon host events are
    event_latency.md §5; the three device values are run-internal
    differentials, and they are asserted against the August freeze the Path-3
    bars come from, so the two halves of the figure cannot drift.
    """
    # canon event values (event_latency.md §5).  The CHA visit is drawn at the
    # uniform host-uncore 22 (user decision 2026-08-12; the canon split gives
    # 23 — the 1 ns goes to the residual).
    t_floor, t_fe, t_llc = 22, 3, 22
    # canon event 21 T_edwn: the snoop round trip to a holder core (the 26-38
    # transport bundle; canonical mid-range sample 38).
    t_edwn = 38

    d_int = meas["S1.CXL_E.CXL_R-nc"]                                    # 120
    # CXL link RT: the no-install external read minus the device endpoint
    # minus the terminal host-uncore visit its path ends in (user decision
    # 2026-08-12; canon event-14 220 folds in an E-holder on-die snoop AND
    # this terminal visit, hence the gap).  Derived on the CLEAN-S nc corner,
    # where no snoop sits in the path; the link itself is state-independent,
    # so the M-holder device bar reuses it.
    link = meas["S1.S1_S.CXL_R-nc"] - d_int - t_llc                      # 168
    # the M-holder bar's install, from ITS OWN family (shared - nc within
    # chart_M_R): 477 - 350 = 127, identical to the S family's — the install
    # does not care what state the line left the holder in.
    install_m = (meas["S1.S1_M.CXL_R-shared"]
                 - meas["S1.S1_M.CXL_R-nc"])                             # 127
    snoop_in_canon = meas["S1.S1_E.CXL_R-nc"] - meas["S1.S1_S.CXL_R-nc"]  # 37

    print("run-internal differentials:")
    print(f"  HMC lookup = {d_int:.0f}   CXL link RT = {link:.0f}   "
          f"HMC fill = {install_m:.0f}")
    # the four this-run witnesses of the canon t_edwn = 38 drawn on all four
    # bars (all holder deltas over the snoop-free clean-S twin)
    print(f"  on-die snoop deltas vs canon {t_edwn}: "
          f"host M−S = {meas['S1.S1_M.S1_R'] - meas['S1.S1_S.S1_R']:.0f}, "
          f"host E−S = {meas['S1.S1_E.S1_R'] - meas['S1.S1_S.S1_R']:.0f}, "
          f"device-path M−S = "
          f"{meas['S1.S1_M.CXL_R-nc'] - meas['S1.S1_S.CXL_R-nc']:.0f}, "
          f"device-path E−S = {snoop_in_canon:.0f}")

    bars = [
        # A sibling core on the SAME socket holds the line dirty, so the home
        # CHA visit resolves to a directory outcome and dispatches a real core
        # snoop: canon t_edwn 38, its own segment.  No UPI, and no second CHA
        # visit -- the home CHA pokes the core itself.
        dict(name="IntraC", kind="R", opcode="R", bar="IntraC R",
             path=1, corner="S1.S1_M.S1_R",
             frame="host TSC",
             segs=[("frame", t_floor), ("fe", t_fe), ("tor", t_llc),
                   ("snp", t_edwn)],
             meas_raw=meas["S1.S1_M.S1_R"]),
        # Same story, requested by the device.
        # NOTE the residual is not circular: the fill cancels within the M
        # family and 120+168+22 = the S-family nc corner, so what this bar
        # actually tests is canon 38 against the device-path on-die M−S delta
        # (40) — see the audit print above.
        # NAMED BY OPCODE since 2026-09-03 (user): a device requester now has
        # two read bars, so "R" names nothing; RdShared is the D2H opcode of
        # the `shared` hint this corner issues.
        dict(name="InterD", kind="R", opcode="RdShared", bar="InterD RdShared",
             path=1, corner="S1.S1_M.CXL_R-shared",
             frame="device clock",
             segs=[("fe", t_fe), ("hmc_rd", d_int), ("link", link),
                   ("tor", t_llc), ("snp", t_edwn),
                   ("hmc_fill", install_m)],
             meas_raw=meas["S1.S1_M.CXL_R-shared"]),
        # THE RdOwn READ BAR (user 2026-09-03: "put rdowned on the plot").
        # The `owned` read hint on a miss issues D2H RdOwn: data comes back
        # and the DCOH installs the line in E (fpga_spec.md s4.5).  SAME
        # RECIPE AS RdShared, no new segment and no fit: the snoop changes
        # class (SnpInv for SnpData) without changing price, the same rule
        # the write bars lean on (events 24 / 21), and event 19 prices the
        # install-in-E envelope at 80 against T_fill 85 -- inside the noise
        # of one 127 segment.  Whatever RdOwn costs over or under RdShared
        # therefore lands in the residual block, where a reader can see it.
        # SHAPE WRITTEN BEFORE DRAWING: Path 1 +1 (the two corners measure
        # the same 477), Path 3 -33 against RdShared's -75 (June 575 vs the
        # August 617: the owning read is ~42 ns cheaper on a far M holder).
        dict(name="InterD", kind="R", opcode="RdOwn", bar="InterD RdOwn",
             path=1, corner="S1.S1_M.CXL_R-owned",
             frame="device clock",
             segs=[("fe", t_fe), ("hmc_rd", d_int), ("link", link),
                   ("tor", t_llc), ("snp", t_edwn),
                   ("hmc_fill", install_m)],
             meas_raw=meas["S1.S1_M.CXL_R-owned"]),
    ]
    for b in bars:
        # DROPPED comes off BOTH sides: the drawn segments and the measured
        # total.  Do it here, before the model sum, so model/meas/resid are all
        # consistent with what the reader sees on the bar.
        b["dropped_ns"] = sum(ns for k, ns in b["segs"] if k in DROPPED)
        b["segs"] = [(k, ns) for k, ns in b["segs"] if k not in DROPPED]
        full = b.pop("meas_raw")
        b["meas_full"] = {"GDir": full}
        b["meas"] = {"GDir": full - b["dropped_ns"]}
        b["model"] = sum(ns for _, ns in b["segs"])
        b["resid"] = {"GDir": b["model"] - b["meas"]["GDir"]}
        # ONE MEASUREMENT, NOT TWO.  A HitMe entry is allocated by a forward
        # from the FAR socket (hitme_remote_m_oracle README §3b); these corners
        # have none, so there is no second regime to measure and no strip to
        # draw.  The single total is carried in the GDir column, which is not a
        # placeholder -- the directory on these bars really does come from
        # memory, so that IS the GDir regime.
        b["strips"] = False
    return bars, dict(hmc_rd=d_int, link=link, hmc_fill=install_m)


def load_fwd_bars(derived):
    """The two PATH-3 bars, from the reducer's frozen data/fwd_segments.csv;
    nothing is re-derived here (the reducer is the single bookkeeping; see
    extract_fwd_data.py and reduce_fwd_hitme.py).

    ONE BAR PER REQUESTER (user 2026-08-31: "合并 InterC 和 InterC/D 的两个
    bar").  The frozen CSV still carries the four rows the run produced --
    {InterC, InterC/D} x {GDir, HitMe} -- but the GDir and HitMe variants of
    one requester draw IDENTICAL series segments and an identical model total
    (both asserted below), because the whole GDir/HitMe difference is off the
    serial path.  Two bars therefore said the same thing twice, and a reader
    comparing them saw four lengths where the run has two.  The contrast now
    lives where it belongs: in the two PARALLEL strips under each bar.

    THE TWO MEASURED TOTALS ARE NOT MERGED.  They are two separate
    measurements (host 126 vs 127 ns, device 614 vs 612 ns), they are never
    averaged, and they stay side by side in the audit table, in
    data/path1_segments.csv and in the caption.  What the bar drops is the
    duplicated MODEL, not the measurement.
    """
    raw = {}
    with open(FWD, newline="") as fh:
        for r in csv.DictReader(fh):
            b = raw.setdefault(r["bar"], dict(corner=r["corner"],
                    frame=FRAME[r["corner"]], segs=[], par=[],
                    model=float(r["model"]), meas=float(r["measured"]),
                    resid=float(r["residual"]),
                    dropped_ns=float(r["dropped_ns"]),
                    meas_full=float(r["measured_full"])))
            (b["par"] if r["parallel"] == "1" else b["segs"]).append(
                (r["bucket"], float(r["ns"])))
    bars = []
    for name in ("InterC", "InterC/D"):
        g, h = raw[name + " GDir"], raw[name + " HitMe"]
        # The merge is only legal while the two regimes really do draw the same
        # serial path.  Assert it rather than assume it: if a future re-freeze
        # gives one regime a segment the other lacks, this file must go back to
        # four bars, and a silent average would be the worst possible outcome.
        assert g["segs"] == h["segs"], (
            f"{name}: GDir and HitMe no longer draw the same series segments "
            f"({g['segs']} vs {h['segs']}) -- they cannot share a bar")
        assert g["model"] == h["model"], (
            f"{name}: model totals differ ({g['model']} vs {h['model']})")
        assert [k for k, _ in g["par"]] == ["gdir"] and not h["par"], (
            f"{name}: expected one parallel row (gdir) on the GDir variant and "
            f"none on the HitMe variant, got {g['par']} / {h['par']}")
        # the device bar is named by its opcode (2026-09-03, see build_bars)
        op = "RdShared" if name == "InterC/D" else "R"
        bars.append(dict(name=name, kind="R", opcode=op, bar=f"{name} {op}",
                         path=3, corner=g["corner"],
                         frame=g["frame"], segs=g["segs"], model=g["model"],
                         strips=True,
                         # the reducer's parallel row, bucket "gdir": the
                         # home's memory access, drawn as the flat strip.
                         gdir_ns=g["par"][0][1], dropped_ns=g["dropped_ns"],
                         meas={"GDir": g["meas"], "HitMe": h["meas"]},
                         resid={"GDir": g["resid"], "HitMe": h["resid"]},
                         meas_full={"GDir": g["meas_full"],
                                    "HitMe": h["meas_full"]}))
    # THE TWO RUNS MUST AGREE ON EVERY SEGMENT THEY SHARE.  The three device
    # values are derived from the June sweep for the Path-1 bars and read from
    # the August freeze for the Path-3 ones; drawing two different numbers
    # under one name in one figure would be the worst kind of silent error.
    aug = dict(bars[1]["segs"])
    for bucket, want in derived.items():
        assert aug[bucket] == want, (
            f"the June sweep and the August fwd_hitme_breakdown run disagree "
            f"on {bucket}: {want} (Path 1) vs {aug[bucket]} (Path 3)")
    return bars


def label(b):
    """The bar's name as the figure, the CSV and the audit table all spell it.

    `name` is the requester ("IntraC"); `kind` is the direction ("R" / "W").
    They were one field until 2026-09-02, when the write bars arrived and the
    y tick label had to break the two apart onto two lines.  Since D8c the
    same day a device write bar's second half is the OPCODE, not "W" -- three
    bars per path share one requester and only the opcode tells them apart --
    so the name is carried explicitly in `bar` and this returns it.
    """
    return b["bar"]


def load_write_bars(derived):
    """The eight WRITE bars, from the frozen data/write_segments.csv.

    D8c (2026-09-02): one host write bar and THREE device write bars per path,
    one per D2H write opcode (ItoMWr / WOWrInvF / RdOwnNoData).  The bars are
    read in the CSV's own order and nothing is hard-coded here, so adding or
    dropping an opcode is a re-freeze, not an edit to this file.

    Nothing is re-derived here: extract_write_data.py owns the model recipe,
    the Dev Data Push canon (56, anchored on InterD W) and the height
    convention (host 25 / device 3, the read bars'), and this function only
    reads what it wrote.  The two device values it froze are the SAME
    run-internal differentials build_bars() derives for the read bars, and that
    is asserted rather than assumed -- one figure must not draw two different
    numbers under one name.

    A write bar hangs the LDir strip like every other bar, and a WOWrInvF
    bar additionally the Mem Wr strip (D8d, the CSV's parallel = 1 row); the
    GDir / HitMe / RDir strips are the Path-3 READ bars' (work order F1).  It
    carries no HitMe column either, so `meas` has one key, like a Path-1 read
    bar.
    """
    raw, order = {}, []
    with open(WRT, newline="") as fh:
        for r in csv.DictReader(fh):
            if r["opcode"] in DROPPED_OPCODES:   # see DROPPED_OPCODES
                continue
            if r["bar"] not in raw:
                order.append(r["bar"])
                raw[r["bar"]] = dict(
                    requester=r["requester"], opcode=r["opcode"],
                    path=int(r["path"]), corner=r["corner"], frame=r["frame"],
                    segs=[], par=[], model=float(r["model"]),
                    meas=float(r["measured"]),
                    resid=float(r["residual"]), dropped_ns=float(r["dropped_ns"]),
                    meas_full=float(r["measured_full"]))
            # parallel = 1 is a STRIP (D8d: the Mem Wr strip under a WOWrInvF
            # bar); it hangs under the bar and never sums into the model.
            (raw[r["bar"]]["par"] if r["parallel"] == "1"
             else raw[r["bar"]]["segs"]).append((r["bucket"], float(r["ns"])))
    bars = []
    for name in order:
        b = raw[name]
        assert abs(sum(ns for _, ns in b["segs"]) - b["model"]) < 1e-9, (
            f"{name}: the frozen segments do not sum to the frozen model")
        d = dict(b["segs"])
        for bucket, want in derived.items():
            if bucket in d:
                assert d[bucket] == want, (
                    f"{name}: the frozen write bar and the June read bars "
                    f"disagree on {bucket}: {want} vs {d[bucket]}")
        bars.append(dict(name=b["requester"], kind="W", opcode=b["opcode"],
                         bar=name, path=b["path"],
                         corner=b["corner"], frame=b["frame"], segs=b["segs"],
                         par=b["par"], model=b["model"], strips=False,
                         dropped_ns=b["dropped_ns"],
                         meas={"GDir": b["meas"]}, resid={"GDir": b["resid"]},
                         meas_full={"GDir": b["meas_full"]}))
    return bars


# ── round trips drawn as two one-way legs (user 2026-09-03) ─────────────────
# "Split upi and cxl cross into half.  Current upi and cxl cross are rtt, make
# it a single trip."  CXL Cross 168 and UPI Cross 64 are ROUND TRIPS (the
# derivation and the canon are untouched: 168 is still the S-family
# differential, 64 still event 13), but a bar reads as a timeline, and on a
# timeline the request goes out BEFORE the far side works and the answer
# comes back AFTER.  So every round-trip bucket is drawn as two legs of half
# its value -- 84 + 84, 32 + 32 -- one before the work it brackets and one
# after, and the legend keeps the one name.  The user's own examples:
#   Path 1 InterD RdShared     120 84 22 38 84 127
#   Path 3 InterC/D RdShared   120 84 22 32 38 32 84 127
# The model total, the residual and the CSV's measured columns do not move;
# what the CSV gains is two rows per trip instead of one.
#
# THE RULE, generic so a re-freeze cannot silently mis-place a leg: walking
# the bar left to right, a round-trip bucket emits its outbound leg at once
# and owes its return leg; the owed legs are paid back, innermost first, at
# the first DEVICE-TAIL bucket (the device's own work after the host's
# answer: fill, install, push, the exposed memory write), at a SECOND link
# trip (WOWrInvF's data-and-ExtCmp round on Path 1), or at the end of the
# bar.  Host-side buckets (tor, snp, gdir, own, the nested UPI) sit between
# the legs.  Applied ONCE, at the end of all_bars(), after every assert that
# compares a bar's segments with the frozen or derived round-trip values.
ROUND_TRIPS = ("link", "upi")
DEVICE_TAIL = ("hmc_fill", "hmc_install", "push", "mem_wr")
# D8i: a HOME-SIDE bucket that happens AFTER the snoop's answer has come back
# over UPI but BEFORE the home answers the device.  It pays back every owed
# leg nested INSIDE the outermost link trip (i.e. the UPI return leg) and
# leaves the link's own return leg owed, so the bar reads
#   120 84 22 32 38 32 50 84 127   (Path 3 InterC/D RdShared)
# -- the update between the two return legs, where it happens.
HOME_AFTER_SNOOP = ("gdir_upd",)


def split_round_trips(segs):
    out, owed = [], []
    for k, ns in segs:
        if k in DEVICE_TAIL or (k == "link" and owed):
            while owed:
                out.append(owed.pop())
        if k in HOME_AFTER_SNOOP:
            while owed and owed[-1][0] != "link":
                out.append(owed.pop())
        if k in ROUND_TRIPS:
            out.append((k, ns / 2.0))
            owed.append((k, ns / 2.0))
        else:
            out.append((k, ns))
    while owed:
        out.append(owed.pop())
    assert abs(sum(n for _, n in out) - sum(n for _, n in segs)) < 1e-9
    return out


def all_bars(paths=(1, 3)):
    """The bars, in drawing order (first is drawn on top).

    ORDER: grouped by WHERE THE HOLDER IS, host before device inside each
    group, and inside each requester the READ bar sits directly above its WRITE
    bar (work order F1: "each path's read bar and write bar are adjacent").
    The figure's contrast is the pair of GROUPS, so the groups are what the eye
    should see first; a dashed rule is drawn in the gap between them (see
    draw()).  Interleaving them by requester would put host-against-device on
    the near pair -- the comparison this panel is not about.

    paths   which halves to return.  (1, 3) is the combined figure; (1,) and
            (3,) are the per-path renders the author may use instead (work
            order rule 9 -- splitting is a layout decision, not a data one).
    """
    meas = load_medians()
    p1, derived = build_bars(meas)
    p3 = load_fwd_bars(derived)
    # THE PATH-3 RdOwn BAR (user 2026-09-03), from the June sweep -- the
    # August run this half's read bars come from has no owned-hint cell.  It
    # draws the Path-3 RdShared bar's segments (same recipe, see build_bars)
    # MINUS THE GDir UPDATE (D8i): an owning read writes nothing to memory --
    # the dirty line is forwarded to the device and the directory is left as
    # it was (home-CHA iMC writes 0.25 == the E twin's 0.25 on the June-20
    # calibrated bucket; dir_update_ha 0.00; cross-socket minus same-socket
    # twin -2 ns where RdShared pays +44) -- so it keeps the model RdShared had
    # before the update, 539.  It carries ONE measurement, so like the write
    # bars it hangs only the LDir strip: the GDir / HitMe / RDir strips mark
    # the two regimes the August run measured, and this corner was measured
    # in neither.
    rs = next(b for b in p3 if b["bar"] == "InterC/D RdShared")
    dropped = 3          # the device bars' drop, as on every device bar here
    full = meas["S1.S0_M.CXL_R-owned"]
    own_segs = [s for s in rs["segs"] if s[0] != "gdir_upd"]
    assert len(own_segs) == len(rs["segs"]) - 1, (
        "the Path-3 RdShared bar no longer carries exactly one GDir Update "
        f"({rs['segs']}); the RdOwn recipe is defined off it")
    own_model = sum(ns for _, ns in own_segs)
    p3.append(dict(name="InterC/D", kind="R", opcode="RdOwn",
                   bar="InterC/D RdOwn", path=3, corner="S1.S0_M.CXL_R-owned",
                   frame="device clock", segs=own_segs,
                   model=own_model, strips=False, dropped_ns=dropped,
                   meas={"GDir": full - dropped},
                   resid={"GDir": own_model - (full - dropped)},
                   meas_full={"GDir": full}))
    order = p1 + p3 + load_write_bars(derived)
    key = {("IntraC", 1): 0, ("InterD", 1): 1,
           ("InterC", 3): 2, ("InterC/D", 3): 3}
    # THE ORDER INSIDE ONE REQUESTER (user 2026-09-03): the two read bars
    # first, RdShared over RdOwn, then the write bars, and WOWrInvF LAST --
    # "move it down to the bottom" -- because it is the one bar this figure
    # does not split and it should not sit between two bars that are split.
    # A host requester keeps R over W.  (Earlier orders: D8c ItoMWr /
    # WOWrInvF / RdOwnNoData, then RdOwnNoData / WOWrInvF / ItoMWr; both
    # withdrawn with the RdOwnNoData bar.)
    OPCODE_RANK = {"R": 0, "RdShared": 0, "RdOwn": 1,
                   "W": 2, "ItoMWr": 3, "WOWrInvF": 4}
    order.sort(key=lambda b: (b["path"], key[(b["name"], b["path"])],
                              OPCODE_RANK[b["opcode"]]))
    for b in order:
        b["segs"] = split_round_trips(b["segs"])      # see split_round_trips
    return [b for b in order if b["path"] in paths]


# ── the single-column plot box (perf_plot_drawing.md Global Context) ─────────
# One physical box for every paper figure: 6.6 × 3.55 in landscape, included
# at \columnwidth (≈3.5 in) → ~0.53 print scale, so design fonts 9.5–13.5 pt
# print at ~5–7 pt. Labels live above the bars and the legend below the axes —
# a left label column or a right legend would not survive single-column width.
FIG_W = FIG_W_DESIGN
PLOT_H = FIG_H_PAIR
# THE PAPER RENDERS' HEIGHT IS DERIVED FROM THE FLOAT (2026-09-04, author: "把
# breakdown 用更高的画布重画，不要拉伸").  ../caption.tex (the layout in
# ../../path_fig_layout.png) sets this panel in the right column, beside the
# scenario sketch stacked over the saturation panel, and cuts it to their
# height, \pathImgC = ht+dp of the sketch subfigure + a 4 pt gap + the
# saturation picture (63.52 pt).  MEASURED in that float with pdflatex
# (\typeout of the lengths, 2026-09-04): Path 1: 109.65 pt, Path 3: 97.96 pt at 118.10 pt of
# width (0.49\linewidth).  The WIDTH stays 6.6 in, so the include scale
# (0.2476) and every printed type size are what they were; only the aspect
# changes, so that \includegraphics[height=\pathImgC,keepaspectratio] is a
# no-op instead of a stretch:  H_in = imgC_pt * 475.2 / 118.10 / 72.
# The SKETCH drives it (its aspect sets the (a) box): redraw the sketch and
# re-measure both numbers, then PAPER_ROW_IN below.
PAPER_H_IN = {1: 6.128, 3: 5.475}
# THE ROW PITCH, and the only thing that decides the combined render's height.
# MEASURED, not chosen: it is what the frozen 6.6 x 3.55 in four-bar canvas
# produced (the geometry report prints it on every render, and the assert at
# the end of draw() re-checks it).  With eight bars the canvas grows by four of
# these and NOTHING ELSE CHANGES -- same width, so the same LaTeX include
# scale; same row pitch, so the same bar thickness, the same strip stack and
# the same headroom for the legend.  That is the property PLOT_STYLE.md s1b
# protects, and it is why growing the HEIGHT is not the forbidden "resize the
# canvas to fix a layout".
ROW_IN = 0.572
# THE PAPER RENDERS' PITCH IS DERIVED, NOT CHOSEN (2026-09-03, the frozen
# canvas).  With the height fixed the pitch is whatever the bar count leaves,
# so it is MEASURED per count and asserted -- a margin edit that moved one of
# these would otherwise print the twin's bars at a different thickness than
# this figure's, which is the drift ROW_IN used to catch.  Both breakdown
# scripts carry the same table and both draw six bars per paper render.
ROW_PITCH_IN = {4: 0.572, 6: 0.401, 7: 0.349}   # 7: measured 2026-09-03 (RdOwn bar)
ROW_TOL_IN = 0.012      # the two-pass margin solve lands within this
# THE PAPER RENDERS' PITCH, per path, on the float-derived canvas (PAPER_H_IN).
# MEASURED on the first render of each height and asserted, like ROW_PITCH_IN
# was for the frozen pair height (that table is now the combined preview's
# history only).  Empty = measuring; fill it from the geometry line.
# RE-MEASURED 2026-09-08 with the one-size type rule: the legend band is
# back-solved from the cabinet's own height now (see draw()), so the row
# pitch a frozen canvas leaves is smaller than it was at the retired
# 12 pt legend -- 0.786 / 0.688 in before.
# RE-MEASURED AGAIN 2026-09-08, SECOND ROUND (the y-label GROUPING repair).
# The first round's 0.723 / 0.569 in were the pitch a 0.20 in top margin, a 0.06 in
# legend clearance and a 0.17-row axis floor left over; all three are canvas
# INSIDE the frozen box, all three were charged to the row, and the pitch they
# cost is what flipped the two-line y tick labels' intra/inter gap ratio (see
# Y_LABEL_LS).  Bought back and re-measured off the geometry line, unchanged
# canvas.
PAPER_ROW_IN = {1: 0.772, 3: 0.616}
# 0.58 rows, taken over from the twin on 2026-09-01 with the Path-3 bars.  The
# constant that matters is the value label's box: 0.260 in tall whatever the
# segment's width, so a bar thinner than ~0.30 in has no white left around its
# own numbers.  This figure drew 0.70 while every bar hung ONE strip; the
# Path-3 bars hang THREE (LDir + HitMe + GDir), and the strip-stack assert
# below needs 3 x (GAP + H) + 0.10 rows of white inside the 1 - BAR_H gap.
# 0.62 leaves 0.28 rows for a 0.31-row stack; 0.58 leaves 0.32.  The bar still
# prints ~0.35 in, above the 0.26 in value-label box.
BAR_H = 0.58

# ── type sizes (design canvas, i.e. before the ~0.53 include scale) ──────────
# Every drawn size lives here, so the next "make it all N pt bigger" is one
# edit and stays auditable.
# NOTE these are this figure's DESIGN-canvas sizes, deliberately not the
# print-size FS_* constants in paperstyle.py — see the conversion note in
# PLOT_STYLE.md §10.
# 19 (FS_D_INPLOT) -> 13 on 2026-09-03, with the frozen canvas.  Six bars in
# 3.55 in give a 0.233 in bar, and the value label's box is 0.260 in tall at
# 19 pt -- the digits were taller than the bar they sit in.  13 pt puts the box
# at 0.178 in, leaving 0.055 in of white, and prints at 6.6 pt: the family's
# in-plot size (PLOT_STYLE.md), where 19 printed at 9.6 and was the outlier.
# It also makes the figure MORE honest.  Every label-bound segment is drawn at
# the widest digit box, so shrinking the digits shrinks that floor: measured on
# --path 1, the common minimum falls 66 -> 57 -> 51 -> 48 ns at 19 / 16 / 14 /
# 13 pt, i.e. at 13 only the 22 and the 38 are still inflated, where at 19 the
# 50 and the 56 were inflated too.
# 13.0 -> 12.5 on 2026-09-03 (the end labels), MEASURED on --path 4 of the
# twin pair, the binding render: with X_MAX 900 the five label-bound segments
# of InterC W (22 / 32 / 22 / 18 / 32, each drawn at the digit floor) put the
# bar's end 0.042 in under the legend.  The digit floor scales with the type,
# so each half point takes ~2 ns off each of the five: 12.5 left -0.015 in,
# 12.0 clears it.  12.0 prints at 6.06 pt, over the 6.0 floor with nothing to
# spare, the legend's own size.  Same value on both panels of the float.
# 12.0 -> FS_D_INPLOT (19.0) on 2026-09-08, the ONE-SIZE rule
# (PLOT_STYLE.md s2): a value printed inside a bar segment is an
# in-plot LABEL, so it takes the family's in-plot constant and no
# longer a number of this figure's own.  Everything the paragraphs
# above measured (the 13 -> 12.5 -> 12.0 walk) was a search for a size
# under the family's, which the rule no longer allows -- what pays for
# the bigger digits now is the x LIMIT (X_MAX, legal move 4).
TS_SEG = FS_D_INPLOT   # value inside a segment
# THE END LABEL (user 2026-09-03: "labeled the residual number and the
# measured total latency besides the bar"): "<measured> (<measured - model>)"
# right of the measured tick, in the segment digits' size.  History: a bold
# measured total sat at the bar end until 2026-08-19, when it was removed on
# request and the x limit came in from 700 to 620; it is back, with the
# unexplained part beside it, and the x limit is measured for it below.
TS_END = TS_SEG
# 6.0 -> 4.0 (2026-09-03, measured): at 6.0 the Path-3 InterC R label sat
# 0.005 in under the legend and was dropped; 4.0 (~0.02 in of daylight from
# the tick, 1.3 pt printed) keeps it on the figure.
END_PAD_NS = 4.0       # daylight between the tick (or the block) and the label

# THE TOR RESIDENCY IN THE END LABEL (user 2026-09-03: "write tor residency
# besides the bar. I need that data").  The bracket after the measured
# pair is the request's OWN TOR residency: Little's law, TOR occupancy / TOR
# inserts / the pinned 2.3 GHz uncore clock -- the MEAN lifetime of the entries
# of ONE class inserted at ONE CHA during the window, an average over the
# window's entries, not the median of the probe's ops, and never the number a
# single op saw.
#
# ONE RUN, ONE CHA, ONE PINNED UNCORE, EVERY BAR (2026-09-03).  Until this
# date thirteen of the twenty-eight bars carried a bracket and they came from
# FIVE different runs with different CHAs, rep counts, uncore states and event
# classes; fifteen carried none, because the passes then in the tool could not
# see those requests. `log/breakdown_tor_residency/<run>` measures all
# twenty-eight in one campaign on the pinned CHA 15 at a pinned 2.3 GHz, so a
# bar-to-bar difference is now a controlled comparison instead of an
# assumption.  Three CHA passes were added to close the gaps (ds section 4.2):
# PASS_Q (every iA request, not just a demand-read MISS -- which is why a
# Path-1 read, an SF hit, had no residency before), PASS_P (RRQ at any opcode,
# so a far home's entry is visible for a write as well as a read) and PASS_R
# (the holder socket's incoming snoop).
#
# The numbers are NOT typed here: freeze_tor_residency.py writes
# data/tor_residency.csv from the run's summary.csv and this reads it, so the
# two figures of the pair cannot drift apart and a re-run is one command.
# THE RESIDENCY IS NOT A SEGMENT OF THE BAR.  A TOR entry can outlive the
# requester (a Path-3 read's entry runs ~50 ns past its own median, the
# holder's posted write-back) or close before the data lands (FastGO).  It is
# an independent observation printed beside the bar, never added into the
# model and never used to revise a canon segment.
TOR_RES_CSV = HERE / "data/tor_residency.csv"


def _load_tor_res(path):
    """{bar: ((ns, ...), 'class @ CHA')} -- the halves the figure may draw.

    A half is drawn when the INSTRUMENT gates pass: inserts ~1 per op, the
    uncore pinned and restored, the CHA and bucket verified, and (Path 4) the
    pair nested.  Two halves are deliberately withheld and print as an en dash:
    a Path-4 DEVICE bar's home half, because a device cell has no IDLE arm and
    its RRQ column carries ambient traffic (the value is in the CSV), and any
    bar whose class did not fire.  `quotable_*` in the CSV is the stricter ds
    verdict, which also asks this run to reproduce the bar's own measured
    total; the four host WRITE bars fail only that -- their totals are the
    2026-06 sweep's and this run is prefetch-off on a different op core -- so
    they keep the bracket and the caption carries the mismatch.
    """
    out, run = {}, ""
    if not path.exists():
        return out, run
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            far = r["class_home"] != ""
            req = float(r["R_req_ns"]) if r["instrument_ok_req"] == "1" else None
            home = float(r["R_home_ns"]) if r["instrument_ok_home"] == "1" else None
            if req is None and not far:
                continue
            vals = (req, home) if far else (req,)
            # the REQUESTER's own socket, which on Path 4 is not the line's
            # home: the request opens an entry at S1's CHA 15 and a second one
            # at the far home's CHA 15 on S0.
            where = f'{r["class_req"]} @{r["socket_req"]}{r["cha"]}'
            if far:
                where += f' | {r["class_home"]} @{r["socket_home"]}{r["cha"]}'
            out[r["bar"]] = (vals, where)
    prov = path.parent / "provenance_tor.json"
    if prov.exists():
        run = json.loads(prov.read_text()).get("run_dir", "")
    return out, run


TOR_RES, TOR_RES_RUN = _load_tor_res(TOR_RES_CSV)


def tor_res_text(bar):
    """' [65]' / ' [165/100]' (requester/home) / '' when unmeasured; a missing
    half prints as an en dash.  BRACKETS, NOT "TOR": the word cost 0.2 in and
    put the Path-2 IntraC label 0.121 in under the legend (measured); the
    caption defines the bracket."""
    if bar not in TOR_RES:
        return ""
    vals = TOR_RES[bar][0]
    return " [" + "/".join("\u2013" if v is None else f"{v:.0f}" for v in vals) + "]"

def _tor_res_cols(bar):
    """(requester_ns, home_ns) as RAW floats for the frozen CSV -- the rendered
    tor_res_ns column rounds and packs a pair into one string, which is fine to
    read but not to compute on.  Empty where the half is not drawn."""
    if bar not in TOR_RES:
        return ("", "")
    v = TOR_RES[bar][0]
    fmt = lambda x: "" if x is None else f"{x:.1f}"
    return (fmt(v[0]), fmt(v[1]) if len(v) > 1 else "")

TS_X_TICK = FS_D_TICK      # x tick labels
# 20.0 -> 14.0 on 2026-09-02 (D8c), MEASURED.  The y block's second line is the
# OPCODE now, and "RdOwnNoData" is 11 characters against the 8 of the widest
# first line ("InterC/D"), so at 20.0 the block grew from 1.196 in to 2.032 in
# and took 0.836 in out of the plot box -- the legend, which is fixed in points,
# then covered 87 % of it and ran into the top bar on every render (--path 3,
# the binding one: +0.369 in of horizontal daylight before, -0.445 after).
# TS_LEGEND cannot buy that back: 12.0, one step off the 6.0 pt printed floor,
# still left -0.042 in.  The y block is the thing that grew, so the y block is
# what pays.  Measured on --path 3: 20.0 -0.445 in / 17.0 -0.165 / 16.0 -0.072 /
# 15.0 +0.017 / 14.5 +0.067 / 14.0 +0.128.  14.0 is taken and not 15.0 because
# the TWIN runs the same sizes and its binding render is tighter, the same
# reason TS_LEGEND is 13.5 and not 14.0.  14.0 prints at 7.07 pt -- the family's
# own tick size (PLOT_STYLE.md: 7.0 pt), over the 6.0 pt floor, and the left
# margin still ends 0.25 in wider than before, which is what the longer names
# genuinely cost.
# 14.0 -> FS_D_TICK (20.0) on 2026-09-08: a y tick label is a TICK, and
# every tick on this canvas is 20.0 (PLOT_STYLE.md s2).  The measured
# walk above is what the rule retires; the plot width it costs is
# bought back with X_MAX and HEADROOM, both axis limits.
TS_Y_TICK = FS_D_TICK      # y tick labels (the topology names + the opcode)
TS_AXIS = FS_D_X_AXIS      # x axis title
# 13.5, not the family's FS_D_LEGEND = 22: this figure carries TEN legend
# entries since 2026-09-01 and the cabinet has to clear the InterD bar.  The
# twin runs the same size, so the pair's legends print alike.
# 18 -> 13.5 on 2026-09-02, MEASURED, when the write bars arrived.  The y tick
# block grew from "Inter" to "InterC/D" (see the wrap note in draw()) and so
# pushed the left spine 0.51 in right; the short bars moved with it and the
# 18 pt cabinet ran into the top bar (the "legend vs" report caught it).
# Type size is lever 1 in PLOT_STYLE.md's list and the only one big enough:
# legend packing returns ~0.09 in, and widening the x limit would have broken
# the x axis this pair shares with the twin.
# The binding render is --path 3, whose top bar (InterC R, 188 drawn ns) is the
# longest bar any legend has to clear: 15.0 leaves it -0.039 in, 14.5 +0.087,
# 14.0 +0.237.  13.5 is taken, not 14.0: the TWIN's own binding render is
# tighter still (+0.037 in at 14.0), and the two panels' legends must print at
# one size.  13.5 prints at 6.8 pt, over the 6.0 pt floor.
# 13.5 -> 12.0 on 2026-09-02 (D8c), MEASURED, and the same value on both
# panels of the float.  The legend gained the two write-only segments (twelve
# entries here, thirteen on the twin), so its 3-column block grew a row while
# the plot box was ALSO 0.836 in narrower (see TS_Y_TICK); the cabinet then
# covered the top bar.  Legend packing is already at this figure's tight
# values (handlelength 0.42, columnspacing 0.10, handletextpad 0.10) and had
# nothing left to give, and ncol cannot help: 4 columns are 40 % wider, which
# is the direction that hurts, and 2 columns are 6 rows tall and would have to
# clear the second bar as well.  So type size is the lever, as it was on
# 2026-09-02's first round.  MEASURED on --path 4, this figure's binding
# render (top bar InterC R, 268 drawn ns): 13.5 -0.291 in of horizontal
# daylight / 13.0 -0.163 / 12.5 -0.021 / 12.0 +0.111.  12.0 prints at 6.05 pt,
# over the 6.0 pt floor with nothing to spare -- the next entry this legend
# gains has to come out of the entry list, not the type size.
# 12.0 -> FS_D_LEGEND (20.0) on 2026-09-08.  The legend is furniture and
# takes the one size the ticks and the axis title take; a legend may no
# longer size itself out of the family (PLOT_STYLE.md s2, s5b).  Every
# measured number above belongs to the retired ceiling.  What pays for
# it: the legend is now ONE block of ncol=2 hung under a HEADROOM that
# grew with it -- see the legend block and HEADROOM in draw().
TS_LEGEND = FS_D_LEGEND
# The two group names beside the dashed rule.  Same size as the value labels
# inside the segments: they are in-plot text, not furniture, and the figure
# should not carry three in-plot sizes.
TS_GROUP = FS_D_INPLOT
TS_TITLE = 24      # annotated render only
TS_FOOT = 24

# y tick labels: two lines, horizontal (user request 2026-08-14; they used to
# be ONE line rotated 55 deg, which existed to keep the left margin narrow).
# Breaking the name is the same play: the block costs only the widest LINE
# ("Inter" 2.04 em, TextPath-measured on Inter), and it no longer costs the
# rotation's perpendicular-strip clearance.  ONE LINE was re-checked when the
# hyphen came out on 2026-08-25 and rejected: "InterC/D" measures 3.81 em =
# 1.059 in at 20 pt against the two-line block's 0.565 in.  The block must fit
# the row pitch - the fit report at the end of draw() measures the ink against
# the pitch and prints the clearance on every render.
Y_LABEL_LS = 0.94
# 1.0 -> 0.94 on 2026-09-08.  THE DEFECT WAS GROUPING, NOT FIT.  With
# TS_Y_TICK at the one size (FS_D_TICK 20) each two-line block grew 1.43x
# while the back-solved legend band cut the row pitch, so the white INSIDE a
# name became LARGER than the white BETWEEN two names: on --path 4 the
# baseline hop was 18.62 pt against a 16.70 pt inter-label hop, i.e. seven
# names reading as one fourteen-line column with nothing overlapping.
# Linespacing is the label's own placement, not its size (PLOT_STYLE.md s1b
# move 2), so it is the lever that pulls the two lines of one name together
# without touching the 20 pt type.
# THE FLOOR IS MEASURED, on the real font: "InterC/D" is the only line with a
# descender ("/" reaches -0.1094 em, TextPath on Inter), so the tightest pair
# in the set is "InterC/D" over "Rd" and its ink gap is hop - 0.1094 em -
# 0.7275 em = hop - 0.837 em.  At 0.94 the RENDER measures 0.0124 in on the
# design canvas; at 0.90 the same pair closes to ~0.4 pt and reads as
# touching, which is why the walk stopped here.  Both numbers are gated by
# INTRA_FLOOR_IN and the grouping report in draw().
# The twin carries the same value -- the pair's two label columns are read
# side by side.
#
# The gate, in inches on the design canvas.  GROUP_RATIO is the proximity
# rule: the smallest gap BETWEEN two names must beat the largest gap INSIDE
# one name by this factor, or the column stops reading as names.  Measured at
# HEAD (14 pt ticks, 0.606 in pitch) the same 300 dpi ink measurement gave
# ~6.8 (within 5-12 px, between 82-92 px); the one-size conversion took it to
# 0.35 on --path 4 and 0.65 on the twin's combined preview, which is the
# regression this repairs.  1.5 is the gate, not the target.
GROUP_RATIO = 1.5
INTRA_FLOOR_IN = 0.010     # no-touch floor for the two lines of one name

# EVERY segment is drawn at a label-fit MINIMUM width (generalised 2026-08-25;
# LDir-only since 2026-08-14).  A segment narrower than its own value label
# used to push that label above the bar; the minimum keeps it inside.  draw()
# measures each distinct label on the SETTLED axes and widens its segment to
# ceil(w + 2*SEG_PAD_NS).
#
# Rendering rule ONLY - the model, the residual and the CSV's ns column keep
# the true value; the CSV's drawn_ns carries the rendered width.  The number
# printed inside the segment is always the true one.
#
# SEG_PAD_NS 2.0 -> 5.0 (user 2026-08-25: the green LDir and the gold UPI
# "略显局促").  THE PAD CANNOT GO MUCH ABOVE THIS, and the reason is the data,
# not the canvas: "22" and "64" have almost the same ink width (46.4 vs 48.6),
# so a pad big enough to widen the 64 segment (needs > 7.7) drives both to the
# same drawn width and a reader can no longer see that one leg is three times
# the other.  At 5.0 the two still read 57 against 64.
SEG_PAD_NS = 5.0      # label ink must clear the segment edges by this much
# The x limit, in axis ns.  820 from 2026-08-20 to 2026-09-03; 900 since the
# end labels (measured: see the set_xlim comment in draw()).  Ticks to 800.
# 900 -> 1025 the same day, when the TOR residency joined the label: the
# rightmost ink sat at 848 (--path 3) with the shorter label.  Ticks to 1000;
# the 25 ns past the last tick is the 20-of-800 rule scaled, what keeps the
# "1000" label's right half on the canvas.
# 1025 -> 1040: "1000" is one digit wider than "800", and at 1025 its right
# half left the canvas by 4.3 px (ink_overflow); measured, 1040 clears it.
# 1040 -> 1100 on 2026-09-03, MEASURED, when --pmon-idle matched made the
# Path-4 DEVICE bars' far-home half quotable and the bracket went from
# "[164/--]" to "[164/103]": the rightmost end-label ink landed at 1043 axis ns
# of 1040 and the right-spine assertion fired.  The label's width is fixed in
# points, so it covers MORE axis ns as the limit grows -- rightmost is
# 710 + 1.84 in of label, i.e. 710 + 0.320 * X_MAX, which needs X_MAX >= 1045.
# 1100 leaves ~38 ns (0.21 in) of margin and keeps the last tick at 1000.
# The twin carries the SAME value: the two scripts' panels are read side by
# side and a reader must not have to check two x axes.
# 1100 -> 700 on 2026-09-03, MEASURED, when the end labels were removed: the
# right edge of a row is the BAR again, and the longest bar of the four panels
# (Path 4 InterC/D RdShared) drew 690 of 1100.  Shrinking the limit shrinks it
# further, because every label-bound segment is drawn at the width of its own
# digits and that width is fixed in POINTS: at 700 the common floor falls
# 52 -> 37 ns and the longest bar draws 630, leaving 70 ns (0.66 in on the
# design canvas) of margin past it.  Ticks to 600.
# The twin carries the SAME value: the two scripts' panels are read side by
# side and a reader must not have to check two x axes.
X_MAX = 1100
X_TICK_MAX = 1000


def _draw_group_rule(fig, ax, bars, ys, i):
    """The dashed Path-1 / Path-3 divider and the two group names beside it.

    Split out of draw() on 2026-09-02: a per-path render has no boundary, so
    the whole block has to be skippable.  `i` is the index of the first bar of
    the SECOND group.
    """
    sep_y = (ys[i - 1] + ys[i]) / 2.0
    ax.axhline(sep_y, color=INK, linestyle=(0, (5, 3.5)),
               linewidth=1.1, zorder=1)
    # ...and the two group names, one on each side of it.  The rule alone says
    # "these two bars go together"; the names say WHICH two paths of the paper
    # they are, which is the only thing a reader cannot get from the bars.
    #
    # They sit at the RIGHT end of the axes because that is the only place with
    # room: the gap the rule sits in is 1 - BAR_H = 0.42 rows, and a label at
    # TS_GROUP is 0.26 in tall, so it has to be allowed to overhang the gap --
    # which is free of ink only out here.  The pair is placed against the x
    # limit and then LEFT-ALIGNED on the shared "Path" prefix -- see the
    # alignment pass below for why right-aligning them does not read as
    # aligned.
    # White bbox, like the legend's: the 800 ns gridline runs through this spot.
    #
    # THE RULE HAS TO SHOW BETWEEN THEM, so the offsets are MEASURED, not
    # chosen.  A hand-picked one does not work: the label is placed in data
    # units and its white box is sized in points, so the box's reach in rows
    # changes with the row height.  Each label is dropped at the rule, then
    # pushed along y until its BOX -- text extent plus the bbox pad -- clears
    # the rule by LABEL_CLEAR_IN.  Geometry is settled by this point in draw()
    # (the margin passes are done and the legend does not move the axes), so
    # one measurement per label is enough.
    LABEL_CLEAR_IN, BBOX_PAD_PT = 0.035, 1.0
    GROUP_X = X_MAX - 10          # data units: where the pair's right edge sits
    rend = fig.canvas.get_renderer()
    rule_px = ax.transData.transform((0, sep_y))[1]
    row_px = abs(ax.transData.transform((0, 1))[1]
                 - ax.transData.transform((0, 0))[1])
    group = []
    for txt, side, va in ((f"Path {bars[i - 1]['path']}", +1, "baseline"),
                          (f"Path {bars[i]['path']}", -1, "top")):
        t = ax.text(GROUP_X, sep_y, txt, ha="right", va=va, fontsize=TS_GROUP,
                    color=INK, zorder=6,
                    bbox=dict(facecolor="white", edgecolor="none",
                              pad=BBOX_PAD_PT))
        fig.canvas.draw()
        bb = t.get_window_extent(rend)
        pad_px = BBOX_PAD_PT * fig.dpi / 72.0
        want_px = LABEL_CLEAR_IN * fig.dpi + pad_px
        gap_px = (bb.y0 - rule_px) if side > 0 else (rule_px - bb.y1)
        y = sep_y + side * (want_px - gap_px) / row_px
        t.set_position((GROUP_X, y))
        group.append((t, txt, y))
        print(f"  group label {txt!r}: box was {gap_px / fig.dpi:+.3f} in from "
              f"the rule, moved to {want_px / fig.dpi:+.3f} in")

    # THE TWO NAMES ARE LEFT-ALIGNED ON THEIR SHARED PREFIX, NOT RIGHT-ALIGNED
    # ON THE AXIS (user 2026-09-01: "path1 和 path3 字对齐").  They differ in
    # exactly one glyph and Inter's figures are PROPORTIONAL, so at ha="right"
    # the two advance widths differ and the word "Path" lands at two different
    # x -- the ragged edge a reader sees is the capital P, which is the wide
    # part of the label, not the digit.  Right-aligning the INK instead was
    # measured and rejected the same day: the two right side bearings differ by
    # 0.36 pt = 0.7 ns, far too little to explain what is on the page, and it
    # leaves the P's ragged anyway.
    #
    # So: keep the y placement above, then move BOTH labels to ha="left" at the
    # leftmost x0 the pair already occupies.  That x0 is MEASURED off the
    # right-aligned pass, so the widest label still ends exactly at GROUP_X and
    # nothing moves into the 810-820 margin that holds the "800" tick label.
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x0_px = min(t.get_window_extent(rend).x0 for t, _txt, _y in group)
    x0_ns = ax.transData.inverted().transform((x0_px, 0))[0]
    for t, txt, y in group:
        was_px = t.get_window_extent(rend).x0
        t.set_ha("left")
        t.set_position((x0_ns, y))
        print(f"  group label {txt!r}: left edge moved "
              f"{(x0_px - was_px) / fig.dpi:+.3f} in -> both start at "
              f"{x0_ns:.1f} ns")


    return sep_y


def draw(bars, out_path, annotated, combined=False):
    foot_h = 1.50 if annotated else 0.0
    title_h = 0.34 if annotated else 0.0
    # THE FROZEN CANVAS, whatever the bar count (PLOT_STYLE.md s1b; see the
    # module docstring).  Only the combined PREVIEW grows, and it is not a
    # paper figure.
    # A paper render draws ONE path and takes that path's float-derived
    # height (PAPER_H_IN); the combined preview keeps the pair height plus a
    # row per extra bar.
    path = None if combined else int(bars[0]["path"])
    assert combined or all(int(b["path"]) == path for b in bars), (
        "a per-path render must hold one path's bars")
    fig_h = (PLOT_H if combined else PAPER_H_IN[path]) + foot_h + title_h
    if combined:
        fig_h += max(0, len(bars) - 4) * ROW_IN
    fig, ax = plt.subplots(figsize=(FIG_W, fig_h))
    used = set()
    # the word written on an undivided bar, with the block it has to fit in --
    # checked and re-placed after the axes are settled, like the value labels
    unexp_labels = []
    seg_labels = []          # (text artist, drawn segment ns, row y, bucket spec)

    ys = list(range(len(bars) - 1, -1, -1))          # first bar on top

    # y axis: the four topology names as TWO-LINE tick labels, horizontal
    # (user request 2026-08-14; they used to be one line rotated 55 deg).
    # ha="right" pins the block's right edge to the tick.
    # multialignment="center": each line is centered within its own block, so
    # the short "C" sits at the middle UNDER "Intra" instead of left-aligned
    # (user request 2026-08-14; the default "left" is why the plain "\n"
    # version looked off).  Only the widest line of each block pins to the
    # tick, so the left margin is unchanged.
    # NO HYPHEN (unified 2026-08-25, user: "统一一下 ... 一些用语").  The set's
    # shared abbreviations are IntraC / InterC / InterD / InterC/D, which is
    # what path1_bw_saturation and ws_residency draw in their legends.
    # THE BREAK MOVED WHEN THE WRITE BARS ARRIVED (2026-09-02).  Until then the
    # block was "Intra" / "C" -- the break was there to keep the left margin
    # narrow, and the widest line was "Inter" at 2.04 em.  With a direction
    # letter to place, the two candidates are:
    #   "Intra\nC R" / "Inter\nC/D W"   widest line "C/D W", 2.94 em
    #   "IntraC\nR"  / "InterC/D\nW"    widest line "InterC/D", 3.81 em
    # The first is 0.25 in narrower and was drawn first; it was REJECTED on
    # sight, because "C R" on its own line does not read as the tail of
    # "IntraC" -- it reads as two more names.  The name stays whole on line 1
    # and the direction gets line 2 to itself.  The 0.25 in is paid out of the
    # legend, which dropped 18 -> 15 pt (see TS_LEGEND).
    wrap = {"IntraC": "IntraC", "InterC": "InterC",
            "InterD": "InterD", "InterC/D": "InterC/D"}
    ax.set_yticks(ys)
    # SECOND LINE = THE OPCODE, not the direction letter, wherever the two
    # differ (D8c, 2026-09-02).  A path now carries three device write bars and
    # the requester is the same on all three, so "W" three times would name
    # nothing; the D2H opcode is what tells them apart, and it is the name the
    # caption, the saturation figures and the results docs all use.  Host bars
    # and read bars keep "R" / "W" -- there is only one of each per requester.
    # ... and since 2026-09-03 the device READ bars too (RdShared / RdOwn):
    # a device requester has two of them, so "R" would name nothing either.
    # Host bars keep R / W.
    # WHAT IS PRINTED IS THE HINT, NOT THE D2H OPCODE (OPCODE_DISPLAY, same
    # date): Rd / RdOwn / NC Push / NC.  The opcode stays the bar's key.
    ax.set_yticklabels([f"{wrap[b['name']]}\n"
                        + (OPCODE_DISPLAY.get(b['opcode'], b['opcode'])
                           if b['opcode'] not in ('R', 'W') else b['kind'])
                        for b in bars],
                       fontsize=TS_Y_TICK, color=INK, linespacing=Y_LABEL_LS,
                       ha="right", va="center", multialignment="center")
    # 0-820 with ticks to 800 (2026-08-20, user decision).  History: 700 ->
    # 620 on 2026-08-19, when the bold measured number at the bar end was
    # removed and its label room was no longer needed.  It goes back out for
    # two reasons.
    # (1) THE PAIR.  The twin (../../path2/breakdown) draws the
    #     same four topologies for an I-state line and its longest bar draws to
    #     660 ns.  The two breakdown figures MUST share one x axis or a reader
    #     cannot compare a bar here against its twin there.
    # (2) LEGEND DAYLIGHT, measured by the "legend vs bars" report below.
    # 820 and not a flat 800: the 20 ns of axis past the last tick, plus the
    # ~0.1 in of canvas right of the spine, is what keeps the "800" label's
    # right half on the canvas.  At a flat 800 it is clipped; measured.
    # Widening the axis also widens the label-fit segments (px_per_ns drops),
    # so data/path1_segments.csv's drawn_ns column changes with this edit while
    # its ns column does not.
    # 820 -> X_MAX on 2026-09-03 (the end labels): the rightmost label ink on
    # the binding renders sat at 823 (--path 3) / 834 (--path 4) axis ns of
    # 820, i.e. past the spine; the limit is widened for it -- the lever
    # PLOT_STYLE names for bar-end labels ("x 上限给到 700 而刻度只到 600,
    # 纯粹为条末标签留位").  Ticks stay 0..800.  Both breakdown figures carry
    # the same X_MAX; they share one x axis.
    ax.set_xlim(0, X_MAX)
    # TICK STEP 200, not 100 (user decision 2026-08-21: "every other one").
    # Nine labels on a 6.6 in canvas read as a solid band and the grid behind
    # the bars competes with the segment boundaries; five (0/200/400/600/800)
    # leave the same 0 anchor and the same 800 last tick.  BOTH breakdown
    # figures carry this -- they share one x axis and must be edited together.
    ax.set_xticks(range(0, X_TICK_MAX + 1, 200))
    # The floor is the strip stack plus a margin, not a hand-picked fraction:
    # the ink below the bottom bar's lower edge is 3 x (STRIP_GAP + STRIP_H)
    # and the bottom row also carries a two-line y label.  HEADROOM at the top
    # is what the legend sits in, and the LEGEND is what binds this figure --
    # see the legend block and the fit reports.  Both are AXIS LIMITS, i.e.
    # legal move 4 in PLOT_STYLE.md s1b; the canvas does not move.
    # HEADROOM IS BACK-SOLVED, NOT PICKED (2026-09-08, with the one-size
    # rule).  At TS_LEGEND = FS_D_LEGEND the cabinet is as wide as the plot
    # box, so it can no longer sit BESIDE the top bar and has to sit ABOVE
    # every bar; the band that holds it is worth exactly the cabinet's own
    # measured height.  0.65 here is only the provisional value the first draw
    # needs -- the solve is at the end of the legend block below, and it is the
    # same lever (an axis limit, PLOT_STYLE.md s1b move 4), measured instead of
    # guessed so it tracks the bar count and the canvas of every render.
    # The trailing term is the white between the strip stack and the axis
    # floor.  CUT on 2026-09-08 (0.17 -> 0.05 rows): it is charged to the row
    # pitch like everything else inside the axes, and the two-line y label
    # that it was sized for does not use it -- the label is centred on the
    # row and the BOT_PAD_IN back-solve below is what actually keeps it on
    # the canvas.  Worth ~0.011 in of pitch per row here.
    Y_FLOOR = -BAR_H / 2 - 3 * (0.088 + 0.014) - 0.05
    Y_TOP_BAR = len(bars) - 1 + BAR_H / 2
    HEADROOM = 0.65
    ax.set_ylim(Y_FLOOR, Y_TOP_BAR + HEADROOM)
    # NOT "median latency" (checked 2026-08-13, see log.md §4a): the two host
    # bars are true medians of per-op TSC samples, but the two device bars come
    # from dev_measure_page(), which times a 64-line batch as ONE serialized
    # task and returns cycles/64 — every device sample is already an arithmetic
    # MEAN.  One axis cannot be titled with both statistics.
    # "Latency (ns)", not "Read Latency (ns)" (user 2026-08-25).  Every bar on
    # this figure is a read, so "Read" separated nothing.
    ax.set_xlabel("Latency (ns)", fontsize=TS_AXIS, color=INK,
                  # labelpad 3 -> 1 (2026-09-08): canvas the axes box does not get.
                  labelpad=1)
    # shared frame + grid: black box, gray dashed grid on both axes. The
    # horizontal lines land on the y ticks, i.e. on each bar's centre line.
    frame_axes(ax)
    # paperstyle's widths are PRINT-size (0.8 / 0.6 pt); this figure is still
    # drawn on the 6.6 in design canvas and shrunk ~0.53 by LaTeX, so it needs
    # the design-canvas weights or the frame prints at 0.42 pt.  Delete this
    # block when the figure is converted (PLOT_STYLE.md §10).
    for sp in ax.spines.values():
        sp.set_linewidth(1.8)
    ax.tick_params(which="both", width=1.4)
    ax.tick_params(axis="x", labelsize=TS_X_TICK)
    # pad=6 (not the 3.5 default): the two-line blocks sit 6 pt off the spine.
    ax.tick_params(axis="y", length=0, pad=6)   # bar names are the y "ticks"

    # top: a small breathing margin so the box does not touch the canvas edge
    # (user 2026-08-12).
    # right 0.985 -> 0.978 (2026-09-02, MEASURED with ink_overflow).  The wider
    # y tick block narrowed the plot box, so the 20 ns of axis past the last
    # tick became fewer inches and the right half of the "800" label ran 3.8 px
    # off the canvas.  The canvas margin buys it back; the x LIMIT is left
    # alone because the twin shares it.
    # 0.978 -> 0.9755 (2026-09-02, D8c, same measurement): the opcode line
    # widened the y block again, the "800" label moved 1.32 px further right
    # with it, and ink_overflow caught it.
    # right 0.9755 -> 0.988 on 2026-09-08.  The last x TICK is at
    # X_TICK_MAX = 1000 of an X_MAX = 1100 axis now, i.e. 0.47 in inside the
    # right spine, so the margin that used to hold the last label's right half
    # is no longer owed -- and the 0.08 in it gives back is plot WIDTH, which
    # is what the one-size legend needs.  ink_overflow still gates it.
    fig.subplots_adjust(left=0.115, right=0.988,
                        # 0.20 -> 0.06 in of white above the frame on 2026-09-08.
                        # Nothing is drawn up there -- the TOP_PAD_IN back-solve
                        # below has been a no-op since the labels went horizontal --
                        # and with the legend now inside the axes as a band, every
                        # inch of canvas ABOVE the frame is an inch the row pitch
                        # does not get.  Row pitch = (axes height - legend band) /
                        # rows, so this margin is worth ~0.02 in of pitch per row on
                        # the seven-bar renders, which is what buys the y labels'
                        # grouping back (PLOT_STYLE.md s1b move 5).
                        top=1.0 - (title_h + 0.06) / fig_h,
                        bottom=(foot_h + 0.55) / fig_h)

    # left: no blank column — measure the widest y tick label and pull the axes
    # left until that label starts LEFT_PAD_IN from the canvas edge (user
    # 2026-08-12). Measured, not guessed: a hand-set fraction either clips the
    # label or leaves the gap it was meant to remove.
    LEFT_PAD_IN = 0.025
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x0_px = min(t.get_window_extent(rend).x0 for t in ax.get_yticklabels())
    fig_w_px = fig.get_figwidth() * fig.dpi
    shift = (x0_px - LEFT_PAD_IN * fig.dpi) / fig_w_px
    fig.subplots_adjust(left=0.115 - shift)

    # bottom: measured too, for the same reason. Push `bottom` until the lowest
    # drawn item clears the footnote strip by BOT_PAD_IN. Two passes: moving
    # the axes moves the labels with it.
    BOT_PAD_IN = 0.02   # 0.03 -> 0.02 on 2026-09-08, for the row pitch
    for _ in range(2):
        fig.canvas.draw()
        rend = fig.canvas.get_renderer()
        lowest = min([t.get_window_extent(rend).y0 for t in ax.get_yticklabels()]
                     + [t.get_window_extent(rend).y0 for t in ax.get_xticklabels()]
                     + [ax.xaxis.label.get_window_extent(rend).y0])
        short_px = (foot_h + BOT_PAD_IN) * fig.dpi - lowest
        if abs(short_px) < 1.0:
            break
        fig.subplots_adjust(bottom=fig.subplotpars.bottom
                            + short_px / (fig.get_figheight() * fig.dpi))

    # top: same back-solve.  With horizontal labels nothing rises above its
    # row, so this is a no-op unless a future edit makes the labels taller.
    TOP_PAD_IN = 0.03
    for _ in range(2):
        fig.canvas.draw()
        rend = fig.canvas.get_renderer()
        highest = max(t.get_window_extent(rend).y1 for t in ax.get_yticklabels()
                      if t.get_text())
        over_px = highest - (fig.get_figheight() - title_h - TOP_PAD_IN) * fig.dpi
        if over_px <= 1.0:
            break
        fig.subplots_adjust(top=fig.subplotpars.top
                            - over_px / (fig.get_figheight() * fig.dpi))

    # Label-fit widening.  Measure every distinct value label on the SETTLED
    # axes — its width in DATA units depends on px_per_ns, which the margin
    # passes above just changed — then give its segment a minimum drawn width
    # that holds it with SEG_PAD_NS to spare on each side.  Rendering rule
    # only; the model, the residual and the CSV's ns column are untouched.
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x_lo, x_hi = ax.get_xlim()
    px_per_ns = ax.get_window_extent(rend).width / (x_hi - x_lo)
    wide = {}
    for ns in sorted({ns for b in bars for _, ns in b["segs"]}):
        probe = ax.text(0, 0, f"{ns:.0f}", ha="center", va="center_baseline",
                        fontsize=TS_SEG, color=INK)
        fig.canvas.draw()
        w_ns = probe.get_window_extent(rend).width / px_per_ns
        probe.remove()
        # int(), not the float max() would return when ns wins: drawn_ns is a
        # rendered width in whole ns and the CSV column has always been one.
        wide[ns] = int(max(ns, math.ceil(w_ns + 2 * SEG_PAD_NS)))
        print(f"  '{ns:.0f}' label {w_ns:5.1f} ns wide -> segment drawn at "
              f"{wide[ns]:3d} ns ({(wide[ns] - w_ns) / 2:.1f} ns of slack "
              f"per side)")

    # ONE WIDTH FOR EVERY LABEL-BOUND SEGMENT (user 2026-08-31).  A segment
    # whose true value is under the label-fit minimum is not drawn to scale at
    # all -- its width is set by the digits inside it -- so the TOR Insertion
    # 22 and the Snp 38 are both really "the smallest block that holds a
    # number".  Left alone they would render at two slightly different widths,
    # which a reader can only read as a real difference in time.  They are
    # equalised to the widest of them, so the message is the honest one: these
    # blocks are at the floor, compare their numbers and not their lengths.
    #
    # Rendering rule ONLY.  ns, the model, the residual and the CSV's ns column
    # keep the true values; drawn_ns carries this width; the number printed
    # inside each block is always its own.
    floor_ns = [ns for ns in wide if wide[ns] > ns]
    if floor_ns:
        common = max(wide[ns] for ns in floor_ns)
        for ns in floor_ns:
            wide[ns] = common
        print(f"  label-bound segments {sorted(int(n) for n in floor_ns)} ns all "
              f"drawn at the common {common} ns (widest label-fit minimum)")

    for b, y in zip(bars, ys):
        if b["opcode"] in UNEXPLAINED_OPCODES:
            # ONE UNDIVIDED BLOCK AT THE MEASURED LENGTH (see
            # UNEXPLAINED_OPCODES).  Not the model total: the model is what
            # this bar gives up on, so the only length it may carry is the
            # one that was measured.  A Path-3 read bar's two regimes never
            # apply here -- a write bar carries one measurement -- but max()
            # is written rather than assumed so a future two-regime write bar
            # draws the outer edge instead of an arbitrary one.
            span = max(b["meas"].values())
            ax.barh(y, span, height=BAR_H, color=UNEXPLAINED_FILL,
                    edgecolor="white", linewidth=1.2, zorder=2)
            unexp_labels.append(
                (ax.text(span / 2.0, y, UNEXPLAINED_TEXT, ha="center",
                         va="center_baseline", fontsize=TS_SEG, color=INK,
                         zorder=4), span, y))
            b["drawn"] = span
            continue
        left = 0.0
        for key, ns in b["segs"]:
            spec = BUCKET[key]
            # every segment draws at max(its model value, its label-fit
            # minimum) — see SEG_PAD_NS
            ns_draw = wide[ns]
            # HATCH INK (see HATCH_INK): a bucket with its own ink draws the
            # hatch in that ink and gets the white separator as a second,
            # unfilled rectangle on top, so the bar's edges are unchanged.
            hink = HATCH_INK.get(key)
            ax.barh(y, ns_draw, height=BAR_H, left=left, color=spec[1],
                    hatch=spec[2], edgecolor=hink or "white",
                    linewidth=1.2 if hink is None else 0.0, zorder=2)
            if hink is not None:
                ax.barh(y, ns_draw, height=BAR_H, left=left, color="none",
                        edgecolor="white", linewidth=1.2, zorder=3)
            used.add(key)
            if ns >= 10:                              # direct value label —
                # centered in the DRAWN segment (which for a label-bound
                # segment is wider than the model value)
                # va="center_baseline", NOT "center": matplotlib's "center"
                # centres the text BOX, and a box of digits carries descender
                # space they never use, so the ink lands high.  Measured at
                # 200 dpi on a "168": ink centre 6.5 px above the bar's centre
                # line with "center", 1.5 px with "center_baseline".
                t = ax.text(left + ns_draw / 2, y, f"{ns:.0f}", ha="center",
                            va="center_baseline", fontsize=TS_SEG,
                            color=spec[3], zorder=4)
                seg_labels.append((t, ns_draw, y, spec))
            left += ns_draw
        b["drawn"] = left
        # NO RESIDUAL BLOCK, NO MEASURED TICK, NO END LABEL (user 2026-09-03:
        # "remove all residual bars in the figure", "remove the numbers on the
        # bar's top").  A split bar is a MODEL bar and ends where the model
        # ends.  The residual is still COMPUTED, because it is a column of
        # data/path1_segments.csv and of the stdout audit table and the
        # asserts below still test it -- only nothing is drawn from it.
        deltas = {k: m - b["model"] for k, m in b["meas"].items()}
        # + -> model too short.  Both regimes must lean the same way; this was
        # the precondition for drawing ONE block and is kept as a data check.
        assert (all(d >= 0 for d in deltas.values())
                or all(d <= 0 for d in deltas.values())), (
            f"{label(b)}: GDir and HitMe residuals straddle zero {deltas}")

    # HISTORY OF THE READ-BAR RESIDUAL MARK.  Until 2026-08-19 the measured
    # total was printed at the bar end; 2026-08-19 to 08-28 a red dot sat at
    # drawn_end + (measured - model); 2026-08-28 to 2026-09-03 nothing (user
    # request); on 2026-09-03 the unnamed block, the tick and an end label
    # carrying "<measured> (<residual>) [TOR residency]"; and later the same
    # day all three were withdrawn together.  The QUANTITY never moved:
    # residual and tor_res_ns are columns of data/path1_segments.csv and of
    # the stdout audit table, and the caption carries every measured total.

    # THE PARALLEL STRIPS -- the lookups, drawn under the segment they happen
    # inside (a LOOKUP never takes bar length on this figure, only a strip).
    # Under every bar: the green LDir strip.  Under the two Path-3 bars,
    # additionally: the hatched HitMe strip (same pass, no memory), the flat
    # GDir strip (the speculative memory access -- still in flight when the
    # snoop is on the wire, hence its end at the middle of UPI), and the RDir
    # strip under the first half of the Snp segment (the holder socket's own
    # tag/SF pass, walked when the snoop lands, before the core is poked).
    #
    # Every strip is a SPAN, not a duration, and must not be read off the x
    # axis; none carries a number.  The GDir 67 ns canon is untouched as a
    # quantity -- it is the ns column of its row in the CSV and the value the
    # twin's in-bar GDir segment draws.  ONE name and one legend entry per
    # bucket, whichever way it is drawn.
    #
    # The strips are parallel because the run measured them parallel:
    # osb_bcst is ~1/op in every cell (host 1.09 -> 1.02, device 1.18 ->
    # 1.20), i.e. the home broadcasts the snoop before the directory returns,
    # and deleting the memory access moves the bar by +1.0 ns (host) /
    # -2.0 ns (device).  See doc/opened_issues/fwd_hitme_breakdown/README.md
    # §2 E1/E2.
    #
    # Geometry: strip i's TOP sits (i+1) x (GAP + H) under the bar's lower
    # edge.  H and GAP are set in ROWS but chosen in INCHES.
    STRIP_H, STRIP_GAP = 0.088, 0.014
    # THE STRIP STACK MUST FIT IN THE GAP BETWEEN TWO ROWS: the gap is
    # 1 - BAR_H rows, so thickening the bars eats it.  A first cut at BAR_H 0.70
    # with 0.15-row strips overran it by 0.04 rows and the lower strip landed on
    # the top edge of the bar below -- it renders as a bar that starts early,
    # not as a strip.  0.10 rows of white below the stack is the floor.
    assert 3 * (STRIP_GAP + STRIP_H) <= 1 - BAR_H - 0.10, (
        f"strip stack {3 * (STRIP_GAP + STRIP_H):.3f} rows does not fit the "
        f"{1 - BAR_H:.3f}-row gap between two bars with 0.10 rows to spare -- "
        f"thin the strips or thin BAR_H")
    # STRIP GEOMETRY (user 2026-09-01): every lookup strip STARTS AT THE
    # MIDDLE of the drawn TOR Insertion segment -- the visit's first half is
    # getting in (mesh, queue, the TOR entry), its second half is the
    # pipeline pass where the lookups actually resolve.  LDir and HitMe END
    # with the segment (same pass, no memory); GDir ends at the middle of UPI.
    #
    #   every bar     LDir Lkup   mid(TOR) -> end(TOR)
    #   Path-3 bars   + HitMe     mid(TOR) -> end(TOR), hatched
    #                 + GDir      mid(TOR) -> end(outbound UPI leg), flat
    #                             (= mid(UPI) while UPI was one 64 ns block)
    #                 + RDir      start(Snp) -> mid(Snp)
    for b, y in zip(bars, ys):
        if b["opcode"] in UNEXPLAINED_OPCODES:
            continue                       # undivided: no segments to hang on
        # the DRAWN span of the TOR Insertion visit on this bar (on the
        # device bars it is not the first segment), in axis ns
        lo = 0.0
        for k, ns in b["segs"]:
            if k == "tor":
                hi = lo + wide[ns]
                break
            lo += wide[ns]
        else:
            continue
        mid = (lo + hi) / 2.0
        # each strip is (key, x, width, STACK LEVEL): level 0 sits tight under
        # the bar.  LDir and RDir share level 0 -- they never overlap in x
        # (LDir lives under the TOR segment, RDir under the Snp segment).
        strips = [("uncore", mid, hi - mid, 0)]           # LDir: second half
        if b["strips"]:
            # UPI is always the segment right after TOR on the Path-3 bars, so
            # its drawn span starts at hi.  Asserted rather than assumed: if a
            # future edit puts something between them the GDir strip would
            # silently span the wrong pair.
            keys = [k for k, _ in b["segs"]]
            assert keys[keys.index("tor") + 1] == "upi", \
                f"{b['name']}: UPI no longer follows TOR ({keys}) -- the " \
                f"GDir strip's span is defined off that pair"
            # the segment after TOR is the OUTBOUND UPI leg (split_round_trips:
            # a trip is two legs now), and the GDir strip ends where that leg
            # ends -- the same x the "middle of the 64 ns round trip" was.
            upi_w = wide[b["segs"][keys.index("tor") + 1][1]]
            strips += [("hitme", mid, hi - mid, 1),
                       ("gdir", mid, (hi - mid) + upi_w, 2)]
            s_lo = 0.0
            for k, ns in b["segs"]:
                if k == "snp":
                    s_w = wide[ns]
                    break
                s_lo += wide[ns]
            else:
                raise AssertionError(f"{b['name']}: no snp segment to hang "
                                     f"the RDir strip under")
            strips += [("rdir", s_lo, s_w / 2.0, 0)]
        # D8d (2026-09-03, user): the Mem Wr strip under a WOWrInvF bar.  It
        # STARTS where the Snp segment ends -- the holder's response is what
        # releases the write-back -- and runs under the ExtCmp round trip: on
        # Path 1 to the middle of the second CXL Cross, on Path 3 (where that
        # round trip is hidden under the far snoop and not drawn) to the end
        # of the push.  Level 0: nothing else hangs there on a write bar.  A
        # SPAN, like every strip: the memory writes are off the critical path,
        # and the canon 50 is the CSV's ns column, never this width.
        # D8i (2026-09-03): on Path 3 the holder's write-back IS the in-bar
        # GDir Update, so the strip -- now the device's own line, which can
        # only be written after the holder's -- starts where that segment
        # ends instead of where the snoop ends.
        for k, ns in b.get("par", []):
            assert k == "mem_wr", f"{b['name']}: unexpected parallel row {k}"
            # With the trips split (split_round_trips) the legs after Snp on
            # Path 1 are: return leg of trip 1, push, OUTBOUND leg of trip 2,
            # return leg of trip 2.  The data lands at the host at the end of
            # that outbound leg -- the same x the "middle of the second CXL
            # Cross" was -- so the strip stops there; on Path 3 there is no
            # second trip and it runs to the end of the push, as before.
            x0, x1, left_, legs = None, None, 0.0, 0
            for kk, nn in b["segs"]:
                seg_lo, seg_hi = left_, left_ + wide[nn]
                left_ = seg_hi
                if kk == "snp" or kk == "gdir_upd":
                    x0 = seg_hi         # the later of the two wins (D8i)
                elif x0 is not None:
                    x1 = seg_hi
                    if kk == "link":
                        legs += 1
                        if legs == 2:       # trip 2's outbound leg: data landed
                            break
            assert x0 is not None and x1 is not None and x1 > x0, \
                f"{b['name']}: no span for the Mem Wr strip"
            strips.append(("mem_wr", x0, x1 - x0, 0))
            b.setdefault("par_span", {})[k] = f"{x1 - x0:.0f}"
        for k, x, w, lvl in strips:
            ys_ = y - BAR_H / 2 - (lvl + 1) * (STRIP_GAP + STRIP_H)
            # a bucket with its own hatch ink (HATCH_INK) draws the hatch in
            # that ink and takes the family's white outline as a second,
            # unfilled rectangle, exactly as the in-bar segments do
            hink = HATCH_INK.get(k)
            ax.barh(ys_, w, left=x, height=STRIP_H, align="edge",
                    color=BUCKET[k][1], hatch=BUCKET[k][2],
                    edgecolor=hink or "white",
                    linewidth=0.8 if hink is None else 0.0, zorder=2)
            if hink is not None:
                ax.barh(ys_, w, left=x, height=STRIP_H, align="edge",
                        color="none", edgecolor="white", linewidth=0.8,
                        zorder=3)
            used.add(k)                    # or the legend would not list it

    # THE GROUP RULE.  One dashed line in the gap between the last Path-1 bar
    # and the first Path-3 one.  The figure's claim is a contrast between those
    # two groups, and with four bars of very different lengths the grouping is
    # not otherwise visible -- the two device bars are the long ones and they
    # sit in different groups.
    #
    # Drawn in the frame ink and NOT in the grid grey, at zorder 1: above the
    # grid, below the bars.  It is a divider, not data, so it must not read as
    # one more gridline; the grid is #b5b5b5 at 0.4 pt and lands ON the y ticks
    # (the bar centres), while this sits half way between two of them.
    # It crosses nothing it should not: the bar above ends BAR_H/2 rows up and
    # hangs ONE LDir strip, whose bottom reaches BAR_H/2 + (GAP+H) = ~0.39 rows
    # below the row centre -- still 0.11 rows short of the rule at 0.50.
    boundary = [i for i in range(1, len(bars))
                if bars[i]["path"] != bars[i - 1]["path"]]
    assert len(boundary) <= 1, (
        f"expected at most one Path-1/Path-3 boundary, got {boundary}"
        " -- the dashed rule has nowhere to go")
    # A PER-PATH RENDER HAS NO BOUNDARY, and it needs none: one half of the
    # figure is one path, so there is nothing to separate and nothing to name.
    # The path is carried by the file name and by the caption instead.
    # THE RULE IS DRAWN AFTER THE LEGEND SINCE 2026-09-08, not here: the
    # legend band's back-solve moves the y limits, and _draw_group_rule
    # MEASURES its two labels against the row pitch, so it has to run on the
    # settled pitch or the two names land at the wrong distance from the rule.
    # Geometry report: the row is set by the y limits and the canvas, so the
    # drawn thickness of a bar and of a strip is a RESULT, not a constant in
    # this file.  Print it, so an edit to BAR_H / STRIP_H / set_ylim can be
    # checked against the twin instead of eyeballed.
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    y_lo, y_hi = ax.get_ylim()
    row_in = ax.get_window_extent(rend).height / (y_hi - y_lo) / fig.dpi
    floor = -BAR_H / 2 - 3 * (STRIP_GAP + STRIP_H)
    print(f"  geometry: row {row_in:.3f} in, bar {BAR_H * row_in:.3f} in, "
          f"strip {STRIP_H * row_in:.3f} in, gap {STRIP_GAP * row_in:.3f} in, "
          f"strips end {floor:+.3f} rows -> "
          f"{(floor - y_lo) * row_in:+.3f} in above the axis floor")

    def leg_label(k):
        # the footnote star exists only on the annotated render; the paper
        # caption carries the method text for the clean one
        star = "*" if (annotated and k == "link") else ""
        return BUCKET[k][0] + star

    # edgecolor="white" on EVERY patch, hatched or not (2026-08-31).  The old
    # rule drew a hatched patch with a MUTED edge, so the legend's HitMe square
    # carried grey-on-grey slashes while the strip on the bar carried WHITE
    # ones -- two different marks for one bucket.  It matters here because
    # hatched-vs-flat is exactly what tells HitMe from GDir.
    # THE LEGEND LISTS WHAT THIS RENDER DREW, NOT WHAT THE FIGURE CAN DRAW
    # (2026-09-02, with --path).  A Path-1-only render has no UPI crossing, no
    # GDir / HitMe strip and no RDir strip, and a legend entry for a mark that
    # is not on the page is worse than a missing one.  The ORDER of both blocks
    # is the settled one, filtered; nothing is re-ordered.
    top_keys = [k for k in LEGEND_TOP if k in used]
    bot_keys = [k for k in LEGEND_BOT if k in used]
    assert set(top_keys + bot_keys) == used, (
        f"drawn buckets missing from the legend: "
        f"{sorted(used - set(top_keys + bot_keys))}")

    def mk(k):
        return Patch(facecolor=BUCKET[k][1], hatch=BUCKET[k][2],
                     edgecolor=HATCH_INK.get(k, "white"), label=leg_label(k))

    # TWO LEGEND ARTISTS, ONE VISUAL CABINET (user 2026-09-01 third round:
    # "只缩短第三行图例的间距，第一行第二行不变").  matplotlib packs one
    # legend's columns full-height, so the single 4-column 3-3-4 version
    # reserved a whole column for RDir Lkup on every row and had to drop to
    # 14 pt to clear the top bar.  Split, rows 1-2 keep the family packing
    # AND the family-adjacent 18 pt, and only row 3 is packed tight.
    #
    # TOP block: upper right, flush into the corner (borderaxespad=0, the
    # 2026-08-13 rule), the settled five packing values.
    leg = ax.legend(handles=[mk(k) for k in top_keys],
                    # PACKING TIGHTENED 2026-09-08 with the one-size legend
                    # (handlelength 0.48 -> 0.40, columnspacing 0.22 -> 0.10,
                    # handletextpad 0.16 -> 0.10): at FS_D_LEGEND the three
                    # columns' widest labels alone are 4.73 in of a 5.18 in
                    # plot box, so the chrome is the only slack there is.
                    # It buys 0.17 in.  This is lever 1 in PLOT_STYLE.md s1b,
                    # and it is now spent.
                    fontsize=TS_LEGEND, ncol=3, loc="upper right",
                    handlelength=0.40, handleheight=0.80,
                    labelspacing=0.05, columnspacing=0.16, handletextpad=0.12,
                    borderpad=0.05, **dict(LEGEND_KW, borderaxespad=0.0))
    leg.get_frame().set_linewidth(1.2)
    leg.set_zorder(10)
    ax.add_artist(leg)          # or the second ax.legend() would replace it
    # BOTTOM block: the third row, four entries, ITS OWN packing (handlelength
    # 0.42, handletextpad 0.10).  ONE CABINET, ONE BORDER (user 2026-09-01
    # fourth round: "把上面的图例和下面图例的宽度对齐 然后取消图例之间的
    # 黑线"): the bottom block is EXPANDED to exactly the top block's measured
    # width (mode="expand" over a bbox whose x-extent IS the top frame's, so
    # the left and right edges align by construction and the slack goes into
    # row 3's column gaps), BOTH legends drop their own frame edge, and one
    # rectangle drawn around the union carries the single 1.2 pt border --
    # so no line crosses between the rows.  The white faces stay (they are
    # what covers the gridlines) and tile the rectangle exactly, overlapping
    # one border width at the junction so no hairline seam opens.
    # bbox_to_anchor is a DELIBERATE exception to the family's
    # borderaxespad-only rule: every anchor here is MEASURED off the top
    # block's frame, not hand-picked, and the top block itself still uses
    # pure borderaxespad.
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    tb = leg.get_frame().get_window_extent(rend)
    ax_bb = ax.get_window_extent(rend)
    y_anchor = (tb.y0 - ax_bb.y0 + 1.2 * fig.dpi / 72.0) / ax_bb.height
    x0_frac = (tb.x0 - ax_bb.x0) / ax_bb.width
    w_frac = tb.width / ax_bb.width
    leg_bot = ax.legend(handles=[mk(k) for k in bot_keys],
                        # ncol 3, not len(bot_keys): D8c made this block four
                        # entries, and four labels (13 + 6 + 11 + 9 chars) do
                        # not fit one row of the top block's measured width.
                        # Column-major with 3 columns puts "Mem Wr", the
                        # shortest, on the second row under the longest.
                        fontsize=TS_LEGEND, ncol=min(len(bot_keys), 3),
                        loc="upper left",
                        mode="expand",
                        bbox_to_anchor=(x0_frac, y_anchor - 1.0, w_frac, 1.0),
                        bbox_transform=ax.transAxes,
                        handlelength=0.42, handleheight=0.80,
                        labelspacing=0.05, columnspacing=0.10,
                        handletextpad=0.10,
                        borderpad=0.05, **dict(LEGEND_KW, borderaxespad=0.0))
    leg_bot.set_zorder(10)
    # the shared border: individual frame edges off, one rectangle around the
    # union of the two white faces
    for L in (leg, leg_bot):
        L.get_frame().set_edgecolor("none")
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    ub = matplotlib.transforms.Bbox.union(
        [leg.get_frame().get_window_extent(rend),
         leg_bot.get_frame().get_window_extent(rend)])
    inv = fig.transFigure.inverted()
    (ux0, uy0), (ux1, uy1) = inv.transform([(ub.x0, ub.y0), (ub.x1, ub.y1)])
    fig.add_artist(matplotlib.patches.Rectangle(
        (ux0, uy0), ux1 - ux0, uy1 - uy0, transform=fig.transFigure,
        fill=False, edgecolor=INK, linewidth=1.2, zorder=12))

    # THE LEGEND BAND: back-solve HEADROOM so the cabinet clears every bar
    # (2026-09-08, with the one-size rule; PLOT_STYLE.md s1b move 4).
    # At FS_D_LEGEND the cabinet is as wide as the plot box, so no bar can sit
    # beside it and the only place left is a band above the top bar.  The band
    # is worth the cabinet's MEASURED height plus LEG_CLEAR_IN, and the row
    # pitch is what pays -- which is why this is solved rather than typed: the
    # cabinet is 3 rows on a Path-1 render, 4 on Path 3 and 5 on the combined
    # preview, and each canvas has its own axes height.
    #   HEADROOM * row = want,  row = ax_h / (base + HEADROOM)
    #   => HEADROOM = want * base / (ax_h - want)
    # Changing the y limits here is safe this late: every bar, strip, value
    # label and group name is placed in DATA units (rows), so they rescale
    # with the pitch, and the x geometry -- the label-fit widths, which are
    # measured in px per ns -- does not depend on the y limits at all.
    # 0.06 -> 0.03 in on 2026-09-08: the daylight under the cabinet is the
    # one part of the band that is pure white, and the band is charged to
    # the row pitch.  0.03 in still prints 0.015 in clear of the top bar.
    LEG_CLEAR_IN = 0.03
    ax_h_in = ax.get_window_extent(rend).height / fig.dpi
    want_in = ub.height / fig.dpi + LEG_CLEAR_IN
    base = Y_TOP_BAR - Y_FLOOR
    assert want_in < ax_h_in * 0.5, (
        f"the legend cabinet is {want_in:.3f} in tall of an {ax_h_in:.3f} in "
        "plot box -- it cannot be given a band, cut an entry (PLOT_STYLE.md "
        "s2: cut the label, never the size)")
    HEADROOM = want_in * base / (ax_h_in - want_in)
    ax.set_ylim(Y_FLOOR, Y_TOP_BAR + HEADROOM)
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    print(f"  legend band: cabinet {ub.width / fig.dpi:.3f} x "
          f"{ub.height / fig.dpi:.3f} in over a "
          f"{ax.get_window_extent(rend).width / fig.dpi:.3f} in plot box -> "
          f"HEADROOM {HEADROOM:.3f} rows, row pitch "
          f"{ax.get_window_extent(rend).height / fig.dpi / (base + HEADROOM):.3f} in")

    # ...and only now the Path-1 / Path-3 divider, on the settled row pitch.
    if boundary:
        _draw_group_rule(fig, ax, bars, ys, boundary[0])

    # A value label wider than its own segment: lift it just ABOVE the bar,
    # in the segment's fill color, instead of letting it spill.  With every
    # segment drawn at its label-fit minimum this is a no-op — kept as a
    # defensive rule for future edits.  Runs after the bars, because a label's
    # width in DATA units depends on the final axes geometry.
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x_lo, x_hi = ax.get_xlim()
    px_per_ns = ax.get_window_extent(rend).width / (x_hi - x_lo)
    # THE MEASURED-TICK DODGE IS GONE with the tick itself (2026-09-03).
    # It existed because the tick was 1.8 pt of ink drawn ON TOP of the digits
    # (zorder 6), so a digit it crossed read as two glyphs -- "18" became
    # "1|8" on InterC W.  No bar carries a tick any more, so a value label
    # only ever has to fit its own segment.
    # THE WORD ON AN UNDIVIDED BAR GOES OUTSIDE WHEN IT NO LONGER FITS INSIDE
    # (2026-09-08, with FS_D_INPLOT digits).  "unexplained" is 1.3 in of ink at
    # the family's in-plot size, so a short undivided block spills it over BOTH
    # ends -- over the left spine and onto the y tick label.  PLOT_STYLE.md s2
    # forbids shrinking it, so it moves: right of the block, left-aligned,
    # where that row is empty.  A block wide enough still carries the word
    # inside, unchanged.  The twin (../../path2/breakdown) carries the same
    # rule; its Path-2 NT W bar is the one that needs it.
    for t, span, y in unexp_labels:
        if t.get_window_extent(rend).width / px_per_ns <= span:
            continue
        t.set_position((span + SEG_PAD_NS, y))
        t.set_ha("left")
        print(f"  '{t.get_text()}' does not fit its {span:.0f} ns block "
              f"-- moved beside it")

    for t, ns_draw, y, spec in seg_labels:
        w_ns = t.get_window_extent(rend).width / px_per_ns
        if w_ns <= ns_draw:
            continue
        # A LEG WHOSE NUMBER IS ALREADY ON ITS BAR DROPS THE LABEL RATHER THAN
        # LIFTING IT (2026-09-03, with the split trips).  The two legs of one
        # round trip print the same digits, and on an over-model bar the
        # measured tick lands inside the RETURN leg (Path 4 InterC R / W in
        # the twin: 22 / 23 ns of slashes over a 47 ns-wide "32"); lifted, that
        # label sat on the legend.  PLOT_STYLE: a label that does not fit is
        # deleted, never shrunk -- and here nothing is lost, the outbound leg
        # of the same bar carries the number.  A label that is the ONLY one
        # with its value on the bar still lifts, as before.
        if sum(1 for tt, _, yy, _ in seg_labels
               if yy == y and tt.get_text() == t.get_text()) > 1:
            t.set_text("")
            continue
        cx = min(max(t.get_position()[0], x_lo + w_ns / 2), x_hi - w_ns / 2)
        # va="baseline", NOT "bottom": "bottom" anchors the text BOX, whose
        # descender space digits never use, so the ink floats ~0.09 of a row
        # higher than asked.  A digit's baseline IS its ink bottom.
        t.set_position((cx, y + BAR_H / 2 + 0.03))
        t.set_va("baseline")
        t.set_color(spec[1])          # the fill color: white would vanish here

    # Fit report for the LEGEND against the bars it sits over (repo rule:
    # legends need MEASURED daylight, not just non-overlap).  A row is CLEAR if
    # the legend frame and that row's bar rectangle do not intersect, and the
    # daylight reported is the distance along whichever axis they are apart on
    # (the larger of the two, since either one alone is enough to separate
    # them).  Reports inches on the design canvas; divide by ~2 for the printed
    # figure, since it is included at ~0.5 scale.
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    lb = matplotlib.transforms.Bbox.union(
        [leg.get_frame().get_window_extent(rend),
         leg_bot.get_frame().get_window_extent(rend)])
    # THE ROW ENDS AT THE BAR (2026-09-03).  From 2026-08-19 to that date the
    # right edge of the row was an end label, and this pass had to blank the
    # labels the legend covered; with the labels gone the bar's own drawn
    # length is the whole row and there is nothing to drop.
    x_lo_, x_hi_ = ax.get_xlim()
    px_per_ns_ = ax.get_window_extent(rend).width / (x_hi_ - x_lo_)
    print(f"  longest bar: {max(b['drawn'] for b in bars):.0f} axis ns "
          f"of {x_hi_:.0f}")
    ok = True
    for b, y in zip(bars, ys):
        yb = ax.transData.transform((0, y))[1]
        half = abs(ax.transData.transform((0, y + BAR_H / 2))[1] - yb)
        end_px = ax.transData.transform((b["drawn"], y))[0]
        h_in = (lb.x0 - end_px) / fig.dpi          # legend starts right of bar
        v_in = (lb.y0 - (yb + half)) / fig.dpi     # legend sits above the row
        gap_in = max(h_in, v_in)
        axis = "horizontal" if h_in >= v_in else "vertical"
        ok = ok and gap_in > 0
        print(f"  legend vs {label(b):<21} {gap_in:+.3f} in {axis} daylight on "
              f"the design canvas ({gap_in / 2:+.3f} in printed) -> "
              f"{'FITS' if gap_in > 0 else 'OVERLAPS'}")
    if not ok:
        print("  ^^ legend OVERLAPS a bar -- fix it with ncol / TS_LEGEND / "
              "BAR_H, never by moving the canvas (PLOT_STYLE.md s1b)")

    # Fit report for the two-line y tick labels.  The clearance is the INK of
    # the two-line block against the row pitch: glyph extents from TextPath on
    # the real font plus the renderer's live baseline gap at the final
    # linespacing.  Not the line-box bbox, which carries ascender/descender
    # slack the ink never uses and cries wolf.
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    y_lo, y_hi = ax.get_ylim()
    row_in = ax.get_window_extent(rend).height / (y_hi - y_lo) / fig.dpi
    g1 = ax.text(0, 0, "Intra", fontsize=TS_Y_TICK, linespacing=Y_LABEL_LS)
    g2 = ax.text(0, 0, "Intra\nC", fontsize=TS_Y_TICK,
                 linespacing=Y_LABEL_LS)
    fig.canvas.draw()
    gap_in = (g2.get_window_extent(rend).height
              - g1.get_window_extent(rend).height) / fig.dpi
    g1.remove()
    g2.remove()
    fp = FontProperties(family=["Inter", "DejaVu Sans"], size=100)
    max_ink_in = 0.0
    for lab in ax.get_yticklabels():
        lines = lab.get_text().split("\n")
        bbs = [TextPath((0, 0), ln, prop=fp).get_extents() for ln in lines]
        # gap_in was measured at TS_Y_TICK pt, so it converts to em with
        # 72/TS_Y_TICK — dividing by the TextPath size 100 instead under-
        # reports the block by the gap.
        ink_em = (bbs[0].y1 / 100 + max(0.0, -bbs[1].y0 / 100)
                  + gap_in * 72 / TS_Y_TICK)
        max_ink_in = max(max_ink_in, ink_em * TS_Y_TICK / 72.0)
    left_in = (ax.get_window_extent(rend).x0
               - min(t.get_window_extent(rend).x0
                     for t in ax.get_yticklabels() if t.get_text())) / fig.dpi
    room = row_in - max_ink_in
    print(f"  y labels (2 lines, 0 deg): left margin {left_in:.3f} in, "
          f"row pitch {row_in:.3f} in, ink {max_ink_in:.3f} in -> "
          f"neighbour clearance {room:+.3f} in -> "
          f"{'FITS' if room >= 0 else 'OVERLAPS'}")

    # THE GROUPING REPORT (2026-09-08).  "It fits" is not the property a
    # two-line tick label needs.  A reader groups the two lines of ONE name by
    # PROXIMITY, so the white INSIDE a label must be visibly smaller than the
    # white BETWEEN two labels; when the inequality flips, seven names read as
    # one fourteen-line column and nothing overlaps while it happens.  The
    # clearance line above cannot see that -- it compares one block against the
    # pitch and reported +0.016 in ("FITS") on the render where the inversion
    # was worst.
    # Measured on the INK, from the same TextPath extents and the same live
    # baseline hop the clearance uses:
    #   intra = hop - descent(line 1) - ascent(line 2)          inside a name
    #   inter = (row - hop) - descent(last line) - ascent(next) between names
    # and gated on the ratio, not on "> 0".
    hop_in = gap_in                       # the live baseline hop, inches
    em_in = TS_Y_TICK / 72.0

    def _asc(s):
        return TextPath((0, 0), s, prop=fp).get_extents().y1 / 100.0 * em_in

    def _desc(s):
        return max(0.0, -TextPath((0, 0), s, prop=fp).get_extents().y0) / 100.0 * em_in

    blocks = [t.get_text().split("\n") for t in ax.get_yticklabels()
              if t.get_text()]
    intra = [hop_in - _desc(b[0]) - _asc(b[1]) for b in blocks if len(b) > 1]
    inter = [(row_in - hop_in) - _desc(a[-1]) - _asc(b[0])
             for a, b in zip(blocks, blocks[1:])]
    if intra and inter:
        ratio = min(inter) / max(intra) if max(intra) > 0 else float("inf")
        verdict = ("GROUPS" if ratio >= GROUP_RATIO
                   else ("INVERTED" if ratio < 1.0 else "WEAK"))
        print(f"  y label grouping: intra {min(intra):+.3f}..{max(intra):+.3f} in, "
              f"inter {min(inter):+.3f}..{max(inter):+.3f} in -> "
              f"worst inter/intra {ratio:.2f} (want >= {GROUP_RATIO}) -> {verdict}")
        assert min(intra) >= INTRA_FLOOR_IN, (
            f"the two lines of a y tick label close to {min(intra):.4f} in -- "
            f"under the {INTRA_FLOOR_IN} in no-touch floor; raise Y_LABEL_LS")
        assert ratio >= GROUP_RATIO, (
            f"y tick labels do not GROUP: the white inside a name "
            f"({max(intra):.3f} in) is not {GROUP_RATIO}x smaller than the "
            f"white between two names ({min(inter):.3f} in), so the column "
            f"reads as one block of lines. Buy row pitch (margins, the legend "
            f"band) or tighten Y_LABEL_LS -- never the type size "
            f"(PLOT_STYLE.md s1b / s2)")

    if annotated:
        title = fig.text(0.03, 1.0 - 0.05 / fig_h,
                         "Read-latency breakdown, dirty holder — four topologies",
                         fontsize=TS_TITLE, color=INK, fontweight="semibold",
                         ha="left", va="top")
        foot = fig.text(0.03, 0.012,
                 "* CXL Cross 168 = (S1.S1_S.CXL_R-nc 310) − (HMC Lkup 120) − (TOR Insertion 22), run-internal;\n"
                 "  canon event-14 220 folds in an E-holder on-die snoop + this terminal visit.\n"
                 "  HMC Lkup 120 = the device self-hit endpoint; HMC Fill 127 = shared − nc, the install;\n"
                 "  UPI = canon 64; Snp 38 = canon event-21 T_edwn, on all four bars.\n"
                 "  The core pipeline stall (22) and the L1/L2 lookup (3) are excluded from the bar AND from\n"
                 "  the total: 89→64, 477→474, 151→126, 617→614 (not drawn).\n"
                 "  Every CHA visit does the snoop-filter and the LLC-data lookup in ONE pass (canon 22 ns), drawn\n"
                 "  as the LDir Lkup strip under the segment. The strip has no duration of its own; never quote\n"
                 "  LDir Lkup as 22 ns -- 22 is the whole visit.  GDir / HitMe / RDir are strips too.\n"
                 "  STATISTIC: the host bars are the median of per-op TSC samples; the device bars are per-BATCH\n"
                 "  MEANS — the generator times 64 lines as one task and reports cycles/64.\n"
                 "  Runs: results/cacheline_state_lat_20260615_new_s_construction (Path 1),\n"
                 "        log/fwd_hitme_breakdown/20260828_0630 (Path 3)",
                 fontsize=TS_FOOT, color=INK2, va="bottom")

        # TS_TITLE and TS_FOOT are CEILINGS, not sizes.  Both are width-bound
        # on a 6.6 in canvas.  Shrink whatever does not fit; an overrunning
        # footnote is worse than a small one.  The clean render — the one the
        # paper uses — has neither.
        fig.canvas.draw()
        rend = fig.canvas.get_renderer()
        for artist, box_h in ((title, title_h), (foot, foot_h)):
            bb = artist.get_window_extent(rend)
            avail_w = FIG_W - bb.x0 / fig.dpi - 0.06
            k = min(avail_w / (bb.width / fig.dpi),
                    (box_h - 0.04) / (bb.height / fig.dpi), 1.0)
            if k < 1.0:
                artist.set_fontsize(artist.get_fontsize() * k)

    # PLOT_STYLE.md s1b: the canvas is frozen and the pair shares one height.
    # Asserted, not trusted - a hand edit to either script would otherwise
    # drift the pair apart with nothing to catch it.
    if not annotated:
        # THE WIDTH IS FROZEN ON EVERY RENDER -- that is what keeps the LaTeX
        # include scale, and therefore every printed type size, constant.
        assert round(FIG_W, 4) == FIG_W_DESIGN, (
            f"canvas width {FIG_W} in != the frozen {FIG_W_DESIGN} in "
            f"(PLOT_STYLE.md s1b)")
        # EVERY PAPER RENDER IS THE FROZEN CANVAS.  The combined preview is
        # not a paper figure and is exempt -- see the module docstring.
        if not combined:
            # since 2026-09-04 the paper render's height is the float's, per
            # path (PAPER_H_IN), not the pair's 3.55 in
            assert round(fig_h, 4) == PAPER_H_IN[path], (
                f"canvas {FIG_W} x {fig_h} in != the float-derived "
                f"{FIG_W_DESIGN} x {PAPER_H_IN[path]} in for Path {path} "
                f"(PAPER_H_IN; PLOT_STYLE.md s1b)")
        # the pitch a frozen canvas gives THIS bar count, measured; the twin
        # must land on the same number for the same count
        want = PAPER_ROW_IN.get(path)
        if want is not None:
            assert abs(row_in - want) <= ROW_TOL_IN, (
                f"row pitch {row_in:.3f} in is {abs(row_in - want):.3f} in off "
                f"the measured {want} in for {len(bars)} bars -- this render "
                f"would not print at the same bar thickness as the twin's")

    # No label may leave the canvas.  matplotlib clips silently and writes a
    # PDF with half an axis title in it, so this is checked, not trusted
    # (PLOT_STYLE.md s6 / paperstyle.ink_overflow).
    over = ink_overflow(fig)
    print(f"  ink_overflow: {len(over)} item(s)"
          + ("" if not over else f" -- {over}"))
    assert not over, f"text ink leaves the canvas: {over}"

    fig.savefig(out_path, dpi=300)
    plt.close(fig)
    print(f"wrote {out_path}")
    return wide


def write_data_csv(bars, wide):
    os.makedirs(HERE / "data", exist_ok=True)
    p = HERE / "data" / "path1_segments.csv"
    with open(p, "w", newline="") as fh:
        w = csv.writer(fh)
        # measured_* = the bar's measured total = measured_full_* - dropped_ns
        # (dropped = the core-stall + L1/L2 buckets, removed 2026-08-13).  TWO
        # OF EACH on the Path-3 bars: one bar stands for two measured runs
        # (--m-construct dram and fwd), and the two numbers are carried side by
        # side rather than averaged -- the drawn bar is the shared MODEL, not
        # either measurement.  The HitMe columns are EMPTY on the Path-1 bars,
        # and that is a fact about the run, not a gap in the freeze: their
        # holder is on the home socket, so no HitMe entry is ever consulted and
        # there is no second regime to measure.
        # drawn_ns = the RENDERED segment width: every segment carries
        # max(ns, label-fit minimum), which can differ from ns on any bucket.
        # parallel = 1 marks a strip.  All are drawn and none is summed into
        # model_total.  NEITHER ns NOR drawn_ns MEANS A DURATION on such a row:
        #   ns       the model quantity the strip shadows, unchanged -- gdir 67
        #            (the canonical home memory access), uncore/hitme the visit
        #            they ride in, rdir the Snp bundle.  These are what a
        #            sentence may quote.
        #   drawn_ns the SPAN the strip covers, in drawn axis ns.  A POSITION,
        #            not a duration -- a reader must not measure a strip
        #            against the x axis, which is why none carries a number.
        # source_run says which run each bar's MEASURED total came from; the
        # model segments are shared and agree across the two runs (asserted in
        # load_fwd_bars).
        # tor_res_ns / tor_res_at (2026-09-03): the measured TOR residency the
        # end label prints, and the class + CHA it was read at; empty = not
        # drawn.  tor_res_ns is the RENDERED string, so it rounds and packs a
        # Path-4 pair into one field with an en dash; tor_res_req_ns and
        # tor_res_home_ns beside it are the raw floats, which is what an
        # analysis should read.  data/tor_residency.csv is the full record,
        # gates included, and data/provenance_tor.json names the run.
        w.writerow(["bar", "path", "corner", "frame", "source_run", "bucket",
                    "ns", "drawn_ns", "parallel", "model_total",
                    "measured_gdir", "residual_gdir",
                    "measured_hitme", "residual_hitme", "dropped_ns",
                    "measured_full_gdir", "measured_full_hitme",
                    "tor_res_ns", "tor_res_req_ns", "tor_res_home_ns",
                    "tor_res_at", "tor_res_run"])
        for b in bars:
            # AN UNDIVIDED BAR DRAWS NO SEGMENT, so every drawn_ns on it is
            # empty (2026-09-03).  The rows stay -- the model is still the
            # record, and re-drawing the split is one constant away -- but
            # drawn_ns must never claim a width the figure does not show.
            # The bar's own drawn span is its measured total, which is the
            # measured_gdir column.
            undivided = b["opcode"] in UNEXPLAINED_OPCODES
            # wide.get, not wide[]: a PARTIAL render (--path 1 / --path 3
            # alone) never draws the other half's buckets, so their drawn
            # width is unknown and the column is left EMPTY rather than
            # invented.  The `drawn` column above is already NaN in that case,
            # for the same reason.  Fixed 2026-09-03; before it, --path 1
            # raised KeyError 64.0 (no UPI segment in a Path-1-only render)
            # AFTER writing the figure, so the PDF was fine and the freeze was
            # simply not rewritten.
            rows = [(k, ns,
                     ("" if undivided or ns not in wide
                      else f"{wide[ns]:.0f}"), 0)
                    for k, ns in b["segs"]]
            # strip rows (parallel=1): every strip starts at the MIDDLE of the
            # drawn TOR segment, so LDir and HitMe span half of it and GDir
            # spans that half plus half of UPI; RDir spans the first half of
            # the Snp segment.
            # half(ns) is the strip SPAN in drawn axis ns, and it is empty
            # when this invocation never drew that bucket -- the same
            # partial-render rule as the segment rows above.
            def half(*keys):
                if undivided or any(k not in wide for k in keys):
                    return ""
                return f"{sum(wide[k] for k in keys) / 2.0:.0f}"
            tor = dict(b["segs"])["tor"]
            rows += [("uncore", tor, half(tor), 1)]
            if b["strips"]:
                upi = dict(b["segs"])["upi"]
                snp = dict(b["segs"])["snp"]
                rows += [("hitme", tor, half(tor), 1),
                         # half of TOR plus the whole OUTBOUND UPI leg (the
                         # trips are split; the leg is the old RTT's half)
                         ("gdir", b["gdir_ns"],
                          "" if (tor not in wide or upi not in wide)
                          else f"{wide[tor] / 2.0 + wide[upi]:.0f}", 1),
                         # rdir shadows the Snp bundle it rides in; its ns is
                         # that bundle's 38, NOT a lookup duration (the pass
                         # exposes ~0 ns -- the 2026-09-01 retraction).
                         ("rdir", snp, half(snp), 1)]
            # D8d: the Mem Wr strip under a WOWrInvF bar.  ns is the canon 50
            # it shadows; drawn_ns the span from the end of Snp to the middle
            # of the second CXL Cross (Path 1) / from the end of the GDir
            # Update to the end of the push (Path 3, D8i), a POSITION, never
            # a duration.  Empty on a partial render that
            # never drew the bar, like every other drawn_ns.
            for k, ns in b.get("par", []):
                rows += [(k, ns, b.get("par_span", {}).get(k, ""), 1)]
            for key, ns, drawn, par in rows:
                w.writerow([label(b), b["path"], b["corner"], b["frame"],
                            SOURCE_RUN[label(b)], key,
                            f"{ns:.0f}", drawn, par,
                            f"{b['model']:.0f}",
                            f"{b['meas']['GDir']:.0f}",
                            f"{b['resid']['GDir']:+.0f}",
                            f"{b['meas']['HitMe']:.0f}"
                            if "HitMe" in b["meas"] else "",
                            f"{b['resid']['HitMe']:+.0f}"
                            if "HitMe" in b["resid"] else "",
                            f"{b['dropped_ns']:.0f}",
                            f"{b['meas_full']['GDir']:.0f}",
                            f"{b['meas_full']['HitMe']:.0f}"
                            if "HitMe" in b["meas_full"] else "",
                            tor_res_text(label(b)).strip(" []"),
                            *_tor_res_cols(label(b)),
                            TOR_RES[label(b)][1] if label(b) in TOR_RES else "",
                            TOR_RES_RUN if label(b) in TOR_RES else ""])
    print(f"wrote {p}")


def main():
    # Inter Medium (weight 500) everywhere, per PLOT_STYLE.md s2.  The fallback
    # is explicit: if Inter is not installed the figure silently comes out in
    # DejaVu Sans, which is a different width and re-flows every label.
    #   sudo apt install fonts-inter   (or unzip the rsms/inter release into
    #   ~/.local/share/fonts and run fc-cache -f)
    plt.rcParams["font.family"] = ["Inter", "DejaVu Sans"]
    plt.rcParams["font.weight"] = "medium"
    plt.rcParams["axes.labelweight"] = "medium"
    plt.rcParams["axes.titleweight"] = "medium"
    # USENIX rejects Type 3; 42 embeds the TrueType outlines instead
    plt.rcParams["pdf.fonttype"] = 42
    plt.rcParams["ps.fonttype"] = 42

    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--path", default="all", choices=["all", "both", "1", "3"],
                    help="'all' (default) renders the combined figure AND the "
                         "two per-path ones; 'both' only the combined; '1' / "
                         "'3' only that half")
    a = ap.parse_args()
    want = {"all": [(1, 3), (1,), (3,)], "both": [(1, 3)],
            "1": [(1,)], "3": [(3,)]}[a.path]

    # drawn = the rendered bar length (every segment carries max(its model
    # value, its label-fit minimum)).  Known only after the first draw, so the
    # table prints after the renders.
    wide, combined = None, None
    for paths in want:
        bars = all_bars(paths)
        stem = ("path1_latency_breakdown" if len(paths) == 2
                else f"path1_latency_breakdown_p{paths[0]}")
        print(f"\n=== {stem}: {len(bars)} bars ===")
        # PNG + PDF only (user 2026-08-20): the annotated render is no longer
        # emitted; draw(..., annotated=True) still works if it is ever wanted.
        for ext in ("png", "pdf"):
            wide = draw(bars, HERE / f"{stem}.{ext}", annotated=False,
                        combined=len(paths) == 2)
        if len(paths) == 2:
            combined = bars

    # THE CSV AND THE AUDIT TABLE ALWAYS COVER ALL EIGHT BARS, whatever --path
    # rendered: data/path1_segments.csv is the figure's frozen account, not a
    # log of the last render.
    if combined is None:
        combined = all_bars((1, 3))
        for b in combined:
            b.setdefault("drawn", float("nan"))
    print(f"\ndropped from every bar: {' + '.join(DROPPED)}")
    # THE BOOKKEEPING TABLE (work order rule 2: print it before the figure is
    # believed).  ONE model per bar; ONE measurement on every bar except the
    # two Path-3 READ bars, which stand for two --m-construct regimes at once.
    # A "-" in the HitMe columns means no HitMe entry is ever consulted on that
    # bar: its holder is on the home socket, or it is a write bar.
    print(f"{'bar':<21}{'path':>5}{'full':>6}{'drop':>6}{'meas':>6}"
          f"{'model':>7}{'resid':>7}{'drawn':>7}{'meas@H':>8}{'res@H':>7}  "
          f"source of measured")
    for b in combined:
        h = (f"{b['meas']['HitMe']:>8.0f}{b['resid']['HitMe']:>+7.0f}"
             if "HitMe" in b["meas"] else f"{'-':>8}{'-':>7}")
        print(f"{label(b):<21}{b['path']:>5}{b['meas_full']['GDir']:>6.0f}"
              f"{b['dropped_ns']:>6.0f}{b['meas']['GDir']:>6.0f}"
              f"{b['model']:>7.0f}{b['resid']['GDir']:>+7.0f}"
              f"{b['drawn']:>7.0f}{h}  {SOURCE_RUN[label(b)]}")
    # per-segment account for the four write bars, the one thing the read bars
    # already have a settled table for and the write bars do not
    print("\nwrite bars, segment by segment.  `unexplained` = measured - "
          "model, the block drawn unnamed and hatched at the end of the bar\n"
          "(Dev Data Push 56 is IN the model on the device bars since "
          "2026-09-02; InterD ItoMWr is its anchor, so its 0 is by\n"
          "construction);\n"
          "the CSV's residual_gdir column keeps the figure's long-standing "
          "sign, model - measured, so the two differ only in sign:")
    for b in combined:
        if b["kind"] != "W":
            continue
        segs = "  ".join(f"{BUCKET[k][0]} {ns:.0f}" for k, ns in b["segs"])
        par = "  ".join(f"[{BUCKET[k][0]} {ns:.0f} strip]"
                        for k, ns in b.get("par", []))
        print(f"  {label(b):<21} {segs}  {par}")
        print(f"  {'':<12} model {b['model']:.0f}  measured "
              f"{b['meas']['GDir']:.0f}  unexplained "
              f"{b['meas']['GDir'] - b['model']:+.0f}  "
              f"({b['meas_full']['GDir']:.0f} full - {b['dropped_ns']:.0f})")
    write_data_csv(combined, wide)


if __name__ == "__main__":
    main()
