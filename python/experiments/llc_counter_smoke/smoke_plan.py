#!/usr/bin/env python3
"""llc_counter_smoke -- the frozen tables: load rows, groups, slots, gates and
the ds section-6 expectations in machine-readable form.

Design (methodology authority):
    doc/specs/2026-09-11-llc-counter-smoke-ds.zh.md
Execution sheet, including the pre-run amendments A1..A11 carried here:
    doc/specs/2026-09-11-llc-counter-smoke-plan.zh.md

Pure data and pure functions: no I/O, no root, no rig.  The runner
(run_smoke.py) and the reducer (smoke_read.py) both import this file, so a
row's command line and that row's expectation cannot drift apart.

STRICT BY CONSTRUCTION.  Every (group, slot) the runner can produce has an
EXPECT entry -- an empty one where the ds names no row -- and validate()
fails on any slot, row or rule that is referenced but not defined.  An
unhandled key is an error, never a silent skip.
"""
import re
from collections import OrderedDict, namedtuple

# ---- thresholds (ds s5.3, s5.4) --------------------------------------------
POS_LO = 0.5          # alive: every positive row  >= 0.5 /op
NEG_HI = 0.1          # alive: every negative row |x| <= 0.1 /op
DEAD_PER_OP = 0.01    # dead: every row |x| < 0.01 /op ...
DEAD_IDLE = 100.0     # ... and the idle arm's raw count < 100
AMB_PER_OP = 0.02     # ambient_only: every row |x| < 0.02 /op ...
AMB_IDLE = 1000.0     # ... but the idle arm's raw count > 1000
SF_EVICT_POS = 0.02   # ds s6 "SF_EVICTION M+E+S > 0 on W4/W5" (A8)
SUM_TOL = 0.05        # ds s5.3 G4
REPRO_TOL = 0.02      # ds s5.3 G4, the cross-group LLCVictim pair
REPEATS = (2, 3)      # ds s4: an unexplained cell gets two more reps
MAX_REPEAT_CELLS = 90

CANARY_GROUPS = (3, 4, 71)
NEW_GROUPS = tuple(range(117, 129))
TIER1_GROUPS = CANARY_GROUPS + NEW_GROUPS
TIER2_GROUPS = CANARY_GROUPS + (124,)

Row = namedtuple("Row", "id name kind argv band note")
Slot = namedtuple("Slot", "name event umask xtra")
Expect = namedtuple("Expect", "pos neg pos_if_hit family note")
Family = namedtuple("Family", "members pos lo note")
SumRule = namedtuple("SumRule", "id kind lhs rhs tol note")
Check = namedtuple("Check", "what group slots lo hi")

# ---- load rows (ds s3; A2 A3 A4 A10 A11 amend W1 W2 W4 W5 W9 W11-W14) -----
HOST = ("--actor", "host", "--threads", "1", "--cpus", "36",
        "--op-socket", "1", "--duration-ms", "2000")
# bw_run's device op count is WINDOW/64 x loops.  A 4 MiB window at --loops 64
# is 4.19 M ops -- 64 passes, so the cold first pass is 1/64 of the ops --
# which is the construction device_evict_destination's Arm 0 / Arm B
# calibrated (~4.19 M ops per cell at every window).  A10.
DEV4M = ("--actor", "device", "--ws-bytes", "64M", "--loops", "64")
# The 64 MiB window keeps --loops 4: 4.19 M ops, Arm 0's own 64 MiB row.
DEV64M = ("--actor", "device", "--ws-bytes", "64M", "--loops", "4")
COMMON = ("--hp", "2M", "--imc")
# A12: before EVERY measured cell the runner reads a clean 256 MiB buffer on
# core 36 (node 1, 300 ms, no PMON, no iMC, no CSV), so the LS LLC starts
# full of CLEAN lines and a row's own fills evict nothing dirty.
SCRUB = ("--actor", "host", "--threads", "1", "--cpus", "36",
         "--op-socket", "1", "--dir", "rd", "--ws-bytes", "256M",
         "--duration-ms", "300", "--target", "dram:1", "--hp", "2M",
         "--setup", "cold", "--case", "scrub")

# G2 ops-witness bands (ds s5.3): (key, lo, hi), None = open.  () = no band.
QUIET = (("cas_rd", None, 0.1), ("cas_wr", None, 0.1))


def _row(id_, name, kind, argv, band, note=""):
    return Row(id_, name, kind, tuple(argv), tuple(band), note)


ROWS = OrderedDict((r.id, r) for r in (
    _row("W1", "dev_push_4M", "device",
         DEV4M + ("--dir", "wr", "--hint", "nc_push", "--window-bytes", "4M",
                  "--target", "dram:1"), QUIET,
         "ItoMWr -> LS LLC-M (device_evict_destination s2); canary G1; A10"),
    _row("W1b", "dev_push_64M", "device",
         DEV64M + ("--dir", "wr", "--hint", "nc_push", "--window-bytes", "64M",
                   "--target", "dram:1"), (),
         "push past the LLC; the ds gives no G2 band (A1)"),
    _row("W2", "dev_nc_4M", "device",
         DEV4M + ("--dir", "wr", "--hint", "nc", "--window-bytes", "4M",
                  "--target", "dram:1"), (("cas_wr", 0.9, None),),
         "WOWrInvF -> DRAM, allocates nothing; canary G1; A10"),
    _row("W3", "host_wr_8M", "host",
         HOST + ("--dir", "wr", "--ws-bytes", "8M", "--target", "dram:1"),
         QUIET, "core store stream, > L2, < LLC"),
    _row("W4", "host_rd_1G", "host",
         HOST + ("--dir", "rd", "--ws-bytes", "1G", "--target", "dram:1"),
         (("cas_rd", 0.9, 1.2),), "core read stream, >> LLC (A11: was 256M)"),
    _row("W5", "host_wr_1G", "host",
         HOST + ("--dir", "wr", "--ws-bytes", "1G", "--target", "dram:1"),
         (("cas_rd", 0.9, None), ("cas_wr", 0.9, None)),
         "core store stream, >> LLC: dirty evictions to DRAM (A11)"),
    _row("W6", "host_rd_8M", "host",
         HOST + ("--dir", "rd", "--ws-bytes", "8M", "--target", "dram:1"),
         QUIET, "core read stream, > L2, < LLC"),
    _row("W7", "host_nt_256M", "host",
         HOST + ("--dir", "wr", "--nt", "--ws-bytes", "256M",
                 "--target", "dram:1"), (("cas_wr", 0.9, None),),
         "WCiLF -> DRAM"),
    _row("W8", "host_rd_cold_8M", "host",
         HOST + ("--dir", "rd", "--cold-pass", "--ws-bytes", "8M",
                 "--target", "dram:1"), (("cas_rd", 0.9, 2.0),),
         "CLFLUSHOPT + one cold pass per round; window includes the flush"),
    _row("W9", "dev_owned_4M", "device",
         DEV4M + ("--dir", "rd", "--hint", "owned", "--window-bytes", "4M",
                  "--target", "dram:1"), QUIET,
         "A2: RdOwn, E victim CleanEvict -> LS LLC-E (was --hint shared); A10"),
    _row("W10", "dev_nc_rd_llc", "device",
         ("--actor", "device", "--loops", "4", "--dir", "rd", "--hint", "nc",
          "--setup", "host_llc:36", "--ws-bytes", "4M",
          "--window-bytes", "4M", "--target", "dram:1"), QUIET,
         "RdCurr on CLDEMOTE-placed clean LLC lines; canary G1 (group 4)"),
    _row("W11", "dev_owned_vs_E", "device",
         ("--actor", "device", "--loops", "1", "--dir", "rd",
          "--hint", "owned", "--setup", "host_shared:36", "--ws-bytes", "1M",
          "--window-bytes", "1M", "--target", "dram:1"),
         (("cas_wr", None, 0.1),),
         "A3: one pass over a window one L2 holds; A4: cas_rd is a witness"),
    _row("W12", "dev_nc_4M_far", "device",
         DEV4M + ("--dir", "wr", "--hint", "nc", "--window-bytes", "4M",
                  "--target", "dram:0"), (("cas_wr", 0.9, None),),
         "W2, RS-homed; A10"),
    _row("W13", "host_wr_1G_far", "host",
         HOST + ("--dir", "wr", "--ws-bytes", "1G", "--target", "dram:0"),
         (("cas_rd", 0.9, None), ("cas_wr", 0.9, None)), "W5, RS-homed (A11)"),
    _row("W14", "host_rd_1G_far", "host",
         HOST + ("--dir", "rd", "--ws-bytes", "1G", "--target", "dram:0"),
         (("cas_rd", 0.9, 1.2),), "W4, RS-homed (A11)"),
))

# Tier 2 (ds s3).  A9: NOT RUN by default -- under --duration-ms the placed
# state is consumed by the first pass, and --repeat-with-setup (which would
# rebuild it) is refused together with --pmon-group, so neither row can reach
# ~1/op.  Kept so the tables name them and the runner can explain the refusal.
TIER2_ROWS = OrderedDict((r.id, r) for r in (
    _row("T1", "host_nt_vs_llcm", "host",
         HOST + ("--dir", "wr", "--nt", "--setup", "host_dirty_evict:37",
                 "--ws-bytes", "4M", "--target", "dram:1"), (),
         "A9: MISC.WC_ALIASING positive; NOT RUN"),
    _row("T2", "host_wr_vs_S", "host",
         HOST + ("--dir", "wr", "--setup", "host_shared_multi:37,38",
                 "--ws-bytes", "4M", "--target", "dram:1"), (),
         "A9: MISC.RFO_HIT_S positive; NOT RUN"),
))
ALL_ROWS = OrderedDict(list(ROWS.items()) + list(TIER2_ROWS.items()))

# ---- groups and slots: the names and encodings of src/bandwidth/bw_pmon.c --
# xtra is xtra[57:32] (ds s7), NOT the shifted 64-bit umask_ext.
_LLC = 0x34
_VIC = 0x37
_TI = 0x35
GROUPS = OrderedDict((
    (3, ("src", (
        Slot("LLC_LOOKUP.SF_E", _LLC, 0x04, 0x1FE0),
        Slot("LLC_LOOKUP.SF_S", _LLC, 0x02, 0x1FE0),
        Slot("LLC_LOOKUP.LLC_M", _LLC, 0x40, 0x1FE0),
        Slot("SNOOP_RESP.LND", 0x5C, 0x3C, 0)))),
    (4, ("src_clean", (
        Slot("LLC_LOOKUP.LLC_S", _LLC, 0x10, 0x1FE0),
        Slot("LLC_LOOKUP.LLC_E", _LLC, 0x20, 0x1FE0),
        Slot("LLC_LOOKUP.SF_ANY", _LLC, 0x0E, 0x1FE0),
        Slot("SNOOP_RESP.LND", 0x5C, 0x3C, 0)))),
    (71, ("sfb_q_sf_state", (
        Slot("SF_EVICTION.M", 0x3D, 0x01, 0),
        Slot("SF_EVICTION.E", 0x3D, 0x02, 0),
        Slot("SF_EVICTION.S", 0x3D, 0x04, 0),
        Slot("LLC_VICTIMS.M_STATE", _VIC, 0x01, 0)))),
    (117, ("llc_wr_state", (
        Slot("llc_wr_any", _LLC, 0xFF, 0x1FC2),
        Slot("llc_wr_miss", _LLC, 0x01, 0x1FC2),
        Slot("llc_wr_m", _LLC, 0x40, 0x1FC2),
        Slot("llc_wr_es", _LLC, 0x30, 0x1FC2)))),
    (118, ("llc_wr_src", (
        Slot("llc_wr_local", _LLC, 0xFF, 0x1842),
        Slot("llc_wr_rnosnp", _LLC, 0xFF, 0x1C02),
        Slot("llc_wr_rsnp", _LLC, 0xFF, 0x1A02),
        Slot("llc_wr_manual_local", _LLC, 0xFF, 0x0842)))),
    (119, ("llc_req_class", (
        Slot("llc_drd_any", _LLC, 0xFF, 0x1FC1),
        Slot("llc_rfo_any", _LLC, 0xFF, 0x1FC8),
        Slot("llc_flush_any", _LLC, 0xFF, 0x1FC4),
        Slot("llc_crd_any", _LLC, 0xFF, 0x1FD0)))),
    (120, ("llc_miss_class", (
        Slot("llc_miss_all", _LLC, 0x01, 0x1FE0),
        Slot("llc_drd_miss", _LLC, 0x01, 0x1FC1),
        Slot("llc_rfo_miss", _LLC, 0x01, 0x1FC8),
        Slot("llc_wr_miss2", _LLC, 0x01, 0x1FC2)))),
    (121, ("llc_victims_state", (
        Slot("llc_vic_m", _VIC, 0x01, 0),
        Slot("llc_vic_e", _VIC, 0x02, 0),
        Slot("llc_vic_s", _VIC, 0x04, 0),
        Slot("llc_vic_all", _VIC, 0x0F, 0)))),
    (122, ("llc_victims_src", (
        Slot("llc_vic_ia", _VIC, 0x20, 0),
        Slot("llc_vic_io", _VIC, 0x10, 0),
        Slot("llc_vic_local", _VIC, 0x0F, 0x20),
        Slot("llc_vic_remote", _VIC, 0x0F, 0x80)))),
    (123, ("wb_push", (
        Slot("wbpush_llc", 0x56, 0x01, 0),
        Slot("wbpush_mem", 0x56, 0x02, 0),
        Slot("tor_ins_ia_wbmtoi", _TI, 0x01, 0xCC27FF),
        Slot("tor_ins_all", _TI, 0xFF, 0xC001FF)))),
    (124, ("ha_misc", (
        Slot("misc_rspi_fse", 0x39, 0x01, 0),
        Slot("misc_wc_alias", 0x39, 0x02, 0),
        Slot("misc_rfo_hit_s", 0x39, 0x08, 0),
        Slot("misc_cv0_pref", 0x39, 0x30, 0)))),
    (125, ("misc2_llc", (
        Slot("misc2_rmw_llc_cv", 0x6A, 0x10, 0),
        Slot("misc2_gotrk_ins", 0x6A, 0x01, 0),
        Slot("misc2_gotrck_in", 0x6A, 0x02, 0),
        Slot("misc2_gt1_akc", 0x6A, 0x20, 0)))),
    (126, ("tor_evict_ab", (
        Slot("tor_occ_evict", 0x36, 0x02, 0xC001FF),
        Slot("tor_ins_evict_nf", _TI, 0x02, 0xC001FF),
        Slot("tor_ins_evict_x0", _TI, 0x02, 0),
        Slot("tor_ins_llcvictim", _TI, 0xFF, 0xC18FFF)))),
    (127, ("tor_victim_opc", (
        Slot("tor_ins_victim", _TI, 0xFF, 0xC0DFFF),
        Slot("tor_ins_evict_llcv", _TI, 0x02, 0xC18FFF),
        Slot("tor_ins_llcvictim2", _TI, 0xFF, 0xC18FFF),
        Slot("tor_ins_all2", _TI, 0xFF, 0xC001FF)))),
    (128, ("hitme_wb", (
        Slot("hitme_lk_read", 0x5E, 0x01, 0),
        Slot("hitme_lk_write", 0x5E, 0x02, 0),
        Slot("hitme_hit_wbmtoe", 0x5F, 0x08, 0),
        Slot("hitme_hit_wbmtoi_s", 0x5F, 0x10, 0)))),
))


# ---- ds s6, transcribed (A8 lists every interpretation) -------------------
def _E(pos=(), neg=(), pos_if_hit=(), family=None, note=""):
    return Expect(tuple(pos), tuple(neg), tuple(pos_if_hit), family, note)


_NO_ROW = "no s6 row: judged dead / ambient_only / unexplained only"
_CANARY = "canary slot (already validated); no s6 row"
_VICTIM_OPC = "s6: at least one of LLCVictim / Victim ~1 on W4/W5"
EXPECT = {
    (3, "LLC_LOOKUP.SF_E"): _E(note=_CANARY),
    (3, "LLC_LOOKUP.SF_S"): _E(note=_CANARY),
    (3, "LLC_LOOKUP.LLC_M"): _E(pos=("W1",), neg=("W2",),
                                note="canary G1: W1 >= 0.9, W2 <= 0.1"),
    (3, "SNOOP_RESP.LND"): _E(note=_CANARY),
    (4, "LLC_LOOKUP.LLC_S"): _E(family="clean_llc",
                                note="canary G1: W10 llc_s + llc_e >= 0.9"),
    (4, "LLC_LOOKUP.LLC_E"): _E(family="clean_llc",
                                note="canary G1: W10 llc_s + llc_e >= 0.9"),
    (4, "LLC_LOOKUP.SF_ANY"): _E(note=_CANARY),
    (4, "SNOOP_RESP.LND"): _E(note=_CANARY),
    (71, "SF_EVICTION.M"): _E(neg=("W6",), family="sf_evict"),
    (71, "SF_EVICTION.E"): _E(neg=("W6",), family="sf_evict"),
    (71, "SF_EVICTION.S"): _E(neg=("W6",), family="sf_evict"),
    (71, "LLC_VICTIMS.M_STATE"): _E(pos=("W5", "W13", "W1b"),
                                    neg=("W4", "W6", "W1"),
                                    note="A8: llc_vic_m's encoding and rows"),
    (117, "llc_wr_any"): _E(pos=("W1", "W3"), neg=("W4", "W6"),
                            note="s6 discriminator: W2 ~1 -> `writes` is a "
                                 "request class; W2 ~0 -> install/modify"),
    (117, "llc_wr_miss"): _E(pos=("W1",), neg=("W3",),
                             note="s6 alternative: W1 ~0 with llc_wr_m ~1 -> "
                                  "the line was already M at lookup"),
    (117, "llc_wr_m"): _E(note=_NO_ROW),
    (117, "llc_wr_es"): _E(note=_NO_ROW),
    (118, "llc_wr_local"): _E(pos=("W3",), pos_if_hit=("W1",),
                              note="s6: core writes; the device is on this "
                                   "bit if W1 >= 0.5"),
    (118, "llc_wr_rnosnp"): _E(pos_if_hit=("W1",),
                               note="s6: the device is on this bit if "
                                    "W1 >= 0.5"),
    (118, "llc_wr_rsnp"): _E(note=_NO_ROW),
    (118, "llc_wr_manual_local"): _E(pos=("W3",),
                                     note="A8: llc_wr_local without "
                                          "remote_hom, on an LS-homed row"),
    (119, "llc_drd_any"): _E(pos=("W4",), neg=("W1", "W2")),
    (119, "llc_rfo_any"): _E(pos=("W3", "W5"), neg=("W1", "W2")),
    (119, "llc_flush_any"): _E(pos=("W8",), neg=("W1", "W2")),
    (119, "llc_crd_any"): _E(note=_NO_ROW),
    (120, "llc_miss_all"): _E(pos=("W4", "W5"), neg=("W6", "W10")),
    (120, "llc_drd_miss"): _E(note=_NO_ROW),
    (120, "llc_rfo_miss"): _E(note=_NO_ROW),
    (120, "llc_wr_miss2"): _E(pos=("W1",), neg=("W3",),
                              note="A8: llc_wr_miss's encoding (s5.2 "
                                   "cross-check)"),
    (121, "llc_vic_m"): _E(pos=("W5", "W13", "W1b"), neg=("W4", "W6", "W1")),
    (121, "llc_vic_e"): _E(neg=("W5",), family="vic_es"),
    (121, "llc_vic_s"): _E(neg=("W5",), family="vic_es"),
    (121, "llc_vic_all"): _E(pos=("W4", "W5", "W13", "W14", "W1b"),
                             neg=("W6",),
                             note="A8: the union of the M and E+S rows"),
    (122, "llc_vic_ia"): _E(pos=("W4", "W5")),
    (122, "llc_vic_io"): _E(pos=("W1b",),
                            note="s6 candidate: is a device push's "
                                 "eviction IO?"),
    (122, "llc_vic_local"): _E(pos=("W4", "W5")),
    (122, "llc_vic_remote"): _E(pos=("W13", "W14")),
    (123, "wbpush_llc"): _E(pos=("W1",), neg=("W2", "W3"),
                            note="s6 candidate; all zero -> needs an "
                                 "in-window CLDEMOTE load (s10.7)"),
    (123, "wbpush_mem"): _E(pos=("W1b",), neg=("W1",)),
    (123, "tor_ins_ia_wbmtoi"): _E(note=_NO_ROW),
    (123, "tor_ins_all"): _E(note="denominator; " + _NO_ROW),
    (124, "misc_rspi_fse"): _E(pos=("W11",), neg=("W1", "W4"),
                               note="A4: read beside W11's cas_rd"),
    (124, "misc_wc_alias"): _E(pos=("T1",), neg=("W7",),
                               note="positive row is tier 2 (A9, NOT RUN)"),
    (124, "misc_rfo_hit_s"): _E(pos=("T2",), neg=("W3",),
                                note="positive row is tier 2 (A9, NOT RUN)"),
    (124, "misc_cv0_pref"): _E(note=_NO_ROW),
    (125, "misc2_rmw_llc_cv"): _E(note=_NO_ROW),
    (125, "misc2_gotrk_ins"): _E(note=_NO_ROW),
    (125, "misc2_gotrck_in"): _E(note=_NO_ROW),
    (125, "misc2_gt1_akc"): _E(note=_NO_ROW),
    (126, "tor_occ_evict"): _E(note="occupancy; occ/ins recorded on W4/W5, "
                                    "not a verdict input"),
    (126, "tor_ins_evict_nf"): _E(pos=("W4", "W5"), neg=("W6", "W10"),
                                  note="G6 A/B against tor_ins_evict_x0"),
    (126, "tor_ins_evict_x0"): _E(pos=("W4", "W5"), neg=("W6", "W10"),
                                  note="G6 A/B against tor_ins_evict_nf"),
    (126, "tor_ins_llcvictim"): _E(pos=("W4", "W5"), neg=("W6",),
                                   note=_VICTIM_OPC),
    (127, "tor_ins_victim"): _E(pos=("W4", "W5"), neg=("W6",),
                                note=_VICTIM_OPC),
    (127, "tor_ins_evict_llcv"): _E(pos=("W4", "W5"), neg=("W6",),
                                    note="A8: LLCVictim inside the EVICT "
                                         "class; " + _VICTIM_OPC),
    (127, "tor_ins_llcvictim2"): _E(pos=("W4", "W5"), neg=("W6",),
                                    note=_VICTIM_OPC),
    (127, "tor_ins_all2"): _E(note="denominator; " + _NO_ROW),
    (128, "hitme_lk_read"): _E(note=_NO_ROW),
    (128, "hitme_lk_write"): _E(pos=("W13",), neg=("W5",)),
    (128, "hitme_hit_wbmtoe"): _E(note="no positive row: these loads issue "
                                       "no WbMtoE"),
    (128, "hitme_hit_wbmtoi_s"): _E(pos=("W13",), neg=("W5",)),
}

# A family's positive is a SUM over its members (ds s6 "之和").
FAMILIES = {
    "clean_llc": Family(((4, "LLC_LOOKUP.LLC_S"), (4, "LLC_LOOKUP.LLC_E")),
                        ("W10",), POS_LO, "canary G1 pair"),
    "vic_es": Family(((121, "llc_vic_e"), (121, "llc_vic_s")),
                     ("W4", "W14"), POS_LO, "s6: W4/W14 E+S ~ 1"),
    "sf_evict": Family(((71, "SF_EVICTION.M"), (71, "SF_EVICTION.E"),
                        (71, "SF_EVICTION.S")),
                       ("W4", "W5"), SF_EVICT_POS,
                       "s6: W4/W5 M+E+S > 0 (A8: > 0 := >= 0.02)"),
}

# ds s5.3 G4 plus the s5.2 cross-check of llc_wr_miss2.
SUM_RULES = (
    SumRule("wr_state_sum", "eq", ((117, "llc_wr_any"),),
            ((117, "llc_wr_miss"), (117, "llc_wr_m"), (117, "llc_wr_es")),
            SUM_TOL, "G4: any = miss + m + es"),
    SumRule("vic_state_sum", "eq", ((121, "llc_vic_all"),),
            ((121, "llc_vic_m"), (121, "llc_vic_e"), (121, "llc_vic_s")),
            SUM_TOL, "G4: all = m + e + s (F folds into S)"),
    SumRule("vic_home_sum", "eq",
            ((122, "llc_vic_local"), (122, "llc_vic_remote")),
            ((121, "llc_vic_all"),), SUM_TOL, "G4: local + remote = all"),
    SumRule("vic_src_bound", "le",
            ((122, "llc_vic_ia"), (122, "llc_vic_io")),
            ((121, "llc_vic_all"),), SUM_TOL, "G4: ia + io <= all"),
    SumRule("llcvictim_repro", "eq", ((126, "tor_ins_llcvictim"),),
            ((127, "tor_ins_llcvictim2"),), REPRO_TOL,
            "G4: the same encoding in two windows"),
    SumRule("wr_miss_repro", "eq", ((120, "llc_wr_miss2"),),
            ((117, "llc_wr_miss"),), SUM_TOL,
            "s5.2 cross-check: the same encoding in two windows (A8)"),
)

# ds s5.3 G1.  what: "slot" (sum of the listed slots' per_op), "cas_rd",
# "cas_wr" (per op, from that group's cell of the row).
CANARY_GATES = {
    "W1": (Check("slot", 3, ("LLC_LOOKUP.LLC_M",), 0.9, None),
           Check("cas_wr", 3, (), None, 0.05)),
    "W2": (Check("cas_wr", 3, (), 0.9, None),
           Check("slot", 3, ("LLC_LOOKUP.LLC_M",), None, 0.1)),
    "W10": (Check("slot", 4, ("LLC_LOOKUP.LLC_S", "LLC_LOOKUP.LLC_E"),
                  0.9, None),),
}

AMENDMENTS = (
    "A1 W1b is a 15th row: tier 1 = 15 rows x 15 groups = 225 cells, and "
    "the dead rule reads every row, not '14'.  W1b has no G2 band.",
    "A2 W9 --hint shared -> owned (name dev_owned_4M).  RdShared evicts "
    "CleanEvictNoData: no host copy survives and every pass re-reads DRAM "
    "(device_evict_destination s1, Arm B: cas_rd 0.99/op), which contradicts "
    "W9's own text and its cas <= 0.1 band.  RdOwn evicts CleanEvict and "
    "the E copy lands in the LS LLC (Arm B 4 MiB: llc_e 0.885, cas_rd "
    "0.009).",
    "A3 W11 --ws-bytes 4M --window-bytes 4M --loops 4 -> 1M / 1M / 1.  "
    "Ops = window/64 x loops, so the ds walks the window 4 times and only "
    "pass 1 meets a placed copy; host_shared caps placement at one L2 "
    "(2 MiB), so half of pass 1 is flushed: <= 0.125 snooped ops per op, the "
    "positive (>= 0.5) is unreachable.  1 MiB fits one L2; one pass visits "
    "each line once.",
    "A4 W11's G2 band: cas_wr <= 0.1 only.  A snoop that silently drops a "
    "clean E copy (RspI) leaves the home to read DRAM, so cas_rd ~1 is the "
    "expected pairing with MISC.RSPI_WAS_FSE ~1; a forward would give "
    "cas_rd ~0 and RSPI_WAS_FSE ~0.  cas_rd is recorded as that witness.",
    "A5 bw_run writes pm_<slot>_idle (the idle arm's raw count, both "
    "sockets).  G3 and the dead rule need it and bw_run did not emit it.  "
    "Output only: no window logic changed.",
    "A6 The runner is run_smoke.py (Python), not run_smoke.sh: it reuses "
    "python/lib/prefetch_msr.PrefetchBracket and the shared rig lock instead "
    "of a copied shell block, and it shares these tables with the reducer.",
    "A7 The runner reserves 2 MiB hugepages on nodes 0/1 (as-found "
    "restored), and every cell must report hugetlb=1: a 4 KiB fallback adds "
    "page-walk reads to the LLC counts.",
    "A8 s6 transcription choices: llc_wr_manual_local and llc_wr_miss2 and "
    "LLC_VICTIMS.M_STATE share their twins' rows; llc_vic_all takes the "
    "union of the M and E+S rows; SF_EVICTION's '> 0' is >= 0.02; "
    "tor_ins_evict_llcv joins the LLCVictim family; a family's positive is a "
    "sum; `dead` is tested before `alive`; a slot with a gated or void row "
    "can be neither dead nor ambient_only.",
    "A9 Tier 2 (T1/T2) NOT RUN: under --duration-ms the placed LLC-M / S "
    "state is consumed on the first pass, and --repeat-with-setup is refused "
    "with --pmon-group, so neither row can reach ~1/op (the ds's own "
    "fallback: record NOT RUN, do not change bw_run).",
    "A10 W1, W2, W9, W12 (4 MiB window over the 64 MiB allocation) run "
    "--loops 64, i.e. 4.19 M ops per cell: the construction "
    "device_evict_destination Arm 0 / Arm B calibrated.  bw_run's device op "
    "count is window/64 x loops, so the ds's --loops 4 walks a 4 MiB window "
    "4 times and the cold first pass is 25 % of the ops.  Found by canary "
    "G1 in run 20260911_0416_tier1: W1 llc_m = 0.750 (= 3/4), row VOID; the "
    "run was stopped and restarted.  W1b keeps --loops 4 (64 MiB window, "
    "4.19 M ops, Arm 0's own row); W10, W11 unchanged.",
    "A11 W4, W5, W13, W14 --ws-bytes 256M -> 1G.  Their G2 band says every "
    "read misses (cas_rd ~1); in run 20260911_0416_tier1 the W4 cells read "
    "cas_rd 0.827-0.888 with llc_miss_all 0.886, i.e. a single-core 256 MiB "
    "stream keeps ~11 % of its lines in the ~60 MiB LLC between passes and "
    "fails its own band.  At 1 GiB the LLC can hold at most ~6 % of the "
    "stream, so cas_rd >= 0.94 by capacity alone.  The band is unchanged; "
    "only the construction moves.  W7 (NT, allocates nothing) keeps 256M.",
    "A12 Before every measured cell the runner scrubs the LS LLC: a clean "
    "256 MiB host read on core 36 (node 1, 300 ms, no PMON, no iMC, no "
    "CSV; log raw/<case>/scrub.log).  Then a row's own fills evict clean "
    "lines only.  Evidence, run 20260911_bandcheck: W11 cas_wr 0.272/op in "
    "one cell and 0.006 in its twin -- the 16384-op W11 window evicts about "
    "one leftover LLC line per op, and the leftovers of earlier rows are "
    "partly dirty, so the ops band depended on which row ran before.",
    "A13 (an expectation stated before the run, not a change) W10's canary "
    "G1 (llc_s + llc_e >= 0.9) is expected to FAIL and W10 to be row_void: "
    "host_llc places with CLDEMOTE, a hint, and bw_host.c:351-374 records "
    "0.25-0.56 DRAM CAS/op left by the placement itself and 45-95 % "
    "residency (measured 2026-08-08); the bandcheck read cas_rd 0.48 / "
    "0.86.  The gate is kept.  Consequence under ds s5.4: llc_miss_all and "
    "tor_ins_evict_nf/x0 lose their W10 negative row and cannot be alive "
    "unless ds s6 is amended.",
)


# ---- functions ---------------------------------------------------------------
_CASE = re.compile(r"^(W\d+b?|T\d+)_(\d+)(?:_r(\d+))?$")


def case_name(row, group, rep=1):
    return "%s_%d" % (row, group) if rep == 1 else "%s_%d_r%d" % (row, group, rep)


def parse_case(case):
    m = _CASE.match(case or "")
    if not m:
        return None
    return m.group(1), int(m.group(2)), int(m.group(3) or 1)


def group_name(group):
    return GROUPS[group][0]


def slots_of(group):
    return GROUPS[group][1]


def all_slots():
    return [(g, s) for g in GROUPS for s in slots_of(g)]


def all_slots_keys():
    return [(g, s.name) for g in GROUPS for s in slots_of(g)]


def cells(tier=1, rows=None, groups=None):
    """The ordered (row, group) list: row by row, canaries first (ds s4)."""
    table = ROWS if tier == 1 else TIER2_ROWS
    gs = TIER1_GROUPS if tier == 1 else TIER2_GROUPS
    out = []
    for r in table:
        if rows and r not in rows:
            continue
        for g in gs:
            if groups and g not in groups:
                continue
            out.append((r, g))
    return out


def cell_argv(bw_run, bdf, row, group, csv_path, rep=1):
    return ([bw_run, "--bdf", bdf] + list(ALL_ROWS[row].argv) + list(COMMON)
            + ["--pmon-group", str(group), "--case",
               case_name(row, group, rep), "--csv", csv_path])


def scrub_argv(bw_run, bdf):
    """The A12 LLC scrub that precedes every measured cell."""
    return [bw_run, "--bdf", bdf] + list(SCRUB)


def _size(s):
    mult = {"K": 1 << 10, "M": 1 << 20, "G": 1 << 30}
    s = s.strip().upper()
    return int(s[:-1]) * mult[s[-1]] if s[-1] in mult else int(s)


def arg_of(row, flag, default=None):
    a = ALL_ROWS[row].argv
    return a[a.index(flag) + 1] if flag in a else default


def device_ops(row):
    """bw_run's device op count: window/64 x loops (A10)."""
    win = _size(arg_of(row, "--window-bytes", arg_of(row, "--ws-bytes", "8M")))
    return win // 64 * int(arg_of(row, "--loops", "4"))


def hugepages_needed(rows):
    """2 MiB pages per node for the largest single buffer placed there, plus
    16 spare.  One bw_run at a time, so the maximum, not the sum."""
    need = {0: 0, 1: -(-_size("256M") // (2 << 20))}     # the A12 scrub
    for r in rows:
        ws = _size(arg_of(r, "--ws-bytes", "8M"))
        node = int(arg_of(r, "--target", "dram:1").split(":")[1])
        need[node] = max(need[node], -(-ws // (2 << 20)))
    return {n: (v + 16 if v else 0) for n, v in need.items()}


def validate():
    """Every reference resolves.  Returns a list of problems (empty = ok)."""
    bad = []
    keys = set(all_slots_keys())
    for k in EXPECT:
        if k not in keys:
            bad.append("EXPECT %r names no slot" % (k,))
    for k in keys:
        if k not in EXPECT:
            bad.append("slot %r has no EXPECT entry" % (k,))
    for k, e in EXPECT.items():
        for r in e.pos + e.neg + e.pos_if_hit:
            if r not in ALL_ROWS:
                bad.append("EXPECT %r names row %s" % (k, r))
        if e.family and (e.family not in FAMILIES
                         or k not in FAMILIES[e.family].members):
            bad.append("EXPECT %r family %s does not list it" % (k, e.family))
    for name, f in FAMILIES.items():
        for m in f.members:
            if m not in keys or EXPECT.get(m, _E()).family != name:
                bad.append("family %s member %r" % (name, m))
        for r in f.pos:
            if r not in ALL_ROWS:
                bad.append("family %s row %s" % (name, r))
    for rule in SUM_RULES:
        for m in rule.lhs + rule.rhs:
            if m not in keys:
                bad.append("sum rule %s member %r" % (rule.id, m))
        if rule.kind not in ("eq", "le"):
            bad.append("sum rule %s kind %s" % (rule.id, rule.kind))
    for r, checks in CANARY_GATES.items():
        if r not in ROWS:
            bad.append("canary row %s" % r)
        for c in checks:
            if c.group not in CANARY_GROUPS or c.what not in ("slot", "cas_rd",
                                                              "cas_wr"):
                bad.append("canary check %r" % (c,))
            for s in c.slots:
                if (c.group, s) not in keys:
                    bad.append("canary slot %s" % s)
    for r in ALL_ROWS.values():
        for key, lo, hi in r.band:
            if key not in ("cas_rd", "cas_wr") or (lo is None and hi is None):
                bad.append("row %s band %r" % (r.id, (key, lo, hi)))
        if "--target" not in r.argv:
            bad.append("row %s has no explicit --target" % r.id)
    names = [s.name for g in NEW_GROUPS for s in slots_of(g)]
    if len(names) != len(set(names)):
        bad.append("a new-group slot name repeats")
    return bad
