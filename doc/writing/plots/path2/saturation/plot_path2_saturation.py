#!/usr/bin/env python3
"""plot_path2_saturation.py — Path 2 and Path 4 saturation: bandwidth to host
DRAM.

ONE FIGURE PER PATH, ONE PLOT PER FIGURE (user, 2026-09-02).  Four decisions,
all the user's, and this file draws only their result:

  * ONE PATH PER FIGURE.  Section 4 gives Path 2 and Path 4 a saturation slot
    each, so `--path 2` draws IntraC with the InterD rules and `--path 4` draws
    InterC with the InterC/D rules.  There is no combined render.
  * EACH PATH'S FIGURE LIVES IN ITS OWN DIRECTORY.  This script writes
    ../../path2/saturation/path2_bw_saturation_devrules.* and
    ../../path4/saturation/path4_bw_saturation_devrules.* (the `_devrules`
    suffix since 2026-09-10; the plain name is the curve+table cut's, see
    DEVRULES_SUFFIX below).  The SCRIPT and the frozen
    data stay here, because Path 2 and Path 4 are one run and splitting the
    script would give two freezes that could drift apart; only the renders
    travel (path4/saturation/SHARED.md points back).
  * READ AND WRITE SHARE ONE PLOT AND ONE AXIS.  Not two stacked panels: one
    box, one y axis in GB/s, read and write series together.
  * EVERY LINE HAS ITS OWN COLOUR AND ITS OWN LEGEND ENTRY.  Nothing is named
    on the plot any more, and no two lines share a hue.

THE TWO HDM HOST CURVES ARE NOT DRAWN (user, 2026-09-02).  LH-HDM and RH-HDM
are a HOST core reading device-attached memory, which is neither Path 2 nor
Path 4; understanding/figure_plan.zh.md decision 5 gives that home no slot of
its own.  The rows stay in data/host_saturation.csv -- nothing was re-frozen --
and there is no write ladder for them at all (figures work order F4.4).  Quote
18.0 and 15.5 GB/s in prose; do not point at them.

THE EIGHT SERIES.  Host read, the host's two write kernels, and the device's
five operating points:

    IntraC R          an LS core reads LS DRAM
    IntraC NT W       the same cores store full lines non-temporally
    IntraC W          the same cores store ordinarily (read-for-ownership)
    RdCurr            the device reads the same memory, `nc` -- nothing installed
    RdShared          the device reads it, `shared` -- the line IS installed
    NC Push           the device stores to it, `nc_push` / ItoMWr
    NC                the device stores to it, `nc` / WOWrInvF
    RdOwn             the device stores to it, `owned` / RdOwnNoData

EVERY DEVICE RULE IS NAMED BY ITS REQUEST, NOT BY ITS REQUESTER (2026-09-06,
user: "现在的 InterC R 什么的改成 RdCurr").  The three write rules have been
named that way since 2026-09-03; the read rule was still "InterD R" /
"InterC/D R", which named the agent twice -- one figure draws one path, so
every rule on it is that path's device.  What separates the five rules is
WHICH REQUEST the device made.  The keys in this file and in data/ do not
move: `nc` / `shared` / the three write hints.

Path 4 is the same eight with the home moved to socket 0: InterC on the host
curves and the same five device rules.

WHY THE HOST ROWS ARE CURVES AND THE DEVICE ROWS ARE RULES.  The thread count
is the only offered-load control this platform exposes; the device bitstream
has no issue-rate throttle (TGEN_MODE_REG exposes only SERIALIZE / FENCE_WR /
DUAL_PORT; TGEN_GAP is absent from main, and the branch version arms on
completion, which throttles concurrency rather than offered rate).  So a device
path is one operating point with no x position, drawn as a horizontal rule at
its own height, and read against the host curves at the thread count where they
cross it.

NEITHER DEVICE READ RULE IS A LOWER BOUND, and that has to be said in words
because the dash cannot say it.  ../../path1/saturation reserves a DASHED
device rule for a level that IS a lower bound -- one sitting on our own issue
engine.  This figure dashes its read rule only to separate it from the two
store rules, so the two figures do NOT share a dash meaning and each caption
defines its own.  The test that matters: both levels move <= 0.3 % between one
and two AXI request ports, so both are real ceilings.

ALL DEVICE LEVELS ARE DRAWN AT TWO AXI REQUEST PORTS.  ONE port saturates a
one-request-per-PLD-cycle interface at ~398 Mops/s, so a level at that number
would be the GENERATOR's ceiling rather than the path's.

BOTH READ HINTS ARE DRAWN (2026-09-06, user: "图里也要画出 rd_shared").
From 2026-09-01 to that date only `nc` was on the box.  The two answer
different questions and the figure now carries both:

  * RdCurr, 51.0 / 50.4 GB/s at two ports, is THE PATH'S ceiling.  The AXI
    interface is at its one-request-per-port-per-cycle limit AND the CXL
    link's H2D flit slots are 0.99 full, so it is where the platform tops out.
  * RdShared, 8.16 / 8.12 GB/s, is THE DEVICE'S ceiling: the rate at which the
    DCOH can install a line in its 256 KiB host-memory cache and evict
    another, one every 7.9 ns.  It is the same number from DRAM, from a dirty
    host core and from a clean LLC copy, near or far, so it is a property of
    the device and not of this path -- which is exactly why it belongs beside
    RdCurr rather than instead of it.  Read together they are the price of
    allocation: 6.2x.

RdShared IS DRAWN IN RdCurr's HUE, with a long dash instead of the short one.
Every other line on this figure has a hue to itself and this one deliberately
does not.  A grid search over the whole sRGB cube for a ninth hue -- the
dataviz skill's validate_palette.js, the same admission rule the seventh hue
passed (normal-vision dE >= 15 and CVD dE >= 8 against all eight hues in
service, contrast >= 3:1, inside the L and chroma bands) -- returns 28 hexes,
ALL purple at H 290-297 and ALL on the normal-vision floor: the best, #5c04c4,
is 15.7 from #345bfa (RdOwn) and 16.0 from #974dbf (NC Push).  A third purple
among five flat rules reads worse than two greens, and it would encode
nothing: these two rules are one agent's one request under two hints.  So hue
groups them, texture separates them, the legend names them.  Search in log.md.

Host arms are TSC-timed and device arms are timed on the FPGA 400 MHz PLD
clock.  Both are RATES, which is what makes a shared bandwidth axis
legitimate; it is latencies from the two frames that must never be mixed.

THE HOST SERIES COME FROM THE THREAD LADDER SINCE 2026-09-04 (HOST_SOURCE =
"selfload"; user: "saturation bwlat queue breakdown 都是在描述一件事情，要有
consistency"; figure_plan decision 12).  data/host_selfload.csv is frozen by
extract_selfload_saturation.py from the SAME stamp the bw-lat curve and the
queue bar freeze, so the three slots of a path describe one traffic: N
pressure threads streaming the path flat out, the pressure pool re-split over
the released threads at every rung so no read re-hits the LLC (ds rev 2).
The cold-pass ladders that stood here (data/host_saturation.csv, bw_run
--cold-pass 512 MiB; data/host_saturation_wr.csv, wr_saturation) stay frozen
and undrawn: on Path 4 the cold pass makes the far home write once per line
read and tops at 62 GB/s where the steady stream reaches ~98, and its `W` was
an RFO + CLFLUSHOPT sweep where the ladder's `W` is the same-operation
seed + CLFLUSH kernel the bw-lat `Host W` curve is.  Both old ceilings are
quoted in prose, not drawn.  HOST_SOURCE = "coldpass" redraws the old figure.

Reads only data/ (FIGURE_ANATOMY.md s2); the reduction from log/ is
extract_selfload_saturation.py (host, since 2026-09-04), extract_path2_data.py
(device rules; its host half is the superseded cold pass) and
extract_write_series.py (the superseded host write sweeps + the device write
rules).  Furniture is ../../paperstyle.py; this file owns only the data encoding.

Usage:
    python3 .../plot_path2_saturation.py               # both paths
    python3 .../plot_path2_saturation.py --path 4      # one path
    python3 .../plot_path2_saturation.py --solve       # axis candidates

    Run as a NORMAL USER, not under sudo: matplotlib is a --user install here.
"""
from __future__ import annotations

import argparse
import csv
import math
import os
import sys
import textwrap

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.ticker import FixedLocator, FuncFormatter

# ── shared ink/furniture tokens ─────────────────────────────────────────────
# The canvas, the frame, the grid, the type sizes and the legend look are NOT
# local decisions - they come from doc/writing/plots/paperstyle.py so the
# paper's figures match.  Spec: doc/writing/plots/PLOT_STYLE.md.
sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
from paperstyle import (INK, LEGEND_KW, FIG_W_DESIGN, FIG_H_PAIR,   # noqa: E402
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS, FS_D_LEGEND,
                        D_DATA_LW, D_MARKER_SIZE, D_MARKER_EDGE_LW,
                        D_TOP_PAD_IN,
                        apply_design_rc, frame_axes_design, ink_overflow,
                        fit_left_margin,
                        autosize_legend, polyline_clearance)

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
PLOTS = os.path.dirname(os.path.dirname(HERE))          # doc/writing/plots

INK2 = "#555555"
FS_X_TICK = FS_Y_TICK = FS_D_TICK
FS_X_AXIS = FS_D_X_AXIS
FS_Y_AXIS = FS_D_Y_AXIS
TS_TITLE = 12.0      # annotated render only
TS_FOOT = 8.5        # annotated render only
FOOTNOTE_WRAP = 92

# ── colours: ONE ROLE, ONE HUE ──────────────────────────────────────────────
# User 2026-09-02: "each line should be in different color, and labeled in
# legend."  The map is shared with ../../path1/saturation so all four path
# figures read as one set:
#
#     role                       hue                       drawn in
#     host read                  #236292 / #924239   reg.   all four
#     host write, RFO store      #d87495  rose              all four
#     host write, NT full line   #8c8de6  periwinkle        path 2 / path 4
#     device read, nc + shared   #468f63 / #bd8a20   reg.   all four
#                                (ONE hue for both, texture tells them apart)
#     device store ItoMWr        #974dbf  violet            all four
#     device store WOWrInvF      #36b8c4  teal              all four
#
# The two REGISTERED hues (PLOT_STYLE.md sC2) do not move.  Validated as a WHOLE
# SIX-HUE SET, both figures, `validate_palette.js --mode light --pairs all`:
# ALL CHECKS PASS (log.md has the reports and the rejected candidates).  Worst
# CVD pair is #36b8c4 <-> #d87495 at deutan dE 6.9, in the validator's 6-8
# floor band, legal ONLY with a secondary encoding: those two are a MARKED
# CURVE against a FLAT DASH-DOT RULE.  Worst normal-vision pair is
# #974dbf <-> #8c8de6 at dE 15.2.
C_HOST_R_NEAR = "#236292"     # blue       - IntraC   (home on socket 1)
C_HOST_R_FAR = "#924239"      # red        - InterC   (home on socket 0)
C_HOST_W_RFO = "#d87495"      # rose       - the host RFO store
C_HOST_W_NT = "#8c8de6"       # periwinkle - the host non-temporal store
C_DEV_R_NEAR = "#468f63"      # green      - InterD
C_DEV_R_FAR = "#bd8a20"       # brown      - InterC/D
C_DEV_ITOMWR = "#974dbf"      # violet
C_DEV_WOWRINVF = "#36b8c4"    # teal
# THE SEVENTH HUE (D8c, 2026-09-02): the third device write opcode.
# #345bfa, OKLCh L 0.55 / C 0.24 / H 267, a blue-violet.  Chosen by GRID
# SEARCH over the whole hue circle with the dataviz skill's
# validate_palette.js, because the plan's three named candidates all FAILED:
#   #a3287f magenta  normal dE 11.2 vs #974dbf   REJECTED
#   #6b7a1a olive    normal dE  8.2 vs #468f63, 14.3 vs #bd8a20   REJECTED
#   #c2611f orange   normal dE 14.2 vs #d87495, 10.0 vs #bd8a20   REJECTED
# The search required, against ALL EIGHT hues in service across the four
# saturation palettes: normal-vision dE >= 15, CVD dE >= 8 (not just against
# the two dash-only device write rules, which is what the plan asked -- a
# green candidate cleared those two by 20+ and collided with the P1 host green
# at CVD 3.0), contrast >= 3:1, and inside the L / chroma bands.  73 hexes
# clear all of that and they cluster at H 261-294; #345bfa is the one with the
# best CVD margin among the calmer ones.
# MEASURED, this hue against each of the eight (normal / CVD):
#   #236292 16.6 / 16.0   #8c8de6 17.7 / 13.2   #974dbf 17.0 /  9.4
#   #924239 31.9 / 29.9   #468f63 29.5 / 27.2   #36b8c4 27.3 / 24.3
#   #d87495 30.8 / 20.4   #bd8a20 38.6 / 35.0
# so its own worst edges are 16.6 normal and 9.4 CVD, both over the floors,
# and on all four palettes it is NEVER the worst pair -- every WARN the
# validator reports (#36b8c4 vs #d87495 at 6.9 deutan, and the sub-3:1
# contrast of #d87495 / #8c8de6 / #bd8a20 / #36b8c4) is pre-existing.
# Full search and the rejected candidates: this figure's log.md, PLOT_STYLE.md sC2.1b.

HOST_LW = D_DATA_LW           # 2.0 on the design canvas -> 1.0 pt printed
HOST_MS = D_MARKER_SIZE       # 8.5 -> 4.3 pt printed
DEV_LW = D_DATA_LW            # a device rule is DATA, not furniture
# Line styles, so colour is never alone (PLOT_STYLE.md sC1 rule 1).
DASH_DEV_R = (2.5, 2.5)
# The allocating read: SAME hue as RdCurr, long dash.  At design linewidth 2.0
# a 7.0/2.5 dash and a 2.5/2.5 dash are the two most separable even textures
# this set has left, and neither collides with the three store rules (dotted,
# dash-dot, dash-dot-dot).
DASH_DEV_R_SHARED = (7.0, 2.5)
DASH_ITOMWR = (0.8, 1.6)
DASH_WOWRINVF = (4.0, 1.6, 0.8, 1.6)
C_DEV_RDOWNNODATA = "#345bfa"  # blue-violet - the ALLOCATING write
# dash-dot-dot, so the third device write rule is told apart by texture as
# well as hue: ItoMWr is dotted, WOWrInvF dash-dot, this one dash-dot-dot.
DASH_RDOWNNODATA = (4.0, 1.6, 0.8, 1.6, 0.8, 1.6)

# The device's two READS, in drawing / legend order.  Named by the D2H opcode
# the hint emits, like the write rules; the KEY stays the hint, because that is
# what data/device_ceiling.csv and the run's corner strings say.  Both are
# drawn since 2026-09-06; before that DEV_HINT picked exactly one.
DEV_RD_HINTS = [("nc", "RdCurr", DASH_DEV_R),
                ("shared", "RdShared", DASH_DEV_R_SHARED)]
DEVICE_PORTS = 2
MOPS_TO_GBS = 64.0 / 1e9 * 1e6

# THIS SCRIPT IS NO LONGER THE DEFAULT CUT (user, 2026-09-10).  The paper
# figure `<group>/saturation/<stem>.pdf` is now the curve+table render of
# `../../plot_saturation_tables.py` -- the host curves in a half-width plot and
# the device's operating points in a table beside it.  What this file draws --
# the same host curves with the device as horizontal RULES in the same box --
# is kept, under `<stem>` + DEVRULES_SUFFIX.  Nothing else changed: same data,
# same canvas, same palette, same assertions.  `stem` below is the figure's
# IDENTITY, and the table renderer reads it from here.
DEVRULES_SUFFIX = "_devrules"

# ── the two paths ───────────────────────────────────────────────────────────
PATHS = {
    "2": dict(arm="intra-socket", host="IntraC", target="LS DRAM", dev="InterD",
              group="path2", stem="path2_bw_saturation", title="path2",
              c_host_r=C_HOST_R_NEAR, c_dev_r=C_DEV_R_NEAR,
              # y_lim 180 -> 185 on 2026-09-04 (the thread-ladder source):
              # the near read now peaks at 137.4 GB/s at N = 16, under the
              # 3-row legend, and at 180 the box cleared it by 4.5 pt (floor
              # 6.0).  Same trick as Path 4: the ticks stop at 160, only the
              # headroom above the last one moves.
              # 185 -> 220 on 2026-09-08, and for the same reason one more
              # time: PLOT_STYLE.md s2 put the legend on the figure's ONE type
              # size, 20.0 pt, where the sizer used to walk it down to 16.0.
              # A 3-row block of 20 pt type is 0.86 in of a 2.83 in plot box --
              # 30 % of the height -- so at 185 it sat 12.9 pt INTO the IntraC
              # NT W plateau, and no shape clears it: ncol 4 would be 6.8 in
              # wide in a 5.6 in box, the L is a row TALLER, and the packing is
              # already at this set's tight values.  Measured, one block ncol 3
              # at 20 pt: 185 -> -12.9 pt, 200 -> -2.7, 210 -> +3.9 (under the
              # 4.0 pt floor), 215 -> +7.0, 220 -> +9.9, 240 -> +20.6.  220 is
              # the first round value with the ~10 pt of daylight the panel
              # carried before, and the TICKS DO NOT MOVE: 0/40/80/120/160 as
              # before, only the headroom above the last one.
              y_ticks=[0, 40, 80, 120, 160], y_lim=(0.0, 220.0),
              note="Both agents read memory homed on the local socket (LS), the "
                   "requester's own socket -- the near home. Path 4 is the same "
                   "uncached read with the home moved to the remote socket (RS), "
                   "and it is drawn in its own figure."),
    "4": dict(arm="inter-socket", host="InterC", target="RS DRAM",
              dev="InterC/D",
              group="path4", stem="path4_bw_saturation", title="path4",
              c_host_r=C_HOST_R_FAR, c_dev_r=C_DEV_R_FAR,
              # y_lim 120 -> 130 on 2026-09-02 (D8c), MEASURED.  The
              # seventh legend entry turned a 2-row box into a 3-row one and
              # its bottom edge came down onto the InterC NT W plateau
              # (94.0 GB/s): 12.5 pt of clearance before, 0.6 pt after.  The
              # TICKS do not move -- 0/40/80/120 as before -- only the
              # headroom above the last one, which is the same trick the
              # breakdown pair uses to hold its "800" label (x 0-820).
              # Measured: 120 -> 0.6 pt, 130 -> 12.9, 140 -> 23.4.  130
              # restores the pre-D8c 12.5.  Levers tried and rejected first,
              # in PLOT_STYLE.md's order: legend packing is already at this
              # figure's tight values; ncol=4 makes it 2 rows again and
              # clears (20.2 / 12.3 pt) but runs "RdOwnNoData" 24-38 px OFF
              # THE CANVAS (ink_overflow); ncol=2 is 4 rows and covers the
              # curve on both paths.
              # 130 -> 80 on 2026-09-03, when the NT write curve was
              # withdrawn (HOST_WR_KERNELS), and 80 -> 130 again on
              # 2026-09-04 when the user put it back.  That curve is this
              # panel's tallest series at 94.0 GB/s and the axis is sized for
              # it: at 80 it would run off the top, and at 120 the 3-row
              # legend sits 0.6 pt off its plateau.  The ticks stop at 120
              # either way -- only the headroom above the last one moves,
              # the same trick the breakdown pair used to hold its "800"
              # label.  Measured: 120 -> 0.6 pt, 130 -> 12.9, 140 -> 23.4.
              # 130 -> 155 on 2026-09-08, the same 20.0 pt legend as Path 2
              # (PLOT_STYLE.md s2).  The 3-row block at 20 pt sat 13.2 pt into
              # the InterC R plateau (96.0 GB/s) at 130.  Measured: 130 ->
              # -13.2 pt, 145 -> +2.3 (under the 4.0 pt floor), 150 -> +6.8,
              # 155 -> +11.0, 160 -> +15.0.  155 keeps the ~12 pt of daylight
              # this panel was sized for on 2026-09-02, and the ticks stay at
              # 0/40/80/120.
              y_ticks=[0, 40, 80, 120], y_lim=(0.0, 155.0),
              note="Both agents read memory homed on the remote socket (RS), one "
                   "UPI hop from the requester -- the far home. Path 2 is the "
                   "same uncached read with the home on the requester's own "
                   "socket, and it is drawn in its own figure."),
}
# The device's store opcodes, in the order the legend lists them.
# D8c (2026-09-02): three device write opcodes, in drawing / legend order.
# NAMED BY THEIR HINT SINCE 2026-09-03 (user: "itomwr -> nc push, wowrinvf ->
# nc" and "remove the rdownnodata curve in saturation figure, put rdown on it
# instead").  The rules and the measurements behind them do not move; only the
# labels do.  RdOwnNoData is the D2H opcode the `owned` write emits, and it is
# the SAME ownership request RdOwn makes, answered without data because the
# device is about to overwrite the whole line -- so its rule is called RdOwn.
# The HINT stays the key, because that is what the run's corner strings say.
# The read rule keeps "<requester> R": it is the `nc` hint, RdCurr, a
# non-allocating read, a different request from all three of these.
DEV_WR_HINTS = [("nc_push", "ItoMWr", C_DEV_ITOMWR, DASH_ITOMWR),
                ("nc", "WOWrInvF", C_DEV_WOWRINVF, DASH_WOWRINVF),
                ("owned", "RdOwn", C_DEV_RDOWNNODATA, DASH_RDOWNNODATA)]
# The host's two write kernels, likewise.
# THE NON-TEMPORAL CURVE: withdrawn 2026-09-03 (user: "remove interC nt w
# curve") and PUT BACK 2026-09-04 (user: "add the host nt w back"), on both
# panels.  What the one-day removal established, and what the caption now has
# to carry, is that it answers a DIFFERENT question from every other series
# here: an NT store bypasses the cache, takes no ownership and books no RFO
# (`dram_rw_bwlat` phase 0: 0.001-0.066 directory lookups per op against
# 1.001-1.061 for a cold read).  It stays because it is the write ceiling a
# reader will otherwise assume the RFO curve is.
HOST_WR_KERNELS = [("nt", "NT W", C_HOST_W_NT, "^"),
                   ("rfo", "W", C_HOST_W_RFO, "s")]

# ── which host source ───────────────────────────────────────────────────────
# "selfload": data/host_selfload.csv, the thread ladder (the figure of record
#             since 2026-09-04).  Write kernels are the ladder's: `nt` and `wb`.
# "coldpass": the two superseded freezes, for reproducing the pre-09-04 figure.
HOST_SOURCE = "selfload"
HOST_WR_KERNELS_SELFLOAD = [("nt", "NT W", C_HOST_W_NT, "^"),
                            ("wb", "W", C_HOST_W_RFO, "s")]

# ── axes ────────────────────────────────────────────────────────────────────
# BOTH AXES ARE LINEAR AND BOTH START AT 0 (user 2026-08-20).  A linear y was
# tried on 2026-08-13 against a log2 x and reverted the same day, because
# mixing the two scales reads as a distorted plot; making BOTH linear is the
# version that fixes that complaint.  What it costs is the low end of the x
# axis: 1, 2 and 4 threads land in the leftmost 16 % of the box.
# The ladder's top rung is 31 (every pressure core the socket has beside the
# probe's), so the axis runs to 31 since 2026-09-04; the cold pass stopped at
# 24 (its 32-thread point was excluded as a harness artifact).
X_TICKS = [0, 1, 2, 4, 8, 16, 24, 31] if HOST_SOURCE == "selfload" \
    else [0, 1, 2, 4, 8, 16, 24]
X_LIM = (0.0, 32.8) if HOST_SOURCE == "selfload" else (0.0, 25.5)
# Y IS SOLVED PER PATH now that each path has its own figure (--solve).
# Path 2 spans 4.3 to 134.0 GB/s and takes 0..180, gridline every 40.  Path 4
# spans 3.2 to 94.0 and takes 0..120, same gridline.

# ── the canvas ──────────────────────────────────────────────────────────────
# The frozen design canvas, identical to Figure 3 (user 2026-08-19): 6.6 x 3.55
# in, included at \columnwidth -> ~0.505 print scale.  PLOT_STYLE.md s1b: never
# resize a canvas to fix a layout.
FIG_W = FIG_W_DESIGN
PLOT_H = FIG_H_PAIR
BOTTOM_PAD_IN = 0.57

# ── the legend SIZES AND SHAPES ITSELF (2026-09-07) ─────────────────────────
# Author: "doc/writing/plots/path1/saturation 这些 saturation 的图例能不能尽可能
# 大一点。不遮挡图就行。可以像 p3p4 的 breakdown 那样不规则 legend".  The values
# below are the SAME ones ../../path1/saturation/plot_path1_saturation.py runs
# and the reasoning is written out there; the four saturation panels are one
# set, so they share the ceiling, the floor, the shape list and the daylight
# floor.  What they no longer share is the SIZE: paperstyle.autosize_legend()
# walks down from the ceiling per panel and takes the first size that still
# clears every drawn line, trying one block at each column count and then the
# L -- a corner block with a one-column tail under it -- at each size.  One
# size for four panels is one size chosen for the tightest of them.
#
# The hand-picked walk this replaces, for the record: FS_LEG 14.0 -> 13.0 on
# 2026-09-02 (D8c), because the four figures ran ONE size and Path 1 had to
# drop (there ncol=4 was not available); this figure did not need it and gained
# 22.1 / 14.1 pt of clearance from it.  Then 12.2 / ncol 4 on 2026-09-06, with
# the eighth entry.  12.2 printed at 3.03 pt at this panel's true 0.248 include
# scale (../../path1/caption.tex, "INCLUDE WIDTH") -- half PLOT_STYLE.md s2's
# floor, which is what the author was reading when they asked.
# THE FLOOR IS THE CEILING (2026-09-08, PLOT_STYLE.md s2): one size carries
# every figure -- ticks, both axis titles and the legend alike -- so the walk
# searches the SHAPE (ncol, the L split, the corner) and never the type size.
# FS_LEG_FLOOR = 11.0 is deleted with the walk it fed.
FS_LEG_CEIL = FS_D_LEGEND     # 20.0 = the one size, FS_D_TICK
FS_LEG_STEP = 0.5
LEG_NCOLS = (1, 2, 3, 4, 5, 6, 7, 8)
LEG_SPLIT_TOPS = [(nc, nc * rows) for nc in (2, 3, 4) for rows in (1, 2)]
LEG_MIN_GAP_IN = 0.055
LEG_CLEAR_PT = LEG_MIN_GAP_IN * 72.0      # the same floor, for the report
# A FIXED HANDLE LENGTH IN POINTS at every size, not the em-relative
# handlelength.  A dash pattern is legible in POINTS, not in ems, and five of
# the eight handles ARE dash patterns, so handlelength 1.9 would spend on a
# longer dash exactly the width the type wants.  23.2 pt is what handlelength
# 1.9 drew at the old FS_LEG 12.2 -- the handle is unchanged from the shipped
# render and only the type grew.  Same number, same reasoning and the same
# rejected 16.0 pt as the Path 1 / Path 3 script, where it is written out.
LEG_HANDLE_PT = 23.2
# PACKING, TIGHTENED WITH THE SIZER (2026-09-07).  Every one of these is in
# FONT-SIZE units, so the box grows with the type and the only way to buy a
# point of type is to spend less em per entry.  0.25 / 0.12 / 0.55 / 0.15 ->
# 0.14 / 0.06 / 0.18 / 0.08 is what lifts the four panels from 14.5-20.5 pt to
# 17-22 (measured, all four; the walk is in log.md).  White between columns is
# not what a reader reads; the glyphs are.  It is still LOOSER in printed
# inches than the set ran at 12.2 pt, because an em is bigger now.
LEG_PACK = dict(handletextpad=0.14, labelspacing=0.06,
                columnspacing=0.18, borderpad=0.08)


def read_csv(path):
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def row_major(handles, ncol):
    """Reorder handles so a matplotlib legend READS left to right.

    matplotlib fills a multi-column legend COLUMN by column, so with ncol 4 and
    eight entries the top row is entries 0, 2, 4, 6 -- the reader's first line
    is "IntraC R, IntraC W, RdShared, NC" and RdShared arrives before RdCurr.
    Harmless at ncol 3 and two rows of the OLD six entries; not harmless now
    that the two read rules must sit side by side.  Feeding the transpose in
    puts the drawing order back on the page in reading order.
    """
    nrow = -(-len(handles) // ncol)
    out = []
    for c in range(ncol):
        for r in range(nrow):
            i = r * ncol + c
            if i < len(handles):
                out.append(handles[i])
    return out

def report_legend_clear(fig, ax, arts, drawn):
    """Print where the sized legend sits and what it came closest to.

    PLOT_STYLE.md: margins and limits are measured, not guessed.  A legend that
    hides a device rule loses a data point silently, so the clearance is
    re-measured on every render and printed -- the numbers in log.md come from
    here, and a regression prints WARNING instead of looking fine.

    The number is paperstyle.polyline_clearance()'s -- THE SAME measurement
    autosize_legend() sized against, so the report and the choice cannot
    disagree -- and it is measured from the EDGE of the ink, because `drawn`
    carries each line's own half-width (a marker's radius plus half its edge,
    or half a rule's linewidth).  Until 2026-08-20 the check tested the plotted
    POINTS only and passed a layout in which the IntraC line ran under the
    legend between its 8- and 16-thread points; the sampler walks the SEGMENTS.
    """
    rend = fig.canvas.get_renderer()
    boxes = [a.get_window_extent(rend) for a in arts]
    inv = ax.transData.inverted()
    for i, b in enumerate(boxes):
        (x0, y0), (x1, y1) = (inv.transform((b.x0, b.y0)),
                              inv.transform((b.x1, b.y1)))
        print("legend block %d in data coords: x %.2f-%.2f threads, "
              "y %.1f-%.1f GB/s" % (i + 1, x0, x1, y0, y1))
    near = sorted((polyline_clearance(fig, ax, [(xs, ys, halo)])(boxes), label)
                  for label, xs, ys, halo in drawn)
    gap, label = near[0]
    if gap < LEG_MIN_GAP_IN:
        print("WARNING: the legend is %.1f pt from %s -- under the %.1f pt "
              "floor" % (gap * 72.0, label, LEG_CLEAR_PT))
    else:
        print("legend clear: nearest ink is %s, %.1f pt from the box "
              "(segments and marker radii tested, floor %.1f pt)"
              % (label, gap * 72.0, LEG_CLEAR_PT))
    return gap


# ── the figure: TWO panels, one x axis ─────────────────────────────────────
# The retired single-panel read-only render, and the ~250 lines of measured
# device-label pocket finding that only its geometry needed, came off on
# 2026-09-02 with the read/write merge; git has them.  What survives is the
# two-panel render below and the checks that still apply to it.
# The same shape ../../path1/saturation draws under --write,
# and for the same reason: the read and the write ceilings do not share a
# readable scale.  Here they are closer than on path1 (165 against 116 GB/s
# rather than 247 against 63), so a single axis would FIT -- but the near
# write curve would then run straight through the far READ curve for its whole
# length (116 crossing 100), and a reader cannot tell two crossing lines of
# different directions apart by marker alone.  Two panels keep each direction
# on its own axis and keep the thread counts aligned between them.
#
# The read panel here is a SIMPLIFIED redraw of draw()'s: the committed
# single-panel figure's device-rule label placement is ~150 lines of measured
# pocket-finding tied to that canvas's geometry, and none of those measurements
# hold once the axes are 1.75/1 of a taller figure.  The committed figure is
# untouched and stays the authority for the read-only panel.


def place_corner_zero(fig, ax):
    """Draw the single origin "0", lined up with BOTH tick-label runs.

    User request 2026-08-27: "调整0的位置 和x轴其他数字持平 和y轴其他数字持平".
    An offset in points cannot do that -- the x labels sit under the bottom
    spine and the y labels sit left of the y spine, two different distances
    from the corner -- so the position is MEASURED: vertically the TOP of the x
    tick-label row (every label is a digit, so a shared top edge is a shared
    baseline), horizontally the RIGHT edge of the widest y tick label.

    Must run AFTER fit_left_margin(), which moves the axes and every label with
    it; the text is placed in figure coordinates and does not follow.
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    xs = [t for t in ax.get_xticklabels() if t.get_text()]
    ys = [t for t in ax.get_yticklabels() if t.get_text()]
    if not xs or not ys:
        return None
    top = min(t.get_window_extent(r).y1 for t in xs)
    right = max(t.get_window_extent(r).x1 for t in ys)
    W, H = fig.get_figwidth() * fig.dpi, fig.get_figheight() * fig.dpi
    t = fig.text(right / W, top / H, "0", ha="right", va="top",
                 fontsize=FS_Y_TICK, color=INK)
    print("corner 0 at the x label row's top (y %.1f px) and the y column's "
          "right edge (x %.1f px)" % (top, right))
    return t


def host_rows(host, arm):
    """(threads, GB/s) for one read arm, sorted."""
    if HOST_SOURCE == "selfload":
        pts = [(int(r["threads"]), float(r["gb_s_median"]))
               for r in host if r["arm"] == arm and r["kernel"] == "rd"]
    else:
        pts = [(int(r["threads"]), float(r["mops_median"]) * MOPS_TO_GBS)
               for r in host if r["arm"] == arm]
    return sorted(pts)


def host_band(host, arm):
    """(lo, hi) GB/s lists for the read arm, in host_rows() order."""
    if HOST_SOURCE == "selfload":
        rows = sorted((r for r in host if r["arm"] == arm and r["kernel"] == "rd"),
                      key=lambda r: int(r["threads"]))
        return ([float(r["gb_s_min"]) for r in rows],
                [float(r["gb_s_max"]) for r in rows])
    rows = sorted((r for r in host if r["arm"] == arm),
                  key=lambda r: int(r["threads"]))
    return ([float(r["mops_min"]) * MOPS_TO_GBS for r in rows],
            [float(r["mops_max"]) * MOPS_TO_GBS for r in rows])


def host_wr_kernels():
    return HOST_WR_KERNELS_SELFLOAD if HOST_SOURCE == "selfload" else HOST_WR_KERNELS


def host_wr_rows(host_wr, arm, kernel):
    """(threads, GB/s stored) for one write arm+kernel, sorted."""
    if HOST_SOURCE == "selfload":
        pts = [(int(r["threads"]), float(r["gb_s_median"]))
               for r in host_wr if r["arm"] == arm and r["kernel"] == kernel]
    else:
        pts = [(int(r["threads"]), float(r["gbs_stored_median"]))
               for r in host_wr if r["arm"] == arm and r["kernel"] == kernel]
    return sorted(pts)


def dev_read_level(dev, target, hint):
    """One device read level, GB/s.  KEYED BY PORT COUNT TOO: without it a
    dual-port row with the same path+hint silently OVERWRITES its single-port
    twin -- no error, no missing rule, just a level that quietly means
    something else."""
    by_key = {(r["path"], r["hint"], int(r.get("ports") or 1)):
              float(r["mops_median"]) * MOPS_TO_GBS for r in dev}
    key = (target, hint, DEVICE_PORTS)
    if key not in by_key:
        raise SystemExit("device_ceiling.csv has no hint=%s ports=%d row for %s"
                         % (hint, DEVICE_PORTS, target))
    return by_key[key]


def dev_write_level(dev_wr, target, hint):
    for r in dev_wr:
        if r["path"] == target and r["hint"] == hint:
            return float(r["gbs_median"]), r["note"]
    return None, None


def footnote_paras(cfg, host, host_wr, dev, dev_wr):
    """The annotated render's footnotes, built from the rows this figure draws,
    so a number in the text cannot drift away from the number in the box and
    cannot quote a curve that is not on it."""
    arm, h, t, d = cfg["arm"], cfg["host"], cfg["target"], cfg["dev"]
    rd = host_rows(host, arm)
    lvl = dev_read_level(dev, t, "nc")
    by_key = {(r["path"], r["hint"], int(r.get("ports") or 1)):
              float(r["mops_median"]) * MOPS_TO_GBS for r in dev}
    shared = by_key.get((t, "shared", DEVICE_PORTS))
    if HOST_SOURCE == "selfload":
        rdrows = [r for r in host if r["arm"] == arm and r["kernel"] == "rd"]
        cas = ["N=%s %.3f" % (r["threads"], float(r["cas_rd_op"]))
               for r in sorted(rdrows, key=lambda r: int(r["threads"]))
               if int(r["threads"]) in (1, 4, 12, 31)]
        out = [
            "Host: the self-load thread ladder (host_bw_lat_probe --threads, "
            "--stripe-split pool --ws-per-core 256M): N pressure threads stream "
            "the path flat out over a 7.75 GiB pool re-split among them at every "
            "rung, one probe thread runs the same kernel one line at a time; x = "
            "N, y = the delivered total (probe included), median over the rung's "
            "cells, band = min–max. Every read reaches DRAM at every rung: home "
            "iMC read CAS per line %s (gate ≥ 0.97). THE SAME STAMP feeds the "
            "bw-lat curve and the queue bar. %s = %s. %s"
            % (", ".join(cas), h,
               next(r["detail"] for r in host if r["arm"] == arm), cfg["note"]),
            "%s R spans %.1f to %.1f GB/s over 1 to %d threads (peak %.1f)."
            % (h, rd[0][1], rd[-1][1], rd[-1][0], max(v for _, v in rd)),
        ]
        for kernel, suffix, _, _ in host_wr_kernels():
            pts = host_wr_rows(host_wr, arm, kernel)
            if pts:
                row = [r for r in host_wr if r["arm"] == arm
                       and r["kernel"] == kernel][-1]
                what = ("full-line streaming stores, one memory write per line"
                        if kernel == "nt" else
                        "the same-operation write (seed 64 lines dirty, then "
                        "CLFLUSH each): bytes FLUSHED, with an equal volume of "
                        "RFO reads on the media; one core retires one CLFLUSH "
                        "at a time, so this is an instruction-sequencing "
                        "ceiling, not the path's")
                out.append("%s %s: %.1f GB/s at %d threads (peak %.1f), "
                           "cas_rd/op %.2f, cas_wr/op %.2f — %s."
                           % (h, suffix, pts[-1][1], pts[-1][0],
                              max(v for _, v in pts),
                              float(row["cas_rd_op"]), float(row["cas_wr_op"]),
                              what))
        out.append(
            "NOT DRAWN since 2026-09-04, quoted for the record: the bw_run "
            "--cold-pass read ladder (512 MiB flush-and-reread; on the far home "
            "it makes the memory controller write once per line read and tops "
            "at 62.0 GB/s where this steady stream tops near 98) and the "
            "wr_saturation RFO + CLFLUSHOPT write sweep (38.6 / 28.6 GB/s near / "
            "far). Both are answers to other questions and live in "
            "doc/opened_issues/{wr_saturation,host_selfload}/.")
    else:
      out = [
        "Host: bw_run --cold-pass, 512 MiB. Each read point flushes the window "
        "then times exactly one pass, so every byte comes from memory at every "
        "thread count; median of 3 reps, band = min–max. 32 threads "
        "omitted — the run's spin-waiting conductor shared a core with a "
        "worker. %s = %s. %s"
        % (h, next(r["detail"] for r in host if r["arm"] == arm), cfg["note"]),

        "%s R spans %.1f to %.1f GB/s over 1 to 24 threads." % (h, rd[0][1], rd[-1][1]),
      ]
      for kernel, suffix, _, _ in HOST_WR_KERNELS:
        pts = host_wr_rows(host_wr, arm, kernel)
        if pts:
            row = [r for r in host_wr if r["arm"] == arm
                   and r["kernel"] == kernel][-1]
            out.append("%s %s: %.1f GB/s stored at %d threads, cas_rd/op %.2f, "
                       "cas_wr/op %.2f. Write GB/s counts bytes STORED: an "
                       "ordinary (RFO) store moves about three times that "
                       "across the bus, which is what the two CAS columns show."
                       % (h, suffix, pts[-1][1], pts[-1][0],
                          float(row["cas_rd_per_op"]), float(row["cas_wr_per_op"])))
    out.append(
        "Device: open loop over TWO AXI request ports, 1 GiB window (far past "
        "the 256 KiB DCOH cliff), unpaced, FPGA-timed, median of 3 reps; "
        "witness = the host CXL port's flit counters (uncore_cxlcm TxC_FLITS). "
        "There is no offered-load knob, so the device has no x extent: each "
        "level is a rule parallel to x, named by the REQUEST it made. RdCurr "
        "(the `nc` hint, %s on this path) = %.2f GB/s. At this level both AXI "
        "ports issue one request per 400 MHz cycle with ar_stall = 0 AND the "
        "CXL link's H2D direction carries 0.98–0.99 of its 68 B-flit rate: the "
        "interface and the link cap together, so this is where the platform "
        "tops out, not where our engine does." % (d, lvl))
    if shared:
        out.append(
            "RdShared (the `shared` hint) = %.2f GB/s, %.1fx below RdCurr and "
            "drawn since 2026-09-06. Same agent, same read, same 1 GiB window; "
            "the only difference is that the device INSTALLS the line in its "
            "256 KiB host-memory cache. The rule is the DCOH's own "
            "install-and-replace path — one admission every 7.9 ns, three "
            "cycles of the 400 MHz clock — and not a transport limit: the link "
            "sits at 0.47 of its flit rate while both AXI ports are refused on "
            "82 %% of their cycles. It is flat across ports (x1.001 for the "
            "second one), sources (127.2 / 127.3 / 127.3 Mops/s from DRAM, a "
            "dirty host core and a clean LLC copy) and sockets (0.2 %%), so it "
            "is a property of the DEVICE, not of this path. That is why it is "
            "drawn in RdCurr's hue with a longer dash rather than a hue of its "
            "own, and why the two are read as one number: allocation costs "
            "%.1fx." % (shared, lvl / shared, lvl / shared))
    for hint, name, _, _ in DEV_WR_HINTS:
        v, note = dev_write_level(dev_wr, t, hint)
        if v is not None:
            out.append("%s %s: %.2f GB/s (%s)." % (d, name, v, note))
    out.append(
        "NOT DRAWN, and quoted here: the device reading its own HDM (nc 19.5, "
        "shared 17.0, Host Bias), and the two host-core-to-HDM read ladders "
        "(LS-HDM 18.0, RS-HDM 15.5). This figure's slot belongs to one "
        "host-DRAM path. Runs: log/bw_hdm_coldsat_v1, "
        "log/device_bw_ceiling/, log/dualport_rerun/ (HDM rows).")
    out.append(
        "WHAT THIS FIGURE CANNOT SAY: anything about the OTHER home placement "
        "-- one figure draws one path, so the near-versus-far comparison is the "
        "two path figures read together. Host points are timed by the host TSC "
        "and device points by the FPGA's 400 MHz clock; both are rates, which "
        "is what lets them share a bandwidth axis, and no latency is compared "
        "across them. Bandwidth is decimal GB/s throughout (64 B per "
        "operation). " + (
            "The host curves have the hardware prefetchers OFF, like every "
            "other host curve in the paper."
            if HOST_SOURCE == "selfload" else
            "The host curves were taken with the hardware prefetchers "
            "ON, where every other host curve in the paper has them off; the "
            "prefetch-off rerun moves the two DRAM ceilings by less than 2 %."))
    return out


def solve_axes(cfg, host, host_wr, dev, dev_wr):
    """Print the axis candidates instead of drawing.  Picking a top by eye is
    what this exists to prevent."""
    arm, t = cfg["arm"], cfg["target"]
    ys = [v for _, v in host_rows(host, arm)]
    for kernel, _, _, _ in host_wr_kernels():
        ys += [v for _, v in host_wr_rows(host_wr, arm, kernel)]
    ys += [dev_read_level(dev, t, hint) for hint, _, _ in DEV_RD_HINTS]
    for hint, _, _, _ in DEV_WR_HINTS:
        v, _ = dev_write_level(dev_wr, t, hint)
        if v is not None:
            ys.append(v)
    lo, hi = min(ys), max(ys)
    print("path %s: data spans %.2f .. %.2f GB/s (factor %.1f)"
          % (cfg["title"], lo, hi, hi / lo))
    for step in (20, 25, 40, 50):
        top = math.ceil(hi / step) * step
        while (top - hi) / top < 0.12:
            top += step
        print("  gridline every %-4g -> Y_LIM %-6g ticks %s, headroom %.1f %%"
              % (step, top, list(range(0, int(top) + 1, step)),
                 100.0 * (top - hi) / top))


def draw(key, host, host_wr, dev, dev_wr, out_paths, annotated=False):
    """Render ONE path's figure: one box, one x axis, one y axis, six series.

    Every drawn line has its own hue and its own legend entry (user
    2026-09-02); nothing is named on the plot."""
    cfg = PATHS[key]
    arm, h, t, d = cfg["arm"], cfg["host"], cfg["target"], cfg["dev"]
    if not any(r["arm"] == arm for r in host):
        raise SystemExit("REFUSED: the host source has no %s rows" % arm)

    foot_lines = []
    if annotated:
        for para in footnote_paras(cfg, host, host_wr, dev, dev_wr):
            foot_lines.extend(textwrap.wrap(para, width=FOOTNOTE_WRAP))
    foot_h = (len(foot_lines) * TS_FOOT * 1.45 / 72.0 + 0.16) if annotated else 0.0
    title_h = 0.34 if annotated else 0.0
    fig_h = PLOT_H + foot_h + title_h
    fig, ax = plt.subplots(figsize=(FIG_W, fig_h))
    fig.subplots_adjust(left=0.115, right=0.985,
                        top=1.0 - (title_h + D_TOP_PAD_IN) / fig_h,
                        bottom=(foot_h + BOTTOM_PAD_IN) / fig_h)
    ax.set_xlim(*X_LIM)
    ax.set_ylim(*cfg["y_lim"])
    ax.set_axisbelow(True)      # frame_axes_design() draws the grid, at the end

    # `drawn` is (label, xs, ys, halo_pt) -- the ink the legend must clear,
    # each entry carrying its OWN half-width so the daylight is measured from
    # the edge of what is drawn and not from a centre line.
    handles, drawn = [], []

    def curve(pts, colour, marker, filled, label, band=None):
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        if band:
            ax.fill_between(xs, band[0], band[1], color=colour, alpha=0.17,
                            linewidth=0, zorder=1)
            # The envelope is ink too, and it is the TALLER of the two things
            # this series draws -- a legend that clears the median line and
            # sits on the band still covers a measurement.  No halo: a fill
            # has no stroke.
            drawn.append((label + " band", xs, list(band[1]), 0.0))
        face = colour if filled else "white"
        ax.plot(xs, ys, color=colour, linewidth=HOST_LW, zorder=4)
        ax.plot(xs, ys, color=colour, marker=marker, markersize=HOST_MS,
                markerfacecolor=face, markeredgecolor=colour,
                markeredgewidth=D_MARKER_EDGE_LW, linestyle="none", zorder=5)
        handles.append(Line2D([], [], color=colour, linewidth=HOST_LW,
                              marker=marker, markersize=HOST_MS,
                              markerfacecolor=face, markeredgecolor=colour,
                              markeredgewidth=D_MARKER_EDGE_LW, label=label))
        drawn.append((label, xs, ys, HOST_MS / 2.0 + D_MARKER_EDGE_LW / 2.0))
        print("  %-14s %d points, %.1f .. %.1f GB/s"
              % (label, len(xs), min(ys), max(ys)))

    def rule(gbs, colour, dashes, label):
        ax.plot([X_LIM[0], X_LIM[1]], [gbs, gbs], color=colour,
                linewidth=DEV_LW, linestyle=(0.0, dashes), zorder=3)
        handles.append(Line2D([], [], color=colour, linewidth=DEV_LW,
                              linestyle=(0.0, dashes), label=label))
        drawn.append((label, [X_LIM[0], X_LIM[1]], [gbs, gbs], DEV_LW / 2.0))
        print("  %-14s %8.2f GB/s" % (label, gbs))

    # ── the six series, in legend order ─────────────────────────────────────
    lo, hi = host_band(host, arm)
    # the rep envelope, kept because hiding it would overstate the plateau
    curve(host_rows(host, arm), cfg["c_host_r"], "o", True, "%s R" % h,
          band=(lo, hi))
    for kernel, suffix, colour, marker in host_wr_kernels():
        pts = host_wr_rows(host_wr, arm, kernel)
        if pts:
            curve(pts, colour, marker, False, "%s %s" % (h, suffix))
    for hint, name, dashes in DEV_RD_HINTS:
        rule(dev_read_level(dev, t, hint), cfg["c_dev_r"], dashes, name)
    for hint, name, colour, dashes in DEV_WR_HINTS:
        v, _ = dev_write_level(dev_wr, t, hint)
        if v is not None:
            rule(v, colour, dashes, name)

    # ── axes furniture ──────────────────────────────────────────────────────
    ax.xaxis.set_major_locator(FixedLocator(X_TICKS))
    # ONE origin zero, not two (user 2026-08-20): both axes start at 0, so a
    # "0" under the corner and a "0" beside it are the same origin printed
    # twice.  The corner label is drawn by place_corner_zero().
    ax.xaxis.set_major_formatter(
        FuncFormatter(lambda v, _: "" if v == 0 else "%d" % v))
    ax.xaxis.set_minor_locator(FixedLocator([]))
    ax.yaxis.set_major_locator(FixedLocator(cfg["y_ticks"]))
    ax.yaxis.set_major_formatter(
        FuncFormatter(lambda v, _: "" if v == 0 else "%d" % v))
    ax.yaxis.set_minor_locator(FixedLocator([]))
    ax.minorticks_off()
    ax.set_xlabel("Thread (#)", fontsize=FS_X_AXIS, color=INK, labelpad=-2)
    ax.set_ylabel("Achieved BW (GB/s)", fontsize=FS_Y_AXIS, color=INK,
                  labelpad=3)
    ax.tick_params(axis="x", labelsize=FS_X_TICK)
    ax.tick_params(axis="y", labelsize=FS_Y_TICK)
    # last, so it recolors the tick labels the locators above just created, and
    # so the ink lands at DESIGN weight (spine 1.8 / tick 1.4 / grid 0.8)
    frame_axes_design(ax)

    # THE MARGIN PASSES RUN BEFORE THE LEGEND (2026-09-07, with the sizer).
    # The legend is sized against where the data ACTUALLY IS on the canvas, so
    # the axes geometry has to be final before it is built; a margin pass
    # afterwards would slide every curve under a box that was measured where
    # they used to be.  Neither pass looks at the legend, so the swap costs
    # nothing.  Left margin back-solve: draws once, measures the widest of the
    # y tick labels and the rotated y title, and shifts the box right until the
    # leftmost of them clears the canvas edge by pad_in.
    fit_left_margin(fig, ax, pad_in=0.06)
    place_corner_zero(fig, ax)

    # ── the legend: EVERY line, nothing named on the plot ───────────────────
    # Size and shape are MEASURED per panel, not chosen — see the FS_LEG_CEIL
    # block at the top of the file.  The clearance handed to the sizer is the
    # same one the report below prints, so the two cannot disagree.
    leg_arts, leg_fs, leg_shape, leg_gap = autosize_legend(
        fig, ax, handles,
        polyline_clearance(fig, ax, [(xs, ys, halo)
                                     for _, xs, ys, halo in drawn]),
        loc="upper left", ceiling=FS_LEG_CEIL,
        step=FS_LEG_STEP, ncols=LEG_NCOLS, split_tops=LEG_SPLIT_TOPS,
        min_gap_in=LEG_MIN_GAP_IN, handle_pt=LEG_HANDLE_PT, order=row_major,
        legend_kw=LEG_PACK,
        debug=bool(os.environ.get("LEG_DEBUG")))
    print("  legend: %.1f pt (ceiling %.1f), %s, %.3f in of design-canvas "
          "daylight (%.1f pt) from the nearest line"
          % (leg_fs, FS_LEG_CEIL,
             ("one block, ncol %d" % leg_shape[1]) if leg_shape[0] == "one"
             else ("%d-col corner of %d + a 1-column tail under it"
                   % (leg_shape[1], leg_shape[2])),
             leg_gap, leg_gap * 72.0))
    report_legend_clear(fig, ax, leg_arts, drawn)

    if annotated:
        fig.text(0.03, 1.0 - 0.10 / fig_h,
                 "%s — read and write bandwidth to host DRAM" % cfg["title"],
                 fontsize=TS_TITLE, color=INK, fontweight="semibold",
                 ha="left", va="top")
        fig.text(0.03, 0.012, "\n".join(foot_lines), fontsize=TS_FOOT,
                 color=INK2, ha="left", va="bottom", linespacing=1.45)
    else:
        # PLOT_STYLE.md s1b: the canvas is frozen and asserted, not trusted.
        assert (round(FIG_W, 4), round(fig_h, 4)) == (FIG_W_DESIGN, FIG_H_PAIR), (
            "canvas %s x %s in != the frozen %s x %s in (PLOT_STYLE.md s1b)"
            % (FIG_W, fig_h, FIG_W_DESIGN, FIG_H_PAIR))
    over = ink_overflow(fig)
    if over:
        print("WARNING: text ink leaves the canvas: %s" % over)
    # No bbox_inches="tight": it would change the output size and make every
    # pt in this script a lie (PLOT_STYLE.md s1).
    for out_path in out_paths:
        os.makedirs(os.path.dirname(out_path), exist_ok=True)
        fig.savefig(out_path, dpi=300)
        print("wrote %s  (%.3f x %.3f in), ink overflow %d"
              % (out_path, FIG_W, fig_h, len(over)))
    plt.close(fig)
    print("")


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(
        description="Draw the Path 2 and Path 4 saturation figures: one plot "
                    "per path, read and write on one axis.")
    ap.add_argument("--data-dir", default=DATA)
    ap.add_argument("--path", choices=sorted(PATHS), default=None,
                    help="draw one path only; default draws both")
    ap.add_argument("--solve", action="store_true",
                    help="print the axis candidates instead of drawing")
    a = ap.parse_args(argv)

    if HOST_SOURCE == "selfload":
        # ONE file carries read and write: the ladder's three kernels.
        host = read_csv(os.path.join(a.data_dir, "host_selfload.csv"))
        host_wr = host
    else:
        host = read_csv(os.path.join(a.data_dir, "host_saturation.csv"))
        host_wr = read_csv(os.path.join(a.data_dir, "host_saturation_wr.csv"))
    dev = read_csv(os.path.join(a.data_dir, "device_ceiling.csv"))
    dev_wr = read_csv(os.path.join(a.data_dir, "device_ceiling_wr.csv"))
    keys = [a.path] if a.path else sorted(PATHS)
    if a.solve:
        for key in keys:
            solve_axes(PATHS[key], host, host_wr, dev, dev_wr)
        return 0

    # Inter Medium (weight 500), pdf.fonttype 42 (USENIX rejects Type 3), and
    # the design-canvas type/ink scale-up - all from paperstyle, called BEFORE
    # any Figure exists or the rc sizes do not reach the Axes.
    #   sudo apt install fonts-inter   (or unzip the rsms/inter release into
    #   ~/.local/share/fonts and run fc-cache -f)
    apply_design_rc()
    plt.rcParams["axes.unicode_minus"] = False
    for key in keys:
        cfg = PATHS[key]
        # THE RENDER LANDS IN ITS OWN PATH'S DIRECTORY (user 2026-09-02).  The
        # script and the frozen data stay here; only the PDFs travel.
        # DEVRULES_SUFFIX since 2026-09-10: the plain name belongs to the
        # curve+table cut, which is the one the paper includes.
        stem = os.path.join(PLOTS, cfg["group"], "saturation",
                            cfg["stem"] + DEVRULES_SUFFIX)
        draw(key, host, host_wr, dev, dev_wr, [stem + ".pdf", stem + ".png"])
        draw(key, host, host_wr, dev, dev_wr, [stem + "_annotated.png"],
             annotated=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
