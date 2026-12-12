#!/usr/bin/env python3
"""gdir_lat_breakdown - what a read costs when NOBODY holds the line, four bars.

The memory half of the two-panel breakdown pair.  Its twin,
../../path1/breakdown, draws the same four topologies for
a line a CORE holds dirty; this figure draws them for a line nobody holds, so
the home's snoop filter misses and the home must READ MEMORY.  Same canvas,
same x axis, same bucket colours, same label rules, so a bar here may be
compared with the bar of the same name there.

THE FIGURE IS A CONTRAST BETWEEN TWO HALVES, split by a dashed rule
(re-cut 2026-09-01, user: "下面两个 bar 换成 path4"; the upper half is Path 2,
not Path 3 -- "gdir_lat_breakdown.png 是 path2 path4", same day):

    Path 2   the home is the requester's OWN socket.  One CHA visit, then the
             memory read.
    Path 4   the home is the FAR socket.  The request lands at the requester's
             own CHA first, crosses UPI, and opens a SECOND TOR transaction at
             the home before the same memory read.

FOUR BARS, host before device inside each half:

    Path 2   IntraC     S1.S1_R           host TSC frame
             InterD     S1.CXL_R-shared   device (400 MHz) frame
    Path 4   InterC     S0.S1_R           host TSC frame
             InterC/D   S0.CXL_R-shared   device (400 MHz) frame

A bar name says WHICH CROSSINGS ARE IN THE BAR: IntraC crosses nothing, InterC
crosses UPI to the far home, InterD crosses CXL to the device requester, and
InterC/D crosses both.  All four are on the paper's requester->home axis, so
unlike the two dirty-holder bars this figure used to carry, a label here means
what it means everywhere else in the paper.
A REPEATED-LABEL CUT WAS DRAWN AND REVERTED on 2026-09-01: both halves briefly
read InterC / InterC/D, with the Path number carrying near-vs-far.  The user
took it back the same day -- "这 2 个图的 y 轴应该还是 intraC interD interC
interCD" -- so the four names are distinct again.

WHAT MOVED OUT (2026-09-01, user request).  This figure used to draw the two
dirty-holder bars S1.S0_M.S1_R and S1.S0_M.CXL_R-shared under the rule, with
the home's memory access demoted to a strip under them.  Those two bars, the
GDir / HitMe / RDir strips they carried and the whole August
fwd_hitme_breakdown freeze (extract_fwd_data.py, data/fwd_segments.csv,
data/fwd_result.csv, data/provenance.json) are now in the twin's directory.
The split between the two panels is the mechanism: a forwarded read there, a
memory read here.  Consequence for this file: GDir Lkup is ALWAYS an in-bar
segment now -- with nobody to forward the line, the memory access is what
returns the data and it is on the critical path in every one of these four
bars.  The only strip left is the green LDir one.

NOTHING IS DERIVED IN THIS FILE.  Every segment, model, measured total and
residual is read from data/i_segments.csv, which freeze_i_bars.py froze from
results/cacheline_state_lat_20260615_new_s_construction (data/provenance_i.json).
One bookkeeping per number, so the figure and the results document cannot drift
apart.  Re-freeze with freeze_i_bars.py.

EVERY LOOKUP IS DRAWN PARALLEL, NOT IN SERIES (re-cut 2026-09-01).  The 22 ns
segment is named TOR Insertion -- the request-class CHA visit (mesh in, queue,
a TOR entry, the pipeline pass) -- and the lookup that resolves inside that
visit hangs under it as a thin strip, starting at the segment's middle.  It is
a SPAN, not a duration: it marks WHEN the tag/SF pass resolves, never how long
it takes, it carries no number, and it must not be read against the x axis.  It
is never added to the model.

The Path-4 bars carry TWO TOR Insertion segments and therefore TWO strips, and
THE TWO ARE DIFFERENT STRUCTURES (user 2026-09-01: "path4 的后一个 ldir lkup
改成 rdir lkup").  The first visit is at the requester's own socket, so its
pass is the LOCAL directory, drawn in the LDir green.  The second is at the
home one socket over, so its pass is the REMOTE one, drawn in the lighter RDir
green -- the same hex the twin gives its own RDir strip, so one name reads as
one structure across the pair.  A Path-2 bar has a single visit and keeps the
green strip alone.

That second insertion is the figure's own claim about what a far home costs:
only a REQUEST crossing pays a far-end TOR insertion (a snoop does not -- see
the twin, where the holder socket's CHA pass rides IPQ at ~0 exposed ns).

GDir Lkup IS THE WHOLE HOME MEMORY SERVICE, not the price of a directory
lookup: the M2M entry, the memory-controller scheduling, the DRAM media read
and the two in-memory directory bits, which is one event because those bits
ride the same DRAM access.  It is drawn at the platform's canonical 67 ns on
all four bars and the difference lands in the residual; do NOT tune it per bar,
that would make the model a fit to its own data.  What each path actually
exposed (the I corner minus its S-state twin in the same run) is 70 / 51 /
100 / 55 -- a far home hides ~16 ns of it behind the UPI leg, and the near-home
device bar pays ~30 ns more, which is the already-closed device-DRAM residual
(the mesh route to the fixed CXL-bridge tile).

WHICH STATISTIC - the same caveat as the twin.  The two host bars are true
medians of per-op TSC samples; the two device bars come from
dev_measure_page(), which times a 64-line batch as ONE serialized task and
returns cycles/64, so every device sample is already an arithmetic MEAN.  The
two frames may share a ns axis and may never be subtracted.

Outputs (this directory): gdir_lat_breakdown.{png,pdf},
data/segments_drawn.csv.

Usage:  python3 plot_gdir_lat_breakdown.py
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
DATA = HERE / "data" / "i_segments.csv"
DATA_W = HERE / "data" / "i_write_segments.csv"      # the four write bars
FRAME = {"S1.S1_R": "host TSC", "S1.CXL_R-shared": "device clock",
         "S0.S1_R": "host TSC", "S0.CXL_R-shared": "device clock",
         "S1.S1_W": "host TSC", "S0.S1_W": "host TSC",
         # the RdOwn read bars (user 2026-09-03)
         "S1.CXL_R-owned": "device clock", "S0.CXL_R-owned": "device clock"}
# D8c (2026-09-02): three device write corners per path, one per D2H opcode.
for _home in ("S1", "S0"):
    for _hint in ("nc_push", "nc", "owned"):
        FRAME[f"{_home}.CXL_W-{_hint}"] = "device clock"
SOURCE_RUN = "cacheline_state_lat_20260615_new_s_construction"

# ── palette ─────────────────────────────────────────────────────────────────
# ONE FAMILY FOR THE WHOLE PAPER (adopted 2026-08-27, user: "配色和样式和
# path1对齐").  This figure is the twin of
# ../../path1/breakdown and every bucket it shares with
# that figure takes path1's hex VERBATIM, with path1's own three-group
# encoding:
#
#     purple #7b4b94   TOR Insertion   the request-class CHA visit
#     green  #468f63   LDir Lkup       the tag/SF lookup inside that visit
#     warm pair        the two CROSSINGS
#       gold #bd8a20     UPI Cross
#       red  #924239     CXL Cross   (the dominant leg, so it takes the dark one)
#     blue pair        the device HOST-MEMORY CACHE, one structure, two visits
#       deep  #236292    HMC Lkup
#       light #4c96d1    HMC Fill
#
# THE SEVENTH BUCKET IS THIS FIGURE'S ALONE, and it stays charcoal.  GDir Lkup
# is the home's DRAM read on an SF miss - the memory pipeline, i.e. a different
# class of structure from the three families above - and a neutral is what says
# so.  Re-checked against the others on 2026-08-27 with the dataviz skill's
# validate_palette.js (--mode light --pairs all) rather than assumed:
#
#   its two REAL adjacencies in the bars both PASS with room.  The segment sits
#   between the purple TOR Insertion and the light-blue HMC fill:
#     #55534e vs #468f63   CVD dE 15.0 (deutan), normal 17.7
#     #55534e vs #4c96d1   CVD dE 23.0 (deutan), normal 24.2
#     #55534e vs #7b4b94   normal 14.1, deutan 11.2 (tritan 5.5, recorded)
#
#   as a SIX-COLOUR SET it fails two checks, and both are recorded rather than
#   fixed because no sixth colour fixes them.  The chroma floor is failed by a
#   neutral by definition (C 0.008).  All-pairs CVD is failed against the red
#   CXL Cross, dE 3.2 protan / 11.3 normal.  A grid search over the whole hue
#   circle (H 0-340 step 20, L 0.46-0.70, C 0.10-0.14) found exactly ONE sixth
#   colour that clears both: a light pink #da7d9b at L 0.70 - outside this
#   family's 0.48-0.666 lightness band, and white digits on it read 2.84:1,
#   below the gold's 3.08:1 which path1 already calls the one to watch in
#   print.  Trading the legibility of the number inside every segment for a
#   legend-matching edge case is the wrong trade.
#
#   What relieves the charcoal-vs-red pair: they are NEVER adjacent (the TOR
#   Insertion segment separates them on both device bars, and the red does not
#   appear on either host bar), they differ 168 ns against 67 in drawn length,
#   each carries its value in white inside a flat block with a 1.2 pt white
#   separator, and the legend is a bordered box with the name spelled out.
#
# NOTE the charcoal is also this float's panel (b) colour, for the Dev->HDM
# rule in ../path2_bw_saturation.  Different panel, different mark, and both
# are named where they are drawn; caption.tex records it.
#
# TEXT ON FILL IS WHITE ON EVERY SEGMENT, path1's rule since 2026-08-25.  It
# used to be picked per bucket by contrast here, which put black digits on the
# light fills and white on the dark ones - five segments of one bar carrying
# two ink colours, which reads as two objects.  White on the seven measures
# 6.86 (red) / 6.49 (deep blue) / 7.68 (charcoal) / 6.41 (purple) / 3.91
# (green) / 3.19 (light blue) / 3.08 (gold) against #ffffff; all clear 3:1,
# and the gold is the weakest and the one to watch in print.
INK2 = "#52514e"
MUTED = "#898781"
BASE = "#c3c2b7"

BUCKET = {
    # key: (label for legend, fill, hatch, text-ink-on-fill)
    "frame":  ("Core Stall", "#eceae4", "//", INK2),
    "fe":     ("L1/L2 Lkup", "#eceae4", None, INK2),
    "upi":    ("UPI Cross", "#bd8a20", None, "white"),
    # THE 22 ns SEGMENT'S REAL NAME (renamed 2026-09-01, user; it was "LDir
    # Lkup" and before that the family's oldest bucket).  The canon 22
    # (T_llc, r_llc - r_l2) is the price of a REQUEST-CLASS CHA VISIT: the
    # mesh hop in, the queue, a TOR entry of the request's own, the pipeline
    # pass, and data service on a hit.  It was never the price of the SF/LLC
    # LOOKUP inside that pass -- event 2's closure carries a ~14 ns mesh swing
    # inside the ~23, and an SRAM tag read is single-digit ns.  The lookups
    # are therefore STRIPS under this segment: they happen, they order, they
    # never take length.  Full argument and the measured control: the twin's
    # log.md 2026-09-01.
    # COLOUR #7b4b94 -- the retired RDir purple, reused ON PURPOSE: same hue
    # for the same "a 22 ns CHA visit" family, and the same name+colour in
    # both breakdown figures.  Re-validated 2026-09-01 with check_palette.py
    # on its REAL edges in this figure:
    #   tor|upi 28.1 worst-CVD / link|tor 14.4 normal, 11.4 protan (tritan
    #   7.7, recorded not fixed) / tor|gdir 14.1 normal, 11.2 deutan (tritan
    #   5.5, recorded) / tor over its green strip 23.8/14.0.
    # The canonical validator does not gate on tritan (the accepted six-colour
    # path1 set reads 3.1 tritan on gold-pink under this checker), and every
    # segment carries its number in white (6.41:1 on this fill) with 1.2 pt
    # white separators.  The all-pairs tor-vs-hmc_rd 1.8 protan is the SAME
    # recorded pair this figure has carried since the colour was RDir's --
    # the two are never adjacent (CXL red always between them).
    "tor":    ("TOR Insertion", "#7b4b94", None, "white"),
    # STRIP-ONLY since 2026-09-01: the local directory (CHA tag/SF) lookup,
    # drawn under the second half of the TOR Insertion visit it happens
    # inside.  Green as always; it just no longer takes bar length.  ONE PER
    # VISIT, and on a Path-4 bar only the FIRST visit is local -- see `rdir`.
    "uncore": ("LDir Lkup", "#468f63", None, "white"),
    # THE SECOND VISIT'S LOOKUP ON A PATH-4 BAR (user 2026-09-01: "path4 的后
    # 一个 ldir lkup 改成 rdir lkup").  A far home means the request pays two
    # TOR insertions, and they are not the same structure: the first is at the
    # requester's OWN socket, so its tag/SF pass is the LOCAL directory, and
    # the second is at the home one socket over, so its pass is the REMOTE
    # one.  Drawing both green said they were one structure.  The Path-2 bars
    # have a single visit and keep the green strip alone.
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
    # waiting for nothing more.  Priced ONCE, on the twin panel's anchor bar
    # (S1.S1_M.CXL_W-nc_push: 407 - 3 - 348 = 56, extract_write_data.py) and
    # re-derived + asserted by freeze_i_bars.py; on this figure's two device
    # write bars it is a test, and what each leaves is the residual block.
    # ITS OWN BLUE, FLAT, NO HATCH (user 2026-09-02, third round: "颜色换一个，
    # 也是蓝色系，和另两个 hmc 不一样。不要加斜杠").  #4956fa, OKLCh L 0.55 /
    # C 0.24 / H 272: a royal blue beside the family's two steel-blue steps,
    # and the calmest blue that clears both validator floors against this
    # figure's ten colours -- worst normal 17.2 (vs HMC Lkup), worst CVD 15.1
    # (vs HMC Fill), white digits 5.3:1.  Nothing under C 0.24 keeps normal
    # dE >= 15 against BOTH HMC blues.  Same hex in the twin; search and
    # numbers in the twin's log.md 2026-09-02 third round and PLOT_STYLE.md sC4.
    "push":   ("Dev Data Push", "#4956fa", None, "white"),
    # the CXL crossing takes the DARK warm slot: it is the dominant leg of
    # both device bars, and a dark block is what says so.
    "link":   ("CXL Cross", "#924239", None, "white"),
    # THE ONE BUCKET THE TWIN DOES NOT DRAW IN A BAR: the home's DRAM read on
    # an SF miss.
    # NAME (user decision 2026-08-21, renamed from "DRAM Read"): "GDir Lkup" =
    # the GLOBAL directory lookup, the deliberate counterpart of the twin's
    # "LDir Lkup" = the LOCAL directory (the CHA tag/SF) lookup.  The pair L/G
    # is the figure family's own vocabulary; the float's label fig:chara-gdir
    # was already written for it.  THE NAME IS HALF RHETORIC AND EVERY CITING
    # SENTENCE MUST SAY SO: the segment is the whole home memory service (M2M
    # entry + iMC scheduling + DRAM media read + the directory read), and the
    # DIRECTORY part of it is 0 ns INCREMENTAL -- the two bits ride the same
    # DRAM data/ECC access and no corner on this platform performs a
    # directory-only DRAM read (event_latency.md §5 row 7-10).  Never write
    # "a global directory lookup costs 67 ns".  Scope: host-DRAM homes only;
    # an HDM line has no host-side in-ECC directory (CXL spec A.3.1).
    # IN THE BAR ON ALL FOUR BARS since 2026-09-01.  It was drawn two ways
    # while this figure also carried dirty-holder bars -- in the bar where the
    # memory access returns the data, a strip where it does not.  Those bars
    # moved to the twin and took the strip form with them; here the access is
    # always on the critical path.
    "gdir":   ("GDir Lkup", "#55534e", None, "white"),
    # THE OWNERSHIP GRANT, WRITE BARS ONLY (added 2026-09-02, work order F2).
    # `T_own`, canon 18 ns (event 28): the RFO tail a host store pays once the
    # home has the line -- the grant serialisation, local OSB-RspI or a remote
    # E-grant.  It exists only where NOBODY holds the line, which is why it is
    # on this figure and not on the twin: with an M holder the ownership
    # transfer IS the snoop response.
    #
    # IT IS THE TOR PURPLE WITH A HATCH, NOT A NEW HUE, AND THAT IS A MEASURED
    # DECISION, NOT A SHORTCUT.  The work order asked for a ninth colour.
    # There is none.  A grid over the whole hue circle (H every 2 deg, C 0.09
    # to 0.20, L 0.43 to 0.70, white digits >= 3:1) returns ZERO hexes that
    # clear the validator's normal-vision floor of 15 against this figure's
    # eight buckets plus the reserved residual red; the best any hue reaches is
    # 14.7, and only at C 0.198 -- a bright violet, twice the family's own
    # 0.100-0.129 chroma band, whose worst pair is the HMC Fill light blue at
    # CVD 9.7.  The numbers and the rejected families are in log.md 2026-09-02.
    # So identity is carried by TEXTURE, which no colour-vision deficiency
    # touches, and the hue says what the segment IS: the grant is charged
    # inside the same home CHA transaction the purple 22 ns segment stands for.
    # Its separation from every other bucket is therefore exactly TOR
    # Insertion's, which is already validated.
    #
    # THE HATCH IS DRAWN IN A LIGHTER STEP OF THE SAME PURPLE, #aa7ec2, and not
    # in the family's white: the block carries its value in white digits, and
    # white slashes through white digits is what makes a hatched segment
    # unreadable.  #aa7ec2 is OKLCh L 0.656 / C 0.111 / H 313 -- the same hue
    # and chroma band as the fill, dE 15.8 from it (so the texture reads) and
    # 3.31:1 against white (so a digit crossing a slash still clears the 3:1
    # large-text bar).  The white 1.2 pt separator every segment carries is
    # drawn as its own rectangle on top, so the bar's edges are unchanged.
    # BACK-slashes, not the family's forward ones: the twin's only hatched mark
    # is the charcoal HitMe Lkup strip at "//", and the two panels sit in one
    # float.
    "own":    ("Own", "#7b4b94", "\\\\", "white"),
    # D8c (2026-09-02, user): the two segments only a WOWrInvF / RdOwnNoData
    # device write bar draws.  SAME HEXES AND SAME INKS AS THE TWIN
    # (../../path1/breakdown) -- the two panels sit in one float, so one name is
    # one colour across both.  The reasoning, the measured numbers and the
    # rejected candidates are written out once, in the twin's BUCKET comments,
    # and repeated in PLOT_STYLE.md §C4.  In short: there is no tenth or eleventh
    # hue (the Own precedent), so each takes the hue of the structure it names
    # and a back-slash hatch says "the write-side twin of that structure".
    #
    # Mem Wr = one exposed DRAM write, req->ack, canon 50 (event 11-12), so it
    # is GDir Lkup's grey; ink #8f8c86, the lighter step, ΔE 19.8 from the fill
    # and 3.27:1 against white.
    "mem_wr":      ("Mem Wr",      "#55534e", "\\\\", "white"),
    # HMC Install = the device installs the line and sends no data, canon 85
    # (event 19 T_fill), so it is HMC Fill's blue; ink #164a68 is the DARKER
    # step, not the lighter one, because #4c96d1 is already light and every
    # lighter step fails the 3:1-against-white floor before it reaches ΔE 15.
    # ΔE 26.4 from the fill, 9.24:1 against white.
    "hmc_install": ("HMC Install", "#4c96d1", "\\\\", "white"),
}
# hatch ink, where it is not the family's white.  See the "own" entry, and the
# two D8c write-only buckets above it.
HATCH_INK = {"own": "#aa7ec2", "mem_wr": "#8f8c86", "hmc_install": "#164a68"}

# ── the residual mark (EVERY bar since 2026-09-03; write bars only before) ──
# PLOT_STYLE.md sC3 reserves #d03b3b for "measured minus modelled" and forbids it
# as a data-bucket hue, so the block is white fill + red hatch + red edge: it
# is visibly not one of the nine coloured buckets.  The SIGN picks the pattern
# (the fig1 convention, memory `paper-figure-workflow`):
#     model > measured   red diagonal slashes, from measured back to model
#     model < measured   red dots,             from model out to measured
# BOTH fire on this figure: InterC W is over-modelled by 23 ns (like the
# InterC read bar above it, +22) and the other three are under-modelled.
# A BLACK TICK marks the measured median at the far edge of the block.  It is
# not redundant with that edge: every label-bound segment is drawn at a
# label-fit MINIMUM width, so a bar's drawn length is not its model total, and
# the tick is the one mark on the bar a reader may read against the axis.
# The block is NOT NAMED and NOT IN THE LEGEND (understanding/log.md D8).
RESID_INK = "#d03b3b"
RESID_HATCH = {"over": "///", "under": "..."}
RESID_LW = 1.2          # design canvas, i.e. 0.6 pt printed
# THE LEGEND IS ONE ARTIST AT ncol=3, THREE ROWS, AND FOUR COLUMNS DO NOT FIT
# (MEASURED 2026-09-01, at the family's TS_LEGEND = 18 on the settled axes,
# which are 5.742 in wide).  The IntraC bar draws to 124 ns = 0.868 in, so a
# legend flush in the upper-right corner may be at most ~4.77 in wide before it
# lands on that bar, and every four-column build of these seven names is wider:
#
#   one legend, ncol=4, 2 rows, family packing   5.899 in   OVERLAPS IntraC
#   one legend, ncol=4, 2 rows, tight packing    5.689 in   OVERLAPS
#   twin-style 3 + 4 cabinet, bottom row tight   5.263 in   OVERLAPS
#   the same with the shortest four below        5.022 in   OVERLAPS
#   one legend, ncol=3, 3 rows, tight packing    4.604 in   FITS (+0.270 in)
#
# So the twin's two-artist cabinet is NOT used here: it exists to let a fourth
# column be packed tighter than the rows above it, and this figure cannot
# afford a fourth column at any packing.  Seven entries at ncol=3 leave the
# last column's lower two cells empty; that white space is the price of keeping
# the legend at the pair's shared 18 pt instead of shrinking it to 16.
#
# EIGHT ENTRIES SINCE 2026-09-01 (RDir Lkup joined; seven before).  Still
# ncol=3 and still three rows -- matplotlib now fills the columns 3/3/2 instead
# of 3/3/1, so the box grows only by what "RDir Lkup" adds over the column it
# lands in.  The fit report below is what says it still clears the top bar; do
# not add a ninth entry without re-reading it.
#
# COLUMN-MAJOR, so the columns are the grouping a reader sees:
#   col 1  the two directories   TOR Insertion / LDir Lkup / RDir Lkup
#   col 2  the home + crossings  GDir Lkup / UPI Cross / CXL Cross
#   col 3  the device            HMC Lkup / HMC Fill
# NINE ENTRIES SINCE 2026-09-02 ("Own" joined with the write bars), TEN SINCE
# THE SAME DAY'S SECOND ROUND ("Dev Data Push" named).  Still ncol=3, now
# FOUR ROWS (4/4/2 column-major), and the order is chosen so the legend's
# WIDTH does not move: the 13-character "Dev Data Push" sits in column 1
# under "TOR Insertion", the only label as wide, because the p4 top bar
# (InterC R, drawn to 253 ns) leaves the legend +0.162 in of horizontal
# daylight and a fourth column (tried first: -0.220 in, OVERLAPS) or a wider
# third one would take it.  What the reader sees is the ROWS, and the last
# row is the write row -- the two write-only segments side by side:
#   TOR Insertion | GDir Lkup | HMC Lkup
#   LDir Lkup     | UPI Cross | HMC Fill
#   RDir Lkup     | CXL Cross |
#   Dev Data Push | Own       |
# (the twin panel's last row is "Dev Data Push | RDir Lkup", same position
# for the push).  A --path 2 render draws eight (no UPI, no RDir) in three
# rows and keeps the push + Own on its last row.
# RE-CUT 2026-09-02 (D8c, the three device write opcodes): twelve entries, so
# three columns become FOUR ROWS of the write-only segments' own block:
#   TOR Insertion | GDir Lkup | HMC Lkup
#   LDir Lkup     | UPI Cross | HMC Fill
#   RDir Lkup     | CXL Cross | Mem Wr
#   Dev Data Push | Own       | HMC Install
# The last row still opens with the push and the write-only segments still all
# sit at the end of the order, so the reader still finds them together.
# RE-MEASURED 2026-09-08 at TS_LEGEND = FS_D_LEGEND (20): ncol=4 builds a
# 7.285 in cabinet -- WIDER THAN THE 6.6 in CANVAS, never mind the 5.264 in
# plot box -- against ncol=3's 5.286 in.  So the four rows are not negotiable,
# and the legend band that HEADROOM back-solves for them (1.121 in of a
# 4.83 in plot box on --path 4) cannot be bought down by the column count.
# What the row pitch got instead was the canvas OUTSIDE the band: the top
# margin, the cabinet clearance and the axis floor.
LEGEND_ORDER = ["tor", "uncore", "rdir", "push", "gdir", "upi", "link", "own",
                "hmc_rd", "hmc_fill", "mem_wr", "hmc_install"]

# Buckets taken OUT of the figure entirely (user request 2026-08-13): the core
# pipeline stall (22) and the L1/L2 lookup (3) are the core-side entry cost of a
# load, not coherence-path work.  "Out" means all three of: out of the legend,
# out of the drawn bar, and out of the total — so a bar's measured total (the
# caption's number, no longer drawn) is the measured latency MINUS these
# segments.  freeze_i_bars.py drops them, so the residual is unchanged by
# construction (both sides lose the same ns) and the audit trail survives in
# data/i_segments.csv as the dropped_ns / measured_full columns.
DROPPED = ("frame", "fe")

# ── the RdOwnNoData bar, withdrawn 2026-09-03 (user) ────────────────────────
# "remove rdownnodata bar, write to a doc or log saying rdownnodata is just a
# no data resp rdown (which is also truth)".  RdOwnNoData is the D2H opcode a
# device write with the `owned` hint emits: it is the SAME ownership request
# RdOwn makes, answered without data because the device is about to overwrite
# the whole line.  It is not a fifth mechanism, so the figure draws RdOwn and
# says what the no-data variant is in prose.  The row is untouched in
# data/i_write_segments.csv and in data/tor_residency.csv, and putting the bar
# back is deleting a name from this tuple.  Same tuple in the twin.
# Where the prose lives: log.md, the two breakdown captions, and
# doc/opened_issues/device_write_opcodes/README.md.
DROPPED_OPCODES = ("RdOwnNoData",)

# ── the bar the model does not split (user 2026-09-03) ──────────────────────
# "I decide to give up explaining and breakdown the wowrinvf case ... do not
# split it, write a unexplained on the bar."  One undivided block at the
# MEASURED length -- no segments, no strips, no value labels, no residual.
# The fill is BASE, the palette's neutral: it is deliberately none of the
# bucket hues, so a reader cannot mistake it for a named event, and it takes
# no legend entry for the same reason.  Same tuple in the twin.
UNEXPLAINED_OPCODES = ("WOWrInvF", "NTW")
UNEXPLAINED_TEXT = "unexplained"
UNEXPLAINED_FILL = BASE

# ── the host NON-TEMPORAL write bar (user 2026-09-04) ───────────────────────
# "I think we need a nt w breakdown in the breakdown plot."
#
# It is drawn UNDIVIDED, at its measured length, for the same reason the `NC`
# bar is -- but it is a DIFFERENT reason, and the caption must keep them apart:
# the `NC` bar HAS a model and the model was withdrawn; this bar has no model
# to draw at all.
#
#   * GDir Lkup 67, the segment that dominates every other bar on this figure,
#     does not apply: a full-line NT store overwrites the whole line, so the
#     home never reads the old directory state (0.0010-0.0661 DIR_LOOKUP.ANY
#     per NT store against 1.0012-1.0612 per cold read, dram_rw_bwlat phase 0).
#   * Own 18 does not apply either -- an NT store takes no ownership.
#   * What is left of the canon is TOR Insertion 22, plus the two UPI legs on
#     Path 4: 22 of a measured 145.5 ns, and 108 of 299.5.  With no residual
#     mark on this figure any more, a 22 ns bar beside a 145.5 ns measurement
#     would read as the cheapest host op on the panel when it is the dearest.
#
# IT IS ALSO THE ONLY BAR FROM A DIFFERENT INSTRUMENT.  The twelve model bars
# are the June cacheline_state_lat sweep, whose op_e has no non-temporal op at
# all (include/coherence/corner.h: R / W / F / FH / FD), so no NT corner has
# ever been swept.  This one is bin/host_bw_lat_probe --victim-op nt, solo
# rung.  extract_nt_bars.py owns the freeze and states the caveat; the caption
# repeats it.
NT_CSV = HERE / "data" / "nt_bars.csv"

# ── what the y tick's second line says (user 2026-09-03) ────────────────────
# "rdshared->rd rdown -> rdown itomwr -> nc push wowrinvf -> nc".  The keys are
# the D2H opcodes the data files use; the values are what the figure prints.
# An opcode with no entry prints itself, and a host bar keeps R / W.
OPCODE_DISPLAY = {"RdShared": "Rd", "RdOwn": "RdOwn",
                  "ItoMWr": "ItoMWr", "WOWrInvF": "WOWrInvF", "NTW": "NT W"}


def label(b):
    """The bar's name as the figure, the CSV and the audit table spell it.

    `name` is the requester ("IntraC"); `kind` is the direction ("R" / "W").
    They were one field until 2026-09-02, when the write bars arrived.  Since
    D8c the same day a device write bar's second half is the OPCODE, not "W" --
    three bars per path share one requester -- so the frozen CSV carries the
    whole name in `bar` and this returns it.
    """
    return b["bar"]


def _read_segments(path, kind):
    bars, order = {}, []
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            # see DROPPED_OPCODES.  Only the write CSV carries an `opcode`
            # column; a read bar's opcode rides in `bar` and is never dropped.
            if r.get("opcode") in DROPPED_OPCODES:
                continue
            if r["bar"] not in bars:
                order.append(r["bar"])
                # a READ bar's name is "<requester>" or "<requester> <opcode>"
                # (freeze_i_bars.py, 2026-09-03): the device requester has
                # two read opcodes now, the host requester still one.
                req, _, rop = r["bar"].partition(" ")
                bars[r["bar"]] = dict(
                    name=r["requester"] if kind == "W" else req,
                    kind=kind,
                    opcode=r["opcode"] if kind == "W" else (rop or "R"),
                    bar=r["bar"],
                    path=int(r["path"]), corner=r["corner"],
                    frame=FRAME[r["corner"]], segs=[],
                    model=float(r["model"]), meas=float(r["measured"]),
                    resid=float(r["residual"]),
                    meas_full=float(r["measured_full"]),
                    dropped_ns=float(r["dropped_ns"]))
            assert r["parallel"] == "0", \
                f"{r['bar']}: every strip on this figure is derived, not frozen"
            bars[r["bar"]]["segs"].append((r["bucket"], float(r["ns"])))
    return [bars[n] for n in order]


# ── round trips drawn as two one-way legs (user 2026-09-03) ─────────────────
# "Split upi and cxl cross into half.  Current upi and cxl cross are rtt, make
# it a single trip."  CXL Cross 168 and UPI Cross 64 are ROUND TRIPS (canon
# untouched), but a bar reads as a timeline: the request goes out BEFORE the
# far side works and the answer comes back AFTER.  Every round-trip bucket is
# therefore drawn as two legs of half its value -- 84 + 84, 32 + 32 -- one
# before the work it brackets and one after; the legend keeps the one name,
# and the model total, the residual and the measured columns do not move.
# On this figure:
#   Path 2 InterD RdShared     120 84 22 67 84 127
#   Path 4 InterC/D RdShared   120 84 22 32 22 67 32 84 127
#   Path 4 InterC W            22 32 22 67 18 32
# THE RULE (same code as the twin): walking left to right, a round-trip
# bucket emits its outbound leg at once and owes its return leg; owed legs
# are paid back, innermost first, at the first DEVICE-TAIL bucket (fill,
# install, push, the exposed memory write), at a second link trip, or at the
# end of the bar.  Applied once, at the end of load_bars(), after the
# segments-sum-to-model assert and after the per-visit strips are counted.
ROUND_TRIPS = ("link", "upi")
DEVICE_TAIL = ("hmc_fill", "hmc_install", "push", "mem_wr")


def split_round_trips(segs):
    out, owed = [], []
    for k, ns in segs:
        if k in DEVICE_TAIL or (k == "link" and owed):
            while owed:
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


def _read_nt_bars():
    """The two host NON-TEMPORAL write bars -- a measurement, no model.

    `no_model` is what tells the rest of the file that `model` / `resid` are
    not quantities here: the audit table prints an em dash, the CSV leaves the
    column empty, and draw() takes the bar's length from `meas`.  See NT_CSV.
    """
    if not NT_CSV.exists():
        return []
    out = []
    with open(NT_CSV, newline="") as fh:
        for r in csv.DictReader(fh):
            out.append(dict(name=r["requester"], kind="W", opcode=r["opcode"],
                            bar=r["bar"], path=int(r["path"]),
                            corner=r["corner"], frame=r["frame"], segs=[],
                            par=[], model=0.0, no_model=True,
                            meas=float(r["measured"]),
                            resid=0.0, dropped_ns=0.0,
                            meas_full=float(r["measured"]),
                            source_run=r["run"],
                            nt_res_ns=float(r["tor_res_ns"]),
                            nt_res_at=r["tor_res_at"]))
    return out


def load_bars(paths=(2, 4)):
    """The bars, in drawing order (first is drawn on top).

    ORDER: grouped by HOME LOCATION, host before device inside each group, and
    inside each requester the READ bar sits directly above its WRITE bar (work
    order F2: "each path's read bar and write bar are adjacent").  The figure's
    contrast is the pair of GROUPS, so the groups are what the eye should see
    first; a dashed rule is drawn in the gap between them (see draw()).
    Interleaving them by requester would put host-against-device on the near
    pair -- the comparison this panel is not about.

    paths   which halves to return.  (2, 4) is the combined figure; (2,) and
            (4,) are the per-path renders (work order rule 9 -- splitting is a
            layout decision, not a data one).
    """
    reads = _read_segments(DATA, "R")
    writes = _read_segments(DATA_W, "W")
    key = {}
    for i, b in enumerate(reads):
        key.setdefault(b["name"], i)
    out = reads + writes + _read_nt_bars()
    # THE ORDER INSIDE ONE REQUESTER (user 2026-09-03): the two read bars
    # first, RdShared over RdOwn, then the write bars, and WOWrInvF LAST --
    # "move it down to the bottom" -- because it is the one bar this figure
    # does not split and it should not sit between two bars that are split.
    # A host requester keeps R over W.  (Earlier orders: D8c ItoMWr /
    # WOWrInvF / RdOwnNoData, then RdOwnNoData / WOWrInvF / ItoMWr; both
    # withdrawn with the RdOwnNoData bar.)  Same table in the twin.
    # NTW sits directly under the host W bar (2026-09-04): both are the same
    # requester storing to the same line, and the pair IS the comparison -- an
    # ordinary store takes ownership, a non-temporal one does not.
    OPCODE_RANK = {"R": 0, "RdShared": 0, "RdOwn": 1,
                   "W": 2, "NTW": 3, "ItoMWr": 4, "WOWrInvF": 5}
    out.sort(key=lambda b: (b["path"], key[b["name"]],
                            OPCODE_RANK[b["opcode"]]))
    out = [b for b in out if b["path"] in paths]
    for b in out:
        assert sum(ns for _, ns in b["segs"]) == b["model"], \
            f"{b['name']}: segments do not sum to the frozen model total"
        if b.get("no_model"):
            assert not b["segs"], f"{b['bar']}: a no-model bar has segments"
            continue                       # no visits, hence no strips
        # ONE STRIP PER CHA VISIT: every TOR Insertion visit resolves the snoop
        # filter and the LLC data array in one pipeline pass (event 3-4), so
        # the visit's lookup is drawn once, over the segment's second half.
        # THE FIRST VISIT IS LOCAL AND ANY LATER ONE IS REMOTE (user
        # 2026-09-01): a Path-2 bar has one visit, at the requester's own
        # socket, so its strip is LDir; a Path-4 bar has two, and the second
        # sits at the home one socket over, so its strip is RDir.  Declared
        # here and never summed -- strips are drawn, never added.
        b["par"] = [(("uncore" if j == 0 else "rdir"), ns)
                    for j, ns in enumerate(ns for k, ns in b["segs"]
                                           if k == "tor")]
    assert [b["path"] for b in out] == sorted(b["path"] for b in out), \
        "the bars must be ordered Path 2 before Path 4"
    for b in out:
        b["segs"] = split_round_trips(b["segs"])      # see split_round_trips
    return out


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
# (\typeout of the lengths, 2026-09-04): Path 2: 109.65 pt, Path 4: 97.96 pt at 118.10 pt of
# width (0.49\linewidth).  The WIDTH stays 6.6 in, so the include scale
# (0.2476) and every printed type size are what they were; only the aspect
# changes, so that \includegraphics[height=\pathImgC,keepaspectratio] is a
# no-op instead of a stretch:  H_in = imgC_pt * 475.2 / 118.10 / 72.
# The SKETCH drives it (its aspect sets the (a) box): redraw the sketch and
# re-measure both numbers, then PAPER_ROW_IN below.
PAPER_H_IN = {2: 6.128, 4: 5.475}
# THE CANVAS IS FROZEN AT 6.6 x 3.55 in ON EVERY PAPER RENDER (user
# 2026-09-03: "the size is fixed as mod_sf/figs/ws_residency.pdf").
# PLOT_STYLE.md s1b names this figure's twin in its table at 475.2 x 255.6 pt
# and this panel shares the pair's height.  The 2026-09-02 write bars had grown
# the height by one row per extra bar; that is withdrawn.
#
# So the ROW PITCH is DERIVED from the bar count now, not fixed: the height no
# longer absorbs bars.  ROW_IN survives as the pitch the four-bar canvas gave,
# because the COMBINED PREVIEW -- not a paper figure, see draw() -- still grows
# by it.  0.578 here, 0.572 in the twin: the two figures hang different strip
# stacks under their bottom bar, so their y limits differ, and that small
# difference is why the pitch table below is per-figure rather than shared.
ROW_IN = 0.578
# The pitch a frozen canvas leaves for each bar count, MEASURED, and asserted
# so a margin edit cannot move one silently.
ROW_PITCH_IN = {4: 0.578, 6: 0.406, 7: 0.353}   # 7: measured 2026-09-03 (RdOwn bar)
ROW_TOL_IN = 0.012
# THE PAPER RENDERS' PITCH, per path, on the float-derived canvas (PAPER_H_IN).
# MEASURED on the first render of each height and asserted, like ROW_PITCH_IN
# was for the frozen pair height (that table is now the combined preview's
# history only).  Empty = measuring; fill it from the geometry line.
# RE-MEASURED 2026-09-08 with the one-size type rule: the legend band is
# back-solved from the cabinet's own height now (see draw()), so the row
# pitch a frozen canvas leaves is smaller than it was at the retired
# 12 pt legend -- 0.691 / 0.606 in before.
# RE-MEASURED AGAIN 2026-09-08, SECOND ROUND (the y-label GROUPING repair).
# The first round's 0.623 / 0.491 in were the pitch a 0.20 in top margin, a 0.06 in
# legend clearance and a 0.20-row axis floor left over; all three are canvas
# INSIDE the frozen box, all three were charged to the row, and the pitch they
# cost is what flipped the two-line y tick labels' intra/inter gap ratio (see
# Y_LABEL_LS).  Bought back and re-measured off the geometry line, unchanged
# canvas.
PAPER_ROW_IN = {2: 0.666, 4: 0.531}
# 0.70 rows, the twin's value, RESTORED 2026-09-01 when the dirty-holder bars
# moved out.  This figure hung a THREE-strip stack under half its bars while it
# carried them, and a 0.58 bar was what made room for it; with one strip left
# the whole stack is 0.119 rows and fits the 0.30-row gap 0.70 leaves, with
# 0.10 rows of white to spare (asserted at the strip code).
# The constant that matters through all of it is the value label's box: 0.260 in
# tall whatever the segment's width, so a bar thinner than ~0.30 in has no white
# left around its own numbers.  0.70 rows prints ~0.44 in, i.e. 0.09 in of white
# on each side of the digits.
BAR_H = 0.70

# ── type sizes (design canvas, i.e. before the ~0.53 include scale) ──────────
# Every drawn size lives here, so the next "make it all N pt bigger" is one
# edit and stays auditable.
# NOTE these are this figure's DESIGN-canvas sizes, deliberately not the
# print-size FS_* constants in paperstyle.py — see the conversion note in
# PLOT_STYLE.md §10.
# 19 (FS_D_INPLOT) -> 13 on 2026-09-03, with the frozen canvas, and the same
# value as the twin -- the two panels of one float must print their digits at
# one size.  Six bars in 3.55 in leave a thin bar, and the value label's box is
# 0.260 in tall at 19 pt; 13 pt puts it at 0.178 in and prints at 6.6 pt, the
# family's in-plot size (19 printed at 9.6 and was the outlier).  It also
# lowers the label-fit floor, so fewer segments are inflated past their true
# value.  Full measurement in the twin's TS_SEG comment.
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
# longer a number of this figure's own.  The measured walk above was a
# search for a size under the family's, which the rule no longer
# allows -- what pays for the bigger digits now is the x LIMIT (X_MAX,
# legal move 4).  The twin (../../path1/breakdown) carries the same.
TS_SEG = FS_D_INPLOT   # value inside a segment
# THE END LABEL (user 2026-09-03: "labeled the residual number and the
# measured total latency besides the bar"): "<measured> (<measured - model>)"
# right of the measured tick, in the segment digits' size.  Same constants
# as the twin; the x limit is measured for it below.
TS_END = TS_SEG
# 6.0 -> 4.0 (2026-09-03, measured): at 6.0 the Path-3 InterC R label sat
# 0.005 in under the legend and was dropped; 4.0 (~0.02 in of daylight from
# the tick, 1.3 pt printed) keeps it on the figure.
END_PAD_NS = 4.0       # daylight between the tick (or the block) and the label

# THE TOR RESIDENCY IN THE END LABEL (user 2026-09-03: "write tor residency
# besides the bar. I need that data". "For path4, there should be 2 residency").  The bracket after the measured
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
# 20.0 (FS_D_TICK) -> 14.0 on 2026-09-02 (D8c), MEASURED, and the SAME value
# the twin took: the two panels of this float must print at one size.  The y
# block's second line is the OPCODE now, and "RdOwnNoData" is 11 characters
# against the 8 of the widest first line ("InterC/D"), so at 20.0 the block
# grew from 1.196 in to 2.032 in and took 0.836 in out of the plot box; the
# legend, fixed in points, then ran into the top bar (-0.031 in of horizontal
# daylight here, -0.445 on the twin's binding render).  The y block is the
# thing that grew, so the y block is what pays.  14.0 prints at 7.07 pt -- the
# family's own tick size, over the 6.0 pt floor.  Full measurement ladder in
# the twin's plot_path1_breakdown.py.
# 14.0 -> FS_D_TICK (20.0) on 2026-09-08: a y tick label is a TICK, and
# every tick on this canvas is 20.0 (PLOT_STYLE.md s2).  The plot width
# it costs is bought back with X_MAX and HEADROOM, both axis limits.
TS_Y_TICK = FS_D_TICK      # y tick labels (the topology names + the opcode)
TS_AXIS = FS_D_X_AXIS      # x axis title
# 13.5, the size the twin's legend needed and this one keeps so the two panels'
# legends print at one size.  History: 19 through 2026-08-31, 18 with the TOR
# Insertion rename, 14.0 on 2026-09-02 with the write bars.
# 18 -> 13.5 is MEASURED, not chosen.  The y tick block grew from "Inter" to
# "InterC/D" (see the wrap note in draw()), which pushed the left spine 0.5 in
# right; every bar moved with it and the 18 pt cabinet ran into the top bar
# (the "legend vs" report catches it).  Type size is lever 1 in PLOT_STYLE.md's
# list and the only one big enough -- widening the x limit would have broken
# the axis this pair shares with the twin.  The binding render is --path 4,
# whose top bar (InterC R) is the longest bar any legend here has to clear:
# 15.0 leaves it -0.221 in and 14.0 only +0.037; 13.5 leaves +0.19 and clears
# every row of every render with room.  13.5 prints at 6.8 pt, over the 6.0 pt
# floor.  The twin runs the same 13.5 so the pair's legends print alike.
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
# it: the cabinet is now as wide as the plot box, so it sits in a band
# ABOVE every bar and HEADROOM is back-solved from its measured height
# -- see the legend block in draw().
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
# rotation's perpendicular-strip clearance.  The block must fit the row pitch;
# the fit report at the end of draw() prints the clearance every run.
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

# EVERY segment is drawn at a label-fit MINIMUM width.  A segment narrower than
# its own value label used to push that label above the bar; the minimum keeps
# it inside.  draw() measures each distinct label on the SETTLED axes and
# widens its segment to ceil(w + 2*SEG_PAD_NS).
#
# Rendering rule ONLY - the model, the residual and the CSV's ns column keep
# the true value; the CSV's drawn_ns carries the rendered width.  The number
# printed inside the segment is always the true one.
#
# SEG_PAD_NS is the twin's 5.0.  The pad cannot go much above it, and the reason
# is the data rather than the canvas: "22" and "64" have almost the same ink
# width, so a pad big enough to widen the 64 segment drives both to the same
# drawn width and a reader can no longer see that one leg is three times the
# other.  The widest bar here draws to 660 ns against an x limit of 820.
SEG_PAD_NS = 5.0      # label ink must clear the segment edges by this much
# The x limit, in axis ns.  820 from 2026-08-20 to 2026-09-03; 900 since the
# end labels (measured: see the set_xlim comment in draw()).  Ticks to 800.
# 900 -> 1025 the same day, when the TOR residency joined the label (the
# twin's binding number: 848 of 900 with the shorter label; Path 4's
# "TOR 167/--" is the longest).  Ticks to 1000; 25 past the last tick is the
# 20-of-800 rule scaled.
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


def _group_names(fig, ax, bars, ys, i, sep_y):
    """The two `Path N` names beside the dashed rule.  Split out 2026-09-02."""
    # ...and the two group names, one on each side of it.  The rule alone says
    # "these two bars go together"; the names say WHICH two paths of the paper
    # they are, which is the only thing a reader cannot get from the bars.
    #
    # They sit at the RIGHT end of the axes because that is the only place with
    # room: the gap the rule sits in is 1 - BAR_H = 0.30 rows, and a label at
    # TS_GROUP is 0.26 in tall, so it has to be allowed to overhang the gap --
    # which is free of ink only out here (the bar above the rule draws to
    # 539 ns and the one below to 245).  The pair is placed against the x limit
    # and then LEFT-ALIGNED on the shared "Path" prefix -- see the alignment
    # pass below for why right-aligning them does not read as aligned.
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


def _draw_group_rule(fig, ax, bars, ys, i):
    """The dashed Path-2 / Path-4 divider and the two group names beside it.

    Split out of draw() on 2026-09-02: a per-path render has no boundary, so
    the whole block has to be skippable.  `i` is the index of the first bar of
    the SECOND group.
    """
    sep_y = (ys[i - 1] + ys[i]) / 2.0
    ax.axhline(sep_y, color=INK, linestyle=(0, (5, 3.5)),
               linewidth=1.1, zorder=1)
    return _group_names(fig, ax, bars, ys, i, sep_y)


def draw(bars, out_path, annotated, combined=False):
    foot_h = 1.50 if annotated else 0.0
    title_h = 0.34 if annotated else 0.0
    # four bars -> the frozen canvas exactly; every extra bar adds one row
    # THE FROZEN CANVAS, whatever the bar count (PLOT_STYLE.md s1b; see the
    # ROW_IN comment).  Only the combined PREVIEW grows, and it is not a paper
    # figure: figs/, _all_figs/ and figure_plan.zh.md all name the per-path
    # PDFs, and twelve bars do not fit 3.55 in -- measured on the twin, the y
    # tick blocks overlap by 0.119 in and the legend covers two bars.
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
    # Breaking the name is what keeps the block short: the left margin costs
    # only the widest LINE ("-C/D" 2.14 em vs "Inter" 2.04 em, measured).
    # ha="right" pins the block's right edge to the tick.
    # multialignment="center": each line is centered within its own block, so
    # the short "C" sits at the middle UNDER "Intra" instead of left-aligned.
    # THE BREAK MOVED WHEN THE WRITE BARS ARRIVED (2026-09-02).  Until then the
    # block was "Intra" / "C" -- the break existed to keep the left margin
    # narrow, and the widest line was "Inter" at 2.04 em.  With a direction
    # letter to place, the two candidates are:
    #   "Intra\nC R" / "Inter\nC/D W"   widest line "C/D W", 2.94 em
    #   "IntraC\nR"  / "InterC/D\nW"    widest line "InterC/D", 3.81 em
    # The first is 0.25 in narrower and was drawn first; it was REJECTED on
    # sight, because "C R" on its own line does not read as the tail of
    # "IntraC" -- it reads as two more names.  The name stays whole on line 1
    # and the direction gets line 2 to itself.  The 0.5 in is paid out of the
    # legend, which dropped 18 -> 14 pt (see TS_LEGEND).  Same decision, same
    # wording, in the twin.
    wrap = {"IntraC": "IntraC", "InterC": "InterC",
            "InterD": "InterD", "InterC/D": "InterC/D"}
    ax.set_yticks(ys)
    # SECOND LINE = THE OPCODE wherever it differs from the direction letter
    # (D8c, 2026-09-02).  A path carries three device write bars with the same
    # requester, so "W" three times would name nothing; the D2H opcode is what
    # tells them apart, and it is the name the caption, the saturation figures
    # and the results docs all use.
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
    # 0-820 with ticks to 800 (2026-08-20, user decision).
    # (1) THE PAIR.  The twin (../../path1/breakdown)
    #     draws the same four topologies for a dirty-holder line and its
    #     longest bar reaches 594 ns.  The two breakdown figures MUST share one
    #     x axis or a reader cannot compare a bar here against its twin there.
    # (2) LEGEND DAYLIGHT.  The upper-right legend is ~3.9 in wide on this
    #     canvas and the clearance to the bars under it is MEASURED by the
    #     "legend vs bars" fit report below, not eyeballed.
    # 820 and not a flat 800: the 20 ns of axis past the last tick, plus the
    # ~0.1 in of canvas right of the spine, is what keeps the "800" label's
    # right half on the canvas.  At a flat 800 it is clipped; measured.
    # Widening the axis also widens the label-fit segments (px_per_ns drops),
    # so data/segments_drawn.csv's drawn_ns column changes with this edit while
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
    # the ink below the bottom bar's lower edge is 1 x (STRIP_GAP + STRIP_H)
    # and the bottom row also carries a two-line y label that reaches ~0.28 in
    # below the row centre.  HEADROOM at the top is what the legend sits in and
    # it is the binding constraint of this figure -- see the legend block and
    # the fit reports.  Both are AXIS LIMITS, i.e. legal move 4 in
    # PLOT_STYLE.md s1b; the canvas does not move.
    # HEADROOM IS BACK-SOLVED, NOT PICKED (2026-09-08, with the one-size
    # rule).  At TS_LEGEND = FS_D_LEGEND the cabinet is as wide as the plot
    # box, so it can no longer sit BESIDE the top bar and has to sit ABOVE
    # every bar; the band that holds it is worth exactly the cabinet's own
    # measured height.  0.60 here is only the provisional value the first draw
    # needs -- the solve is at the end of the legend block below, and it is the
    # same lever (an axis limit, PLOT_STYLE.md s1b move 4), measured instead of
    # guessed so it tracks the bar count and the canvas of every render.
    # The trailing term is the white between the strip stack and the axis
    # floor.  CUT on 2026-09-08 (0.20 -> 0.06 rows): it is charged to the row
    # pitch like everything else inside the axes, and the two-line y label
    # that it was sized for does not use it -- the label is centred on the
    # row and the BOT_PAD_IN back-solve below is what actually keeps it on
    # the canvas.  Worth ~0.011 in of pitch per row here.
    Y_FLOOR = -BAR_H / 2 - (0.015 + 0.104) - 0.06
    Y_TOP_BAR = len(bars) - 1 + BAR_H / 2
    HEADROOM = 0.60
    ax.set_ylim(Y_FLOOR, Y_TOP_BAR + HEADROOM)
    # NOT "median latency" (checked 2026-08-13, see log.md §4a): the two host
    # bars are true medians of 16384 per-op TSC samples, but the two device
    # bars come from dev_measure_page(), which times a 64-line batch as ONE
    # serialized task and returns cycles/64 — every device sample is already an
    # arithmetic MEAN.  One axis cannot be titled with both statistics.
    # "Latency (ns)", not "Read Latency (ns)" (unified 2026-08-27 with the
    # twin).  Every bar on both figures is a read, so "Read" separated nothing.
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
    # right 0.978 -> 0.9755 (2026-09-02, D8c, MEASURED with ink_overflow, and
    # the same step the twin took): the opcode line widened the y block, the
    # "800" tick label moved 1.32 px right with it and its right half left the
    # canvas.  The canvas margin buys it back; the x LIMIT is left alone
    # because the twin shares it.
    # right 0.9755 -> 0.988 on 2026-09-08.  The last x TICK is at
    # X_TICK_MAX = 1000 of an X_MAX = 1100 axis now, i.e. well inside the
    # right spine, so the margin that used to hold the last label's right
    # half is no longer owed -- and the 0.08 in it gives back is plot
    # WIDTH, which is what the one-size legend needs.  ink_overflow gates it.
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

    # ONE WIDTH FOR EVERY LABEL-BOUND SEGMENT.  A segment whose true value is
    # under the label-fit minimum is not drawn to scale at all -- its width is
    # set by the two digits inside it -- so the figure must not show two such
    # segments at two slightly different widths, which a reader can only read
    # as a real difference in time.  They are equalised to the widest of them,
    # so the message is the honest one: these blocks are at the floor, compare
    # their numbers and not their lengths.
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
            # one that was measured.
            span = b["meas"]
            ax.barh(y, span, height=BAR_H, color=UNEXPLAINED_FILL,
                    edgecolor="white", linewidth=1.2, zorder=2)
            unexp_labels.append(
                (ax.text(span / 2.0, y, UNEXPLAINED_TEXT, ha="center",
                         va="center_baseline", fontsize=TS_SEG, color=INK,
                         zorder=4), span, y))
            b["drawn"] = span
            b["spans"] = []      # undivided: no CHA visit to hang a strip on
            continue
        left = 0.0
        spans = []               # DRAWN (left, width) of each CHA visit
        for key, ns in b["segs"]:
            spec = BUCKET[key]
            # every segment draws at max(its model value, its label-fit
            # minimum) — see SEG_PAD_NS
            ns_draw = wide[ns]
            # HATCH INK.  Every patch in this family carries a white 1.2 pt
            # edge, and matplotlib paints the hatch in the EDGE colour, so a
            # hatched segment would get white slashes -- unreadable under the
            # white value digits.  A bucket in HATCH_INK therefore draws its
            # hatch in its own ink and gets the white separator back as a
            # second, unfilled rectangle on top.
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
            if key == "tor":
                # the span the parallel strip has to match, in DRAWN ns (a CHA
                # visit is label-fitted to ~57, not its 22 ns model value, and
                # the strip must sit under what the reader sees)
                spans.append((left, ns_draw))
            left += ns_draw
        b["drawn"] = left
        b["spans"] = spans
        # NO RESIDUAL BLOCK, NO MEASURED TICK, NO END LABEL (user 2026-09-03:
        # "remove all residual bars in the figure", "remove the numbers on the
        # bar's top").  A split bar is a MODEL bar and ends where the model
        # ends.  Nothing is lost as data: measured, residual and tor_res_ns
        # are columns of data/segments_drawn.csv and of the stdout audit
        # table, and caption.md carries every measured total.

    # HISTORY OF THE READ-BAR RESIDUAL MARK.  Until 2026-08-19 the measured
    # total was printed at the bar end; 2026-08-19 to 08-28 a red dot sat at
    # drawn_end + (measured - model); 2026-08-28 to 2026-09-03 nothing (user
    # request); since 2026-09-03 the same unnamed block and tick the write
    # bars have carried since D8.  The QUANTITY never moved: residual is a
    # column of data/segments_drawn.csv (-3 / -30 / +22 / +1 on the read
    # bars) and of the stdout audit table, and the caption carries every
    # measured total.

    # THE PARALLEL STRIP -- ONE under every TOR Insertion visit: LDir Lkup at
    # the requester's own socket, RDir Lkup at a far home,
    # spanning the SECOND HALF of the drawn segment (start at its middle, end
    # with it -- the user's geometry rule, shared with the twin: the visit's
    # first half is getting in, its second half is the pipeline pass where the
    # lookup resolves).
    #
    # WHAT IT SAYS: the CHA resolves the snoop filter and looks the line up in
    # the LLC data array in ONE pipeline pass (event 3-4, merged, `T_llc` =
    # 22 ns with the SF part free).  The lookup has no duration of its own, so
    # it takes no bar length; the segment above it prices the whole visit.
    # The strip carries NO number for exactly that reason, and it is a SPAN --
    # order, not cost -- never to be read off the x axis.
    #
    # NO HATCH: the legend swatches are flat, and geometry alone separates a
    # strip from a segment -- ~1/6 the height, hanging outside the bar.
    #
    # Geometry: with one strip the stack is 0.119 rows, inside the 1 - BAR_H =
    # 0.30-row gap with 0.10 rows of white to spare (asserted).  The set_ylim
    # floor above uses the same two constants.
    STRIP_H, STRIP_GAP = 0.104, 0.015
    N_STRIP = 1
    assert N_STRIP * (STRIP_GAP + STRIP_H) <= 1 - BAR_H - 0.10, (
        f"strip stack {N_STRIP * (STRIP_GAP + STRIP_H):.3f} rows does not fit "
        f"the {1 - BAR_H:.3f}-row gap between two bars with 0.10 rows to "
        f"spare -- thin the strip or thin BAR_H")
    for b, y in zip(bars, ys):
        if b["opcode"] in UNEXPLAINED_OPCODES:
            continue                       # undivided: no visit to hang on
        # b["par"] is one strip per CHA visit, b["spans"] their drawn spans;
        # zip pairs them in bar order.  A strip starts at its span's middle and
        # ends with it.
        assert len(b["par"]) == len(b["spans"]), \
            f"{b['name']}: {len(b['par'])} strips for {len(b['spans'])} visits"
        for (k, _ns), (x, w) in zip(b["par"], b["spans"]):
            ax.barh(y - BAR_H / 2 - (STRIP_GAP + STRIP_H), w / 2.0,
                    left=x + w / 2.0, height=STRIP_H, align="edge",
                    color=BUCKET[k][1], edgecolor="white", linewidth=0.8,
                    zorder=2)
            used.add(k)                    # or the legend would not list it

    # THE GROUP RULE.  One dashed line in the gap between the last Path-2 bar
    # and the first Path-4 one.  The figure's claim is a contrast between those
    # two groups, and with four bars of very different lengths the grouping is
    # not otherwise visible -- the two device bars are the long ones and they
    # sit in different groups.
    #
    # Drawn in the frame ink and NOT in the grid grey, at zorder 1: above the
    # grid, below the bars.  It is a divider, not data, so it must not read as
    # one more gridline; the grid is #b5b5b5 at 0.4 pt and lands ON the y ticks
    # (the bar centres), while this sits half way between two of them.
    # It crosses nothing it should not: the bar above ends BAR_H/2 rows up, its
    # LDir strip reaches BAR_H/2 + (GAP+H) = 0.469 rows below the row centre --
    # still 0.031 rows short of the rule at 0.50 -- and the bar below starts
    # BAR_H/2 rows down.
    boundary = [i for i in range(1, len(bars))
                if bars[i]["path"] != bars[i - 1]["path"]]
    assert len(boundary) <= 1, (
        f"expected at most one Path-2/Path-4 boundary, got {boundary}"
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
    floor = -BAR_H / 2 - (STRIP_GAP + STRIP_H)
    print(f"  geometry: row {row_in:.3f} in, bar {BAR_H * row_in:.3f} in, "
          f"strip {STRIP_H * row_in:.3f} in, gap {STRIP_GAP * row_in:.3f} in, "
          f"strips end {floor:+.3f} rows -> "
          f"{(floor - y_lo) * row_in:+.3f} in above the axis floor")

    # THE HYPOTHESIS STAR (2026-09-04, author).  `GDir Lkup` is no longer one
    # number: most bars carry the measured host constant and the three PATH-2
    # device bars that draw the segment carry it plus a 30 ns Direct2Core relay
    # premium, which is a HYPOTHESIS and not a measured segment
    # (freeze_i_bars.py, D2C_RELAY; doc/opened_issues/d2c_return_path/).  The
    # premium is near-home only since the ninth round the same day, so a
    # Path-4-only render draws one value and is NOT starred -- which is the
    # detector working, not a bug.
    # The star is detected from the DATA, never hard-coded: if this render drew
    # two different gdir values, one of them is the assumed one.  So a render
    # that happens to contain only host bars is not starred, and re-freezing
    # without the premium removes the star by itself.
    gdir_vals = {ns for b in bars if b["opcode"] not in UNEXPLAINED_OPCODES
                 for k, ns in b["segs"] if k == "gdir"}
    starred = len(gdir_vals) > 1
    if starred:
        print(f"  hypothesis star ON: gdir drawn at {sorted(int(v) for v in gdir_vals)} ns "
              f"-- the larger value is the D2C relay premium (freeze_i_bars.D2C_RELAY)")

    def leg_label(k):
        # `*` on GDir Lkup = the device bars' value is assumed, not measured;
        # the caption says which bars and by how much.  The annotated render
        # keeps its own footnote star for the method text.
        star = "*" if (k == "gdir" and (starred or annotated)) else ""
        return BUCKET[k][0] + star

    # THE LEGEND LISTS WHAT THIS RENDER DREW, NOT WHAT THE FIGURE CAN DRAW
    # (2026-09-02, with --path).  A Path-2-only render has no UPI crossing and
    # no RDir strip, and a legend entry for a mark that is not on the page is
    # worse than a missing one.  The ORDER is the settled one, filtered.
    keys = [k for k in LEGEND_ORDER if k in used]
    assert set(keys) == used, (
        f"drawn buckets missing from the legend: {sorted(used - set(keys))}")

    handles = [Patch(facecolor=BUCKET[k][1], hatch=BUCKET[k][2],
                     edgecolor=HATCH_INK.get(k, "white"), label=leg_label(k))
               for k in keys]
    # Upper right, FLUSH into the corner (borderaxespad=0, the 2026-08-13
    # rule), tight packing, three rows -- see the measurement table at
    # LEGEND_ORDER for why four columns are impossible here.  Framed with an
    # opaque white background so it covers the gridlines.
    leg = ax.legend(handles=handles, fontsize=TS_LEGEND, ncol=3,
                    loc="upper right",
                    # PACKING TIGHTENED 2026-09-08 with the one-size legend
                    # (handlelength 0.42 -> 0.40, handletextpad 0.10 -> 0.12,
                    # columnspacing 0.10 -> 0.16): at FS_D_LEGEND the three
                    # columns' widest labels alone are most of the plot box,
                    # so the chrome is the only slack there is.  Same five
                    # values as the twin -- the pair's two cabinets are read
                    # side by side.  Lever 1 in PLOT_STYLE.md s1b, now spent.
                    handlelength=0.40, handleheight=0.80,
                    labelspacing=0.05, columnspacing=0.16, handletextpad=0.12,
                    borderpad=0.05, **dict(LEGEND_KW, borderaxespad=0.0))
    leg.get_frame().set_linewidth(1.2)
    leg.set_zorder(10)

    # THE LEGEND BAND: back-solve HEADROOM so the cabinet clears every bar
    # (2026-09-08, with the one-size rule; PLOT_STYLE.md s1b move 4).
    # At FS_D_LEGEND the cabinet is as wide as the plot box, so no bar can sit
    # beside it and the only place left is a band above the top bar.  The band
    # is worth the cabinet's MEASURED height plus LEG_CLEAR_IN, and the row
    # pitch is what pays -- which is why this is solved rather than typed: the
    # cabinet is a different number of rows on each render and each canvas has
    # its own axes height.
    #   HEADROOM * row = want,  row = ax_h / (base + HEADROOM)
    #   => HEADROOM = want * base / (ax_h - want)
    # Changing the y limits here is safe this late: every bar, strip, value
    # label and group name is placed in DATA units (rows), so they rescale
    # with the pitch, and the x geometry -- the label-fit widths, measured in
    # px per ns -- does not depend on the y limits at all.
    # 0.06 -> 0.03 in on 2026-09-08: the daylight under the cabinet is the
    # one part of the band that is pure white, and the band is charged to
    # the row pitch.  0.03 in still prints 0.015 in clear of the top bar.
    LEG_CLEAR_IN = 0.03
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    ub = leg.get_frame().get_window_extent(rend)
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

    # ...and only now the Path-2 / Path-4 divider, on the settled row pitch.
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
    # the family's in-plot size, and the shortest undivided bar is 0.7 in, so
    # centring it in the block spills it over BOTH ends -- over the left spine
    # and onto the y tick label.  PLOT_STYLE.md s2 forbids shrinking it, so it
    # moves: right of the block, left-aligned, where that row is empty.  A
    # block wide enough still carries the word inside, unchanged.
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
        # measured tick lands inside the RETURN leg (Path 4 InterC R / W: 22 /
        # 23 ns of slashes over a 47 ns-wide "32"); lifted, that label sat on
        # the legend.  PLOT_STYLE: a label that does not fit is deleted, never
        # shrunk -- and here nothing is lost, the outbound leg of the same bar
        # carries the number.  A label that is the ONLY one with its value on
        # the bar still lifts, as before (the "18" of InterC W did, 2026-09-03,
        # until the split moved the tick off it).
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
    lb = leg.get_frame().get_window_extent(rend)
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
                         "Read-latency breakdown, I-state line — four topologies",
                         fontsize=TS_TITLE, color=INK, fontweight="semibold",
                         ha="left", va="top")
        foot = fig.text(0.03, 0.012,
                 "* GDir Lkup 67 = canon H_dram (event_latency.md §5 row 7-10), the SF-miss home memory read.\n"
                 "  NAME CAVEAT: the segment is the WHOLE home memory service (M2M + iMC + DRAM media + directory\n"
                 "  read); the DIRECTORY part is 0 ns incremental — the 2 bits ride the same DRAM data/ECC access.\n"
                 "  It is drawn at canon on all four bars; what each path actually exposed (I corner minus its\n"
                 "  S-state twin) is 70 / 100 / 51 / 55 — a far home hides ~16 ns of it behind the UPI leg, and\n"
                 "  the near-home device bar pays ~30 ns more (the closed device-DRAM residual: the mesh route to\n"
                 "  the fixed CXL-bridge tile). CXL Cross 168 = (S1.S1_S.CXL_R-nc 310) − (HMC Lkup 120) − (TOR 22),\n"
                 "  run-internal; HMC Lkup 120 = the device self-hit endpoint; HMC Fill 127 = shared − nc.\n"
                 "  UPI = canon 64. The core pipeline stall (22) and the L1/L2 lookup (3) are\n"
                 "  excluded from the bar AND from the total: 117→92, 537→534, 178→153, 592→589 (not drawn).\n"
                 "  STATISTIC: the host bars are the median of per-op TSC samples; the device bars are per-BATCH\n"
                 "  MEANS — the generator times 64 lines as one task and reports cycles/64.\n"
                 "  Run: results/cacheline_state_lat_20260615_new_s_construction",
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
        # not a paper figure and is exempt.
        if not combined:
            # since 2026-09-04 the paper render's height is the float's, per
            # path (PAPER_H_IN), not the pair's 3.55 in
            assert round(fig_h, 4) == PAPER_H_IN[path], (
                f"canvas {FIG_W} x {fig_h} in != the float-derived "
                f"{FIG_W_DESIGN} x {PAPER_H_IN[path]} in for Path {path} "
                f"(PAPER_H_IN; PLOT_STYLE.md s1b)")
        want = PAPER_ROW_IN.get(path)
        if want is not None:
            assert abs(row_in - want) <= ROW_TOL_IN, (
                f"row pitch {row_in:.3f} in is {abs(row_in - want):.3f} in off "
                f"the measured {want} in for {len(bars)} bars -- this render "
                f"would not print at the bar thickness the freeze records")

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
    p = HERE / "data" / "segments_drawn.csv"
    with open(p, "w", newline="") as fh:
        w = csv.writer(fh)
        # measured = the bar's measured total = measured_full - dropped_ns
        # (dropped = the core-stall + L1/L2 buckets, removed 2026-08-13).
        # drawn_ns = the RENDERED segment width: every segment carries
        # max(ns, label-fit minimum), which can differ from ns on any bucket.
        # parallel = 1 marks an LDir strip.  It is drawn and never summed into
        # model_total.  On such a row `ns` is the VISIT the strip shadows, NOT
        # an independent measurement -- the SF lookup and the LLC data lookup
        # have no separate values on this platform, they are one merged 22 ns
        # event, and the visit above prices the whole thing.  drawn_ns is half
        # the label-fitted width of that segment, i.e. the strip's true drawn
        # length: a POSITION, not a duration, which is why it carries no number
        # in the figure and must not be measured against the x axis.
        # tor_res_ns / tor_res_at (2026-09-03): the measured TOR residency the
        # end label prints (requester/home on Path 4) and where it was read;
        # empty = not measured.  See TOR_RES for the runs and the gates.
        w.writerow(["bar", "path", "corner", "frame", "source_run", "bucket",
                    "ns", "drawn_ns", "parallel", "model_total", "measured",
                    "residual", "dropped_ns", "measured_full",
                    "tor_res_ns", "tor_res_req_ns", "tor_res_home_ns",
                    "tor_res_at", "tor_res_run"])
        for b in bars:
            # AN UNDIVIDED BAR DRAWS NO SEGMENT, so every drawn_ns on it is
            # empty (2026-09-03).  The rows stay -- the model is still the
            # record, and re-drawing the split is one constant away -- but
            # drawn_ns must never claim a width the figure does not show.
            # The bar's own drawn span is its measured total, the `measured`
            # column.
            undivided = b["opcode"] in UNEXPLAINED_OPCODES
            # wide.get, not wide[]: a PARTIAL render (--path 2 / --path 4
            # alone) never draws the other half's buckets, so their drawn
            # width is unknown and the column is left EMPTY rather than
            # invented.  Fixed 2026-09-03, same latent KeyError as the twin's.
            rows = [(k, ns,
                     ("" if undivided or ns not in wide
                      else f"{wide[ns]:.0f}"), 0)
                    for k, ns in b["segs"]]
            rows += [(k, ns, ("" if undivided or ns not in wide
                              else f"{wide[ns] / 2.0:.0f}"), 1)
                     for k, ns in b["par"]]
            # A NO-MODEL BAR HAS NO SEGMENT ROWS AT ALL, so it would vanish
            # from the freeze.  One row instead, bucket `measured_only`: its
            # ns is the measurement, which is also the drawn length, and it
            # is the whole account of that bar.
            if not rows:
                assert b.get("no_model"), f"{label(b)}: no rows and no reason"
                rows = [("measured_only", b["meas"], f"{b['meas']:.0f}", 0)]
            for key, ns, drawn, par in rows:
                w.writerow([label(b), b["path"], b["corner"], b["frame"],
                            b.get("source_run", SOURCE_RUN),
                            key, f"{ns:.0f}", drawn, par,
                            "" if b.get("no_model") else f"{b['model']:.0f}",
                            f"{b['meas']:.0f}",
                            "" if b.get("no_model") else f"{b['resid']:+.0f}",
                            f"{b['dropped_ns']:.0f}",
                            f"{b['meas_full']:.0f}",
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
    ap.add_argument("--path", default="all", choices=["all", "both", "2", "4"],
                    help="'all' (default) renders the combined figure AND the "
                         "two per-path ones; 'both' only the combined; '2' / "
                         "'4' only that half")
    a = ap.parse_args()
    want = {"all": [(2, 4), (2,), (4,)], "both": [(2, 4)],
            "2": [(2,)], "4": [(4,)]}[a.path]

    # drawn = the rendered bar length (every segment carries max(its model
    # value, its label-fit minimum)).  Known only after the first draw, so the
    # table prints after the renders.
    wide, combined = None, None
    for paths in want:
        bars = load_bars(paths)
        stem = ("gdir_lat_breakdown" if len(paths) == 2
                else f"gdir_lat_breakdown_p{paths[0]}")
        print(f"\n=== {stem}: {len(bars)} bars ===")
        # PNG + PDF only (user 2026-08-20): the annotated render is no longer
        # emitted; draw(..., annotated=True) still works if it is ever wanted.
        for ext in ("png", "pdf"):
            wide = draw(bars, HERE / f"{stem}.{ext}", annotated=False,
                        combined=len(paths) == 2)
        if len(paths) == 2:
            combined = bars

    # THE CSV AND THE AUDIT TABLE ALWAYS COVER ALL EIGHT BARS, whatever --path
    # rendered: data/segments_drawn.csv is the figure's frozen account, not a
    # log of the last render.
    if combined is None:
        combined = load_bars((2, 4))
        for b in combined:
            b.setdefault("drawn", float("nan"))
    print(f"\ndropped from every bar: {' + '.join(DROPPED)}")
    # THE BOOKKEEPING TABLE (work order rule 2: print it before the figure is
    # believed).
    print(f"{'bar':<21}{'path':>5}{'full':>6}{'drop':>6}{'meas':>6}"
          f"{'model':>7}{'resid':>7}{'drawn':>7}")
    for b in combined:
        # A NO-MODEL BAR PRINTS DASHES, never a 0 that reads as "the model
        # says zero".  Its measurement is the only quantity it has.
        mdl = "--" if b.get("no_model") else f"{b['model']:.0f}"
        res = "--" if b.get("no_model") else f"{b['resid']:+.0f}"
        print(f"{label(b):<21}{b['path']:>5}{b['meas_full']:>6.0f}"
              f"{b['dropped_ns']:>6.0f}{b['meas']:>6.0f}{mdl:>7}"
              f"{res:>7}{b['drawn']:>7.0f}")
    # per-segment account for the four write bars.  `unexplained` = measured -
    # model, the block drawn unnamed and hatched at the end of the bar (Dev
    # Data Push 56 is IN the device bars' model since 2026-09-02, priced on
    # the twin's anchor bar, so here it is a test); the CSV's residual column
    # keeps this figure's long-standing sign, model - measured.
    print("\nwrite bars, segment by segment:")
    for b in combined:
        if b["kind"] != "W":
            continue
        if b.get("no_model"):
            print(f"  {label(b):<21} (no model -- see NT_CSV)")
            print(f"  {'':<12} measured {b['meas']:.0f} ns, drawn undivided; "
                  f"TOR residency {b['nt_res_ns']:.0f} ns "
                  f"({b['nt_res_at']}), an observation beside the bar and "
                  f"never a segment of it")
            continue
        segs = "  ".join(f"{BUCKET[k][0]} {ns:.0f}" for k, ns in b["segs"])
        print(f"  {label(b):<21} {segs}")
        print(f"  {'':<12} model {b['model']:.0f}  measured {b['meas']:.0f}  "
              f"unexplained {b['meas'] - b['model']:+.0f}  "
              f"({b['meas_full']:.0f} full - {b['dropped_ns']:.0f})")
    write_data_csv(combined, wide)


if __name__ == "__main__":
    main()
