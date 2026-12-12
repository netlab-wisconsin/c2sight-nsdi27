#!/usr/bin/env python3
"""d2c_witness_cells.py -- the matrix, the three event sets and the
pre-registered expectation table of the `d2c_witness` experiment, and nothing
else.

Design: doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md
        (§3.2 the event sets, §4 the matrix and run order, §6.1 the shapes
        written down BEFORE the run).
Results: doc/opened_issues/path3_breakdown.md §11.

The table lives in its own module so the driver (run_d2c_witness.py), the
reducer (reduce_d2c_witness.py) and the unit test
(tests/unit/test_path3breakdown.py) all read ONE copy of it.  stdlib only, no
side effects: importing this file touches no hardware and needs no root.

The question (ds §1): a host read is believed to receive its data on a DIRECT
path -- Direct2Core from M2M on Path 2, the remote holder's forward on Path 3,
Direct2UPI + the local M3UPI's D2C on Path 4 -- while a device read cannot,
because its GO and its data both come from the home's CXL agent.  Everything
measured so far is the TIME relation between e2e and TOR residency, which is
indirect.  This experiment reads the counter itself.
"""

# ── the cells (ds §4) ───────────────────────────────────────────────────────
# One dict per `bin/cacheline_state_latency` process.  The keys through
# `i_construct` are EXACTLY the keys d2c_return_path's cell dicts carry, so
# run_d2c_return_path.binary_cmd() and .corner_of() take one of these unchanged
# (ds §8).  Two more are ours:
#   path -- 1..4, which of the paper's four requester paths this corner is.
#   set  -- "A" (the must-run counting set), "B" / "C" (the sign-inferred CHA
#           sets of ds §3.2).  Every cell runs in every set that is executed;
#           the column exists so one result.csv can hold all three.
#
# ORDER IS THE RUN ORDER and is fixed, not randomised (ds §4): the controls run
# FIRST, so a dead counter or a dirty ambient is discovered before any cell that
# depends on it.  Every cell gets a fresh process and a fresh buffer.
def _c(cid, home, sn, ss, on, op, hint, probe, path, why):
    return dict(id=cid, home=home, start_node=sn, start_state=ss, op_node=on,
                op=op, hint=hint, probe=probe, i_construct="plain",
                path=path, why=why)


CELLS = [
    # -- the controls, run first (ds §4) --------------------------------------
    _c("W8",  "S1", "S1", "M", "S1",  "R", None,     "host",   1,
       "control: no UPI data at all, every M3UPI column must be 0"),
    _c("W9",  "S1", "S0", "I", "S1",  "R", None,     "host",   2,
       "control: the direct path here is M2M's D2C (d2c_taken ~ 1), M3UPI 0"),
    _c("W10", "S1", "S0", "I", "S1",  "W", None,     "host",   2,
       "does the Path-2 RFO's DATA take M2M's D2C (side question, ds §10.8)"),
    # -- Path 3: the main question -------------------------------------------
    _c("W1",  "S1", "S0", "M", "S1",  "R", None,     "host",   3,
       "MAIN: does the remote M holder's forward go direct to the core"),
    _c("W2",  "S1", "S0", "M", "S1",  "W", None,     "host",   3,
       "does the RFO's data take the same direct path (side question)"),
    _c("W3",  "S1", "S0", "M", "CXL", "R", "shared", "device", 3,
       "MAIN: the device must have no direct path"),
    _c("W4",  "S1", "S0", "M", "CXL", "R", "owned",  "device", 3,
       "MAIN: same, the RspIFwd class"),
    _c("W11", "S1", "S0", "E", "S1",  "R", None,     "host",   3,
       "the E twin: a CLEAN forward must be direct too (the third test)"),
    _c("W12", "S1", "S0", "E", "CXL", "R", "owned",  "device", 3,
       "the E twin's device half"),
    # -- Path 4: the far home -------------------------------------------------
    _c("W5",  "S0", "S0", "I", "S1",  "R", None,     "host",   4,
       "MAIN: far home -> D2U out of S0, D2C into S1"),
    _c("W6",  "S0", "S0", "I", "S1",  "W", None,     "host",   4,
       "the far home's RFO (side question)"),
    _c("W7",  "S0", "S0", "I", "CXL", "R", "shared", "device", 4,
       "MAIN: the device must have no D2C on S1; S0's D2U is left open"),
    # -- rev 2 (ds §11.13): the DEVICE half of the differencing structure ------
    # The absolute per-op reading is ambient-dominated (measured: 1.18/op idle
    # on `d2c_sent_s1`, against a signal of ~1), so every cell that must SHOW a
    # direct return is differenced against a same-requester, same-window-shape
    # cell whose data does NOT cross UPI.  The host already had such controls in
    # the ds's matrix (W8 / W9 / W10).  The device had none, so it gets two.
    _c("W13", "S1", "S1", "M", "CXL", "R", "shared", "device", 1,
       "control: device read, local holder -- no UPI data, the device's W8"),
    _c("W14", "S1", "S0", "I", "CXL", "R", "shared", "device", 2,
       "control: device read, no holder, local DRAM -- no UPI data, the device's W9"),
]

# ds §4: the controls first, then Path 3, then Path 4.  The list above is
# already in that order; RUN_ORDER exists so a reader does not have to trust
# the list's order and so the unit test can assert it.
RUN_ORDER = ["W8", "W9", "W10", "W13", "W14",
             "W1", "W2", "W3", "W4", "W11", "W12",
             "W5", "W6", "W7"]

# The idle bracket beside every set (ds §4, §5 G3).  Not a cell: it has no
# corner and no ops, and it is what makes G3 a number instead of a hope.
AMBIENT_ID = "AMB"


# ── the three event sets (ds §3.2) ──────────────────────────────────────────
# (label, perf spec, pmu, n_box).  <= 4 events per BOX in every set, so nothing
# time-multiplexes -- a ~1-per-op signal cannot survive multiplexing.
#
# Set A is the must-run counting set.  Every encoding is from the uncore
# performance monitoring guide and cross-checked against the constants this
# repo already carries:
#   M3UPI 0x2B D2C_SENT   "Count cases BL sends direct to core"     guide §2.9
#   M3UPI 0x2A D2U_SENT   "Cases where SMI3 sends D2U command"      guide §2.9
#   M3UPI 0x41 RxC_INSERTS_VN0, umask 0x08 BL_RSP / 0x10 BL_WB
#              (Table 2-392; PLAT_M3UPI_EV_RXC_INSERTS_VN0 and
#               PLAT_M3UPI_UM_RXC_BL_{RSP,WB} in
#               include/platform/plat_pmon_imc.h)
#   M2M   0x16 umask 0x01 DIRECT2CORE taken.  NOT IN THE SPR GUIDE -- Table 2-235
#              (p211-214) lists 0x17 / 0x18 / 0x4A of that family and no "taken"
#              member.  It is carried anyway because it is ALIVE BY MEASUREMENT:
#              0.995/op on a host DRAM read stream and 0.012/op on the device's
#              (`d2c_return_path/README.md` §2.5b).  Its provenance is this
#              project's own measurement, never the manual.
#   M2M   0x17 umask 0x01 DIRECT2CORE_NOT_TAKEN_DIRSTATE.EGRESS -- Table 2-253,
#              p226.  Note Table 2-235's own Description calls it "Cycles when
#              direct to core mode ... was disabled" while the umask table says
#              "Counts the number of times D2C was not honored".  The umask
#              table wins empirically (1.562/op measured, count scale), and G8's
#              ">= 0.8 per op" rests on that reading.  Bit 1 (NON_CISGRESS) is
#              deliberately left out, to stay comparable with the 2026-09-04 run.
#   M2M   0x19 umask 0x07 "DIRECT2UPI taken" -- A SCAN COLUMN, NOT A WITNESS.
#              Verified 2026-09-05: 0x19 is absent from Table 2-235 (p211-214)
#              and from §2.7.5's list (p226-227); the 0x07 is borrowed from the
#              SIBLING event 0x1A's extension table, so it may gate the counter
#              to zero outright.  It has already been measured "near zero" on
#              this host by the neighbouring-event scan in
#              `d2c_return_path/README.md`, and this repo twice records "SPR has
#              no D2UPI-taken event" (hitme_warm_cold_probe.c, event_05).  It
#              stays in the window because it is free (the 4th M2M counter) and
#              a scan is worth having, but EXPECT marks it "?" everywhere: the
#              documented D2U witness is `d2u_sent` (M3UPI 0x2A), which Set A
#              already carries and which the ds's own judgement columns use.
#   M2M   0x24 umask 0x304 IMC_READS.ALL         (Table 2-268, p234-235: umask
#              0x04 + xtra[33:32]=b11; PLAT_M2M_UM_IMC_READS_ALL, and the same
#              encoding pmon_figs.c uses)
#   UPI   0x12 umask 0x01 / 0x02 DIRECT_ATTEMPTS D2C / D2K -- Table 2-215 p194,
#              definition p196, Table 2-217 p197.  IT COUNTS ATTEMPTS: the
#              definition says "the number of DRS packets that we attempted to
#              do direct2core/direct2UPI on", and Table 2-217's two bits name the
#              DESTINATION (D2C / D2K), not success.  So `upi_d2c` ~ 1 beside
#              `d2c_sent` ~ 0 is "asked and refused", not an instrument fault --
#              ds §6.3's kill rule must not read it as one.
#
# M3UPI AND UPI BOX INDEX N IS THE LINK, NOT THE SOCKET
# (include/platform/plat_pmon_imc.h:187-192).  Their cpumask is "0,32" -- one
# CPU per package -- so `perf stat --per-socket` still puts each box's count on
# the socket that owns that link, and summing the three links per socket is
# that socket's whole M3UPI / UPI stack.  That is what the `_s0` / `_s1` columns
# are.
SET_A = [
    ("d2c_sent",   "event=0x2b",             "uncore_m3upi", 3),
    ("d2u_sent",   "event=0x2a",             "uncore_m3upi", 3),
    ("rxc_bl_rsp", "event=0x41,umask=0x08",  "uncore_m3upi", 3),
    ("rxc_bl_wb",  "event=0x41,umask=0x10",  "uncore_m3upi", 3),
    ("d2c_taken",  "event=0x16,umask=0x01",  "uncore_m2m",   4),
    ("d2u_taken",  "event=0x19,umask=0x07",  "uncore_m2m",   4),
    ("d2c_nt_dir", "event=0x17,umask=0x01",  "uncore_m2m",   4),
    ("imc_rd",     "event=0x24,umask=0x304", "uncore_m2m",   4),
    ("upi_d2c",    "event=0x12,umask=0x01",  "uncore_upi",   3),
    ("upi_d2k",    "event=0x12,umask=0x02",  "uncore_upi",   3),
]

# Set B / C: the CHA DIRECT_GO_OPC (0x6D) and DIRECT_GO (0x6E) umasks.  The
# uncore guide gives these events a table and NO DESCRIPTION at all (the point
# is written out at include/platform/plat_msr.h, above the same constants), so
# ds §3.2 and §6.2 both say: RECORD them, and only read them as a witness when
# the host/device contrast is clean (>= 0.8 against <= 0.2).  Any other shape is
# not a counter-argument, because there is nothing to argue against.
SET_B = [
    ("cha_go",            "event=0x6d,umask=0x04", "uncore_cha", 32),
    ("cha_fast_go",       "event=0x6d,umask=0x10", "uncore_cha", 32),
    ("cha_go_pull",       "event=0x6d,umask=0x08", "uncore_cha", 32),
    ("cha_fast_go_pull",  "event=0x6d,umask=0x20", "uncore_cha", 32),
]
SET_C = [
    ("cha_ha_tor_dealloc",     "event=0x6e,umask=0x01", "uncore_cha", 32),
    ("cha_ha_suppress_no_d2c", "event=0x6e,umask=0x02", "uncore_cha", 32),
    ("cha_ha_suppress_drd",    "event=0x6e,umask=0x04", "uncore_cha", 32),
    ("cha_pull",               "event=0x6d,umask=0x02", "uncore_cha", 32),
]
SETS = {"A": SET_A, "B": SET_B, "C": SET_C}

# ds §7 puts every Set A label on both sockets and every Set B / C label on S1
# only (the CHA sets are read at the requester's home socket).
A_LABELS = [l for l, _, _, _ in SET_A]
BC_LABELS = [l for l, _, _, _ in SET_B + SET_C]


def perf_events(set_id):
    """The `perf stat -e` string for one event set.  One entry per BOX, because
    perf does not fan a `uncore_m3upi/...` alias out for us on this host."""
    ev = []
    for _label, spec, pmu, nbox in SETS[set_id]:
        ev += [f"{pmu}_{i}/{spec}/" for i in range(nbox)]
    return ",".join(ev)


def labels(set_id):
    return [l for l, _, _, _ in SETS[set_id]]


# ── the pre-registered expectation table (ds §6.1) ──────────────────────────
# WRITTEN BEFORE THE RUN.  "1" is 0.8-1.2 per timed op, "0" is <= 0.2, "?" is
# "both outcomes are compatible with H5, record it and do not judge it", and
# "=<column>" is an equality between two measured columns.
#
# The BOLD column of ds §6.1 -- the one whose value decides the hypothesis for
# that cell -- is listed in JUDGE.  A cell with no bold column (the "?" rows and
# the all-zero control) has an empty JUDGE list and its verdict is "?" or the
# control's own "all zero" check.
# AMENDMENT A6 (2026-09-05, before the run -- ds §11.8).  The M2M columns
# (`d2c_taken`, `d2c_nt_dir`, `imc_rd`) CANNOT carry an absolute per-op band in a
# window of this shape, and that is provable from an existing run rather than
# arguable.  d2c_return_path's cell B1 is byte-identical to W9 -- same corner
# `S1.S0_I.S1_R`, same `--i-construct plain`, same `--tests 1000 --iters 64`,
# same phase-3 bracket -- and its three reps
# (`log/d2c_return_path/v1_20260904/raw/armB_perf/B1/r{1,2,3}`) read, per timed
# op on S1:
#       d2c_taken   5.03 / 4.50 / 4.75      (the ds wrote "~ 1")
#       d2c_nt_dir  1.28 / 0.61 / 0.58      (the ds wrote "~ 0" for this cell)
#       m2m_imc_rd 16.66 /18.78 /18.60
# The window's page build and state construction do ~13-18 DRAM reads for every
# ONE timed op, and the machine's own idle traffic adds ~1.1 d2c_taken/op on top
# -- with the idle bracket itself swinging 8x between reps (8.7k / 72.4k /
# 55.7k per second).  So for these three columns an absolute "~1 / ~0" band is
# not a hypothesis test, it is a coin flip on how busy the box was.
#
# What survives is the ONE-SIDED liveness test the ds's own prose asks for
# ("对照先跑，先证 counter 活着"): W9 must read `d2c_taken_s1` WELL ABOVE zero.
# That is what ">=1" below means, and it is the only M2M judgement left.
# Everything else M2M is "?" -- recorded, never judged.  The judgement columns
# for the other eleven cells are M3UPI's `d2c_sent` / `d2u_sent`, whose ambient
# G3 gates directly at 0.02/op; that half of the ds's design is untouched.
NEAR1 = (0.8, 1.2)
NEAR0 = (0.0, 0.2)

EXPECT = {
    #      d2c_sent_s1 d2u_sent_s0 d2c_taken_s1 d2c_nt_dir_s1 d2u_taken_s0 upi_d2c_s1     rxc_bl_rsp_s0 rxc_bl_wb_s0
    "W1":  dict(d2c_sent_s1="1", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="1", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="1"),
    "W2":  dict(d2c_sent_s1="?", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="=d2c_sent_s1", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="0"),
    "W3":  dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="1"),
    "W4":  dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="0"),
    "W11": dict(d2c_sent_s1="1", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="1", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="0"),
    "W12": dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="0"),
    "W5":  dict(d2c_sent_s1="1", d2u_sent_s0="1", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="1", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="0"),
    "W6":  dict(d2c_sent_s1="?", d2u_sent_s0="?", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="=d2c_sent_s1", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="0"),
    "W7":  dict(d2c_sent_s1="0", d2u_sent_s0="?", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="1", rxc_bl_wb_s0="0"),
    "W8":  dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="0", rxc_bl_wb_s0="0"),
    "W9":  dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1=">=1", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="0", rxc_bl_wb_s0="0"),
    "W10": dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="0", rxc_bl_wb_s0="0"),
    # rev 2's two device controls: same shape as W8 / W9, device requester
    "W13": dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="0", rxc_bl_wb_s0="0"),
    "W14": dict(d2c_sent_s1="0", d2u_sent_s0="0", d2c_taken_s1="?", d2c_nt_dir_s1="?",
                d2u_taken_s0="?", upi_d2c_s1="0", rxc_bl_rsp_s0="0", rxc_bl_wb_s0="0"),
}

# The bold column(s) of ds §6.1 -- what the verdict is ABOUT.
JUDGE = {
    "W1": ["d2c_sent_s1"], "W2": [], "W3": ["d2c_sent_s1"], "W4": ["d2c_sent_s1"],
    "W11": ["d2c_sent_s1"], "W12": ["d2c_sent_s1"],
    "W5": ["d2c_sent_s1", "d2u_sent_s0"], "W6": [], "W7": ["d2c_sent_s1"],
    "W8": [], "W9": ["d2c_taken_s1"], "W10": [], "W13": [], "W14": [],
}

# THE ONE ENCODING RISK THIS RUN CARRIES INTO ITS OWN GATES (verified against
# Table 2-392, p308-309, on 2026-09-05, BEFORE the run).  `BL_WB` is described as
# "Data Response (WB) messages on BL ... remote reads and writes, OR CACHE TO
# CACHE TRANSFERS will transmit their data using WB", and `BL_RSP` as "Response
# (RSP) messages on BL ... grants and completions (CMP)".  Read literally, the
# DATA of a clean forward is BL_WB too, and BL_RSP is the completion rather than
# the data.  The ds's G4 (`rxc_bl_rsp_s0` ~ 1 = "the data crossed UPI") and G5
# (`rxc_bl_wb_s0` ~ 1 only where a writeback is expected) both assume the other
# split.  The controls decide it: W8 / W9 / W10 have no UPI data at all, and the
# W1-vs-W11 pair differs only in whether the holder was dirty.  If G5 fires on
# the clean cells, that is this sentence coming true -- an instrument fact
# written down in advance, not an excuse invented afterwards.

# ds §6.1's reading note: the S0-side D2C columns and the S1-side D2U columns
# are POLLUTED BY THE STATE CONSTRUCTION (ds §10.1 -- the construction's data
# flows S1 -> S0, so it fires exactly those).  They are recorded and never
# judged.  Naming them here keeps that decision in one place.
POLLUTED_BY_CONSTRUCTION = ["d2c_sent_s0", "d2c_taken_s0", "d2u_sent_s1",
                            "d2u_taken_s1", "rxc_bl_rsp_s1", "rxc_bl_wb_s1"]

# ds §10.1 last sentence: a Path-4 cell has no construction data flow at all
# (start_node == home == S0, state I), so on W5/W6/W7 both sides are clean.
CLEAN_BOTH_SIDES = ["W5", "W6", "W7"]


# ── rev 2: the paired difference (ds §11.13) ────────────────────────────────
# `d2c_sent_s1` counts every BL packet that goes direct to a core on socket 1,
# MACHINE-WIDE.  Measured on an idle box in this experiment's own units it is
# 1.18 per 64 000 ops with a p10-p90 spread of 0.55 -- the same size as the
# signal, and 59x the ds's G3 budget.  So the readable quantity is not the
# absolute per-op value but the difference between a cell and a CONTROL that
# runs the same requester through the same-shaped window with the ONLY change
# being whether its data crosses UPI.  Everything the ambient does to one window
# it does to the other.
#
#   cell -> control
CONTROL = {
    "W1":  "W8",    # host read, remote M holder      vs local M holder
    "W11": "W8",    # host read, remote E holder      vs local M holder
    "W5":  "W9",    # host read, far home no holder   vs local home no holder
    "W2":  "W10",   # host write, remote M holder     vs local home no holder
    "W6":  "W10",   # host write, far home no holder  vs local home no holder
    "W3":  "W13",   # device RdShared, remote holder  vs local holder
    "W4":  "W13",   # device RdOwn, remote holder     vs local holder
    "W12": "W13",   # device RdOwn, remote E holder   vs local holder
    "W7":  "W14",   # device RdShared, far home       vs local home
}

# H5's prediction for `d2c_sent_s1(cell) - d2c_sent_s1(control)`, per timed op.
# THIS is the pre-registered judgement of rev 2; §6.1's absolute table stays in
# the artifacts as the record of what the ambient does to it.
DIFF_EXPECT = {
    "W1":  "1",     # the remote holder's forward goes direct to the core
    "W11": "1",     # ... and so does a CLEAN forward (the E twin)
    "W5":  "1",     # the far home's data reaches the core direct too
    "W3":  "0",     # the device gets no direct return
    "W4":  "0",
    "W12": "0",
    "W7":  "0",
    "W2":  "?",     # the RFO's data path is a side question (ds §6.3.5)
    "W6":  "?",
}
DIFF_JUDGE = [c for c, v in DIFF_EXPECT.items() if v != "?"]

# ── the SAME-CONSTRUCTION contrast (ds §11.14) ──────────────────────────────
# The pairing above still differs in one more thing than intended: a cell and
# its control build DIFFERENT start states, and the construction is inside the
# perf window (§10.1).  W1's construction is a remote store that itself crosses
# UPI; W8's is a local store that does not.  So `W1 - W8` carries a construction
# difference as well as the timed-op difference, which is why it reads ~5 where
# one direct return per op would read 1.
#
# The contrast that does NOT have that flaw is host-vs-device WITHIN one
# construction family: same `--home`, same `--start-node`, same `--start-state`,
# so the page build and the state construction are bit-for-bit the same work and
# cancel exactly.  What is left is the requester of the timed op -- which is
# precisely what H5 is about.  The residue is the window LENGTH (a host cell
# carries ~1 ms of op-core ramp per test, a device cell none), and that is what
# the per-cell ambient subtraction is for.
#
# family key -> (host read cell, device read cells...), and whether the timed
# op's data crosses UPI in that family.
FAMILY = [
    ("S1.S1_M", "W8",  ["W13"],              False),   # Path 1: no UPI data
    ("S1.S0_I", "W9",  ["W14"],              False),   # Path 2: no UPI data
    ("S1.S0_M", "W1",  ["W3", "W4"],         True),    # Path 3, dirty holder
    ("S1.S0_E", "W11", ["W12"],              True),    # Path 3, clean holder
    ("S0.S0_I", "W5",  ["W7"],               True),    # Path 4, far home
]


# ── ds §5 G7: the e2e each cell must reproduce ──────────────────────────────
# device: `breakdown_tor_residency/README.md` §2, the same corner, tolerance
#         3 % (a device cell that misses it means the rig is not in the state
#         this experiment assumes, and ds §5 says STOP).
# host:   `path3_breakdown.md` T8's cross-run interval.  The host e2e
#         drifts run to run (ds §10.5), so this side is MARKED, never gated.
# Filled from the results docs by the executing agent; a cell absent from the
# table simply has no G7.
# device -- the v2_matched_20260903 median +/- 3 %:
#   S1.S0_M.CXL_R-shared 620, S1.S0_M.CXL_R-owned 575, S0.S0_I.CXL_R-shared 592.
#   W12's corner (`S1.S0_E.CXL_R-owned`) was never in a residency run (the ds's
#   own blind spot: "P3 没有 E 孪生的 residency"), so its reference is the two
#   full sweeps instead, 577 (June-15) and 576 (July-20), +/- 3 % of their mean.
# host  -- the observed cross-run SPAN, verbatim, no cushion.  W1 / W2 use T8's
#   own interval; the rest use the per-rep min..max over
#   breakdown_tor_residency's two runs plus the two full sweeps.  This side is a
#   MARK: the host e2e drifts 10-25 % run to run (ds §10.5), which is exactly why
#   the ds refuses to gate on it, and widening the band would invent a number.
def _pm3(x):
    return (round(x * 0.97, 1), round(x * 1.03, 1))


REF_E2E = {          # cell_id -> (lo_ns, hi_ns, source)
    "W3":  _pm3(620) + ("device, v2_matched_20260903 620 +/-3%",),
    "W4":  _pm3(575) + ("device, v2_matched_20260903 575 +/-3%",),
    "W7":  _pm3(592) + ("device, v2_matched_20260903 592 +/-3%",),
    "W12": _pm3(576.5) + ("device, June-15 577 / July-20 576, mean +/-3%",),
    "W13": _pm3(475) + ("device, v2_matched_20260903 475 +/-3%",),
    "W14": _pm3(540) + ("device, v2_matched_20260903 540 +/-3%",),
    "W1":  (134.0, 171.0, "host MARK, path3breakdown T8 cross-run span"),
    "W2":  (180.0, 232.0, "host MARK, path3breakdown T8 cross-run span"),
    "W11": (158.0, 160.0, "host MARK, June-15 158 / July-20 160 (no residency run)"),
    "W5":  (178.0, 179.0, "host MARK, v2 178 / 1842 179 / June-15 178 / July-20 179"),
    "W6":  (194.0, 223.5, "host MARK, per-rep span over v2 + 1842 + the two sweeps"),
    "W8":  (84.0, 94.5, "host MARK, per-rep span over v2 + 1842 + the two sweeps"),
    "W9":  (116.0, 123.0, "host MARK, per-rep span over v2 + 1842 + the two sweeps"),
    "W10": (137.0, 160.0, "host MARK, per-rep span over v2 + 1842 + the two sweeps"),
}


def cell(cid):
    for c in CELLS:
        if c["id"] == cid:
            return c
    raise KeyError(cid)


def corner_of(c):
    """The five-axis corner name.  Same construction d2c_cells.corner_of uses:
    the binary's own `case:` line drops the device hint (`S1.S0_M.CXL_R`), which
    would collide RdShared with RdOwn, so the hint is appended here."""
    tail = f"{c['op_node']}_{c['op']}" + (f"-{c['hint']}" if c["hint"] else "")
    return f"{c['home']}.{c['start_node']}_{c['start_state']}.{tail}"
