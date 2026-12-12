/**
 * File: src/experiments/cha_imc_bottleneck/gd_pmon.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The event tables and the three-box measurement window declared in
 *   gd_pmon.h. Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md
 *   §5.1; execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §1.
 *
 *   WHAT THIS FILE OWNS AND WHAT IT BORROWS. It owns the plat_imc_t handles
 *   for `uncore_imc_N` and `uncore_m2m_N` of the home socket. It BORROWS the
 *   plat_cha_t: the CHA PMON is a process singleton (plat_pmon_cha.h), the
 *   caller opens it once for the whole run and also owns the uncore-ratio pin
 *   that has to be applied before the first timed window. gd_pmon_open()
 *   reprograms it; gd_pmon_close() must not close it, or the run's second cell
 *   would find the boxes unprogrammed and the shutter in an unknown state.
 *
 *   WHY ONE SHUTTER COVERS THREE KINDS OF BOX. MSR 0x2ff0 bit 0 (the global
 *   PMON freeze) gates the perf uncore_imc / uncore_m2m boxes exactly as it
 *   gates the CHA MSR counters, so plat_cha_shutter() is the shutter for all
 *   three. Elsewhere in this tree that coupling is a trap -- a tool that exits
 *   frozen makes every later `perf stat -e uncore_imc...` read 0 with no error
 *   (see the GLOBAL FREEZE GOTCHA in plat_pmon_imc.h). Here it is the
 *   mechanism: it is what makes the CHA figure, the M2M figure and the per-box
 *   CAS vector cover the SAME interval, which is the whole point of a
 *   placement experiment that has to prove `same IMC` and `same CHA`
 *   separately.
 *
 *   ORDERING IS LOAD-BEARING. begin() snapshots all three domains and only
 *   THEN opens the shutter; end() closes the shutter and only THEN snapshots.
 *   The reverse order lets the ~1 ms of preads that a full CHA snapshot costs
 *   run with the counters live, which folds the snapshot's own uncore traffic
 *   into the window -- a per-CHA figure where the box being read is also the
 *   box doing the reading.
 *
 *   TWO PASSES, NOT SIX (plan §1). ds §5.1 names six counter groups. CHA, M2M
 *   and iMC are three independent boxes with independent 4-counter budgets, so
 *   the six groups fit in two physical re-runs. `base` carries everything a
 *   formal cell must have -- path identity (HitMe/DIR), the memory-side path
 *   (M2M) and the placement vector (per-box CAS) -- inside ONE window, which
 *   turns G_PASS_MATCH's cross-pass tolerance into an identity for those
 *   columns instead of an approximation to be forgiven.
 *
 *   A FAILED fd IS NOT A MEASURED ZERO. plat_imc_open_pmu() succeeds on a
 *   PARTIAL open, and a counter whose fd never opened reads back 0. A hole in
 *   the per-box vector is exactly how a placement gate (G_LOC_IMC) would be
 *   passed by a vector that was never measured, so gd_pmon_unavailable() is
 *   summed here and the caller must write those columns EMPTY, not 0.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"

#include "gd_pmon.h"

/* ---- M2M encodings that have no named constant anywhere yet --------------
 *
 * SOURCE, stated plainly: these are MEASURED-ELSEWHERE encodings, copied from
 * the validated M2M pass table `S1_M2M_A` in
 * src/experiments/host_directory/hitme_warm_cold_probe.c (around lines
 * 196-205), where they are written on the PCICFG path as
 * (event, umask, xtra) = (0x20, 0x01, 0), (0x56, 0x0F, 0), (0x58, 0x0F, 0).
 * They are SPR M2M DIRECTORY_LOOKUP.ANY, PREFCAM_INSERTS (XPT|UPI, both
 * channels) and PREFCAM_DEMAND_DROPS (same umask).
 *
 * SPELLING. plat_pmon_imc takes the PERF COMBINED umask, which is
 * `low_umask | (xtra << 8)` (plat_pmon_imc.h, UMASK ENCODING). All three have
 * xtra = 0, so the combined value is just the low umask -- unlike
 * PLAT_M2M_UM_IMC_READS_ALL (0x0304), whose xtra 0x03 does show up. Do not
 * "helpfully" widen these to a 4-digit form: the ext bits of an M2M event are
 * per-event filters, not a channel selector that is safe to guess.
 *
 * When these three get named constants in plat_pmon_imc.h, delete this block
 * and use them -- they are here because the constant does not exist, not
 * because this experiment wants a private spelling. */
#define GD_M2M_EV_DIR_LOOKUP    0x20
#define GD_M2M_UM_DIR_LOOKUP    0x0001u   /* DIRECTORY_LOOKUP.ANY           */
#define GD_M2M_EV_PREFCAM_INS   0x56
#define GD_M2M_EV_PREFCAM_DROP  0x58
#define GD_M2M_UM_PREFCAM       0x000fu   /* XPT|UPI, both channels          */

/* ---- the programmed tables ----------------------------------------------
 * SLOT ORDER IS THE CONTRACT. The reducer reads CSV columns, not names, so
 * these tables and the enums in gd_pmon.h move together or not at all. */

/* CHA, pass `base` -- path identity (ds §5.1 group CHA-H). HITME_HIT low plus
 * DIR_LOOKUP high is the operational definition of "this op took the GDIR/DRAM
 * path" (ds §2); CLOCKTICKS is the per-box denominator that lets a residency
 * be quoted per uncore cycle rather than per wall nanosecond.
 *
 * This is the SAME four-slot group as XS_SLOT in src/re/re_rsf_xstruct_probe.c
 * (line 411), deliberately: reusing a validated group keeps this pass's path
 * identity comparable with the RSF work instead of introducing a second
 * spelling of the same question.
 *
 * CLOCKTICKS UMASK IS 0x00, NOT 0x01. Event 0x01 has no unit mask on this
 * part, and all ten of its uses in this tree write 0x00
 * (re_rsf_xstruct_probe.c:415, re_rsf_probe.c:183/243,
 * hitme_warm_cold_probe.c:222/230/286/294/1162, hitme_dir_probe.c:116,
 * cha_mesh_probe.c:99, tor_residency_probe.c:127). An undefined umask bit on a
 * CHA event does not widen the count, it selects nothing -- and this slot is a
 * DENOMINATOR, so getting it wrong does not produce a visibly broken column,
 * it produces a division by zero or a silently inflated per-cycle rate. That
 * is the failure mode this repo has already paid for once (the ds umask
 * corrections of the 2026-08-25 census). If a future measurement shows 0x01 is
 * also live, change it here and say so in the manifest. */
static const plat_cha_evt_t GD_CHA_BASE[PLAT_CHA_SLOTS] = {
    { "hitme_lookup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "hitme_hit",    CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
    { "dir_lookup",   CHA_EV_DIR_LOOKUP,   UM_DIR_LOOKUP_ANY,   0 },
    { "clockticks",   CHA_EV_CLOCKTICKS,   0x00,                0 },
};

/* CHA, pass `queue` -- home-CHA residency and admission (ds §5.1 group CHA-Q).
 *
 * SLOT 0 IS NOT NEGOTIABLE: TOR_OCCUPANCY (0x36) is counter-0 ONLY on SPR
 * (uncore guide Table 2-76, restated in plat_pmon_cha.h). In any other slot it
 * silently reads 0 -- a zero that looks exactly like "the home CHA never
 * queued anything", which is the answer this pass exists to test.
 *
 * THE QUEUE CLASS IS RRQ, NOT IA, AND THAT IS THE WHOLE POINT OF THIS PASS.
 * Both the probe and the pressure run on the REQUESTER socket and their lines
 * are homed on the OTHER one, so their requests reach the home CHA over UPI
 * and are inserted into its REMOTE request queue. TOR_INSERTS.IA (umask 0x01
 * plus xtra 0xC001FF) counts inserts made by iA cores of the socket the
 * counter lives on -- on the home socket that is a different population
 * entirely, and it does not include a single one of ours.
 *
 * This was not a guess, it was measured. campaign5_20260827_234953 ran this
 * pass with the IA class and the net TOR_INSERTS came back NEGATIVE (-12993
 * against 152840 completed pressure ops on a DD cell): the loaded window
 * carried LESS iA-core traffic than the solo bracket, because the only iA
 * traffic on the home socket was ambient. G_LOC_CHA then failed 132 of the
 * 140 queue cells while the same cells passed on the `base` pass, whose
 * DIR_LOOKUP is a home-side event and does see them.
 *
 * So slot 0/1 are TOR_OCCUPANCY.RRQ / TOR_INSERTS.RRQ and slots 2/3 are the
 * RRQ ingress pair. TOR_OCCUPANCY with umask 0x40 is UNDOCUMENTED -- Table
 * 2-125 has no RRQ row -- but it is alive by measurement on this part
 * (plat_msr.h, TOR_UMASK_RRQ_OCC_UNDOC), and plat_msr.h's own condition for
 * using it is a per-cell self-check: TOR_INSERTS.RRQ per completed op must be
 * about 1, which slot 1 provides in the same window. Any sentence built on
 * slot 0 must say "undocumented umask, validated by slot 1".
 *
 * The reject twin is a SEPARATE EVENT, not a umask: RxC_INSERTS has IRQ_REJ
 * (0x02) and PRQ_REJ (0x20) but no RRQ_REJ, so the RRQ rejections live in
 * RxC_RRQ1_REJECT (0x27), whose set-1 umask names the STRUCTURAL reasons.
 * UM_RXC_REJ1_STRUCT (0xFE) is "was it structural" with the credit-reason
 * catch-all (ANY0, bit 0) excluded, which is what "one home CHA became the
 * narrow point" (ds §6, D-H2) actually asks.
 *
 * RxC_OCCUPANCY (0x11) is also counter-0 only and therefore cannot share this
 * pass with TOR_OCCUPANCY; ingress occupancy is deliberately not measured
 * (plan §1).
 *
 * THE NON-IA TOR CLASSES STILL NEED TOR_XTRA_NOFILT. The xtra field is a
 * patchwork of one-bit filters, and 0 is not "no filter" -- it is every filter
 * clearing, which matches nothing. The working remote groups in
 * src/bandwidth/bw_pmon.c (BW_PMON_TORQ_REMOTE, BW_PMON_SFB_INGRESS_RRQ) pass
 * TOR_XTRA_NOFILT (0xC001FF) with TOR_UMASK_RRQ for exactly this reason.
 * Measured here first with ext 0: TOR_INSERTS.RRQ per completed pressure op
 * came back 0.000 on all 140 queue cells (campaign6_20260827_235301). The RxC
 * events take ext 0, as those same groups do. */
static const plat_cha_evt_t GD_CHA_QUEUE[PLAT_CHA_SLOTS] = {
    { "tor_occ_rrq", CHA_EV_TOR_OCCUPANCY,  TOR_UMASK_RRQ_OCC_UNDOC,
      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "tor_ins_rrq", CHA_EV_TOR_INSERTS,    TOR_UMASK_RRQ,
      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "rxc_ins_rrq", CHA_EV_RxC_INSERTS,    UM_RXC_INS_RRQ,          0 },
    { "rxc_rej_rrq", CHA_EV_RxC_RRQ1_REJECT, UM_RXC_REJ1_STRUCT,     0 },
};

/* iMC, pass `base` -- the placement vector (ds §5.1 group iMC-CAS). Three
 * events, not four: the fourth slot is left unprogrammed so the same box also
 * carries RPQ_INSERTS in BOTH passes, which makes RPQ_INSERTS the cross-pass
 * anchor for G_PASS_MATCH on the memory side. CAS_RD's 0xcf includes underfill
 * reads (plat_pmon_imc.h), so `pressure_dram_gbps` counts every read CAS the
 * controller actually performed, not only the demand half. */
static const plat_imc_evt_t GD_IMC_BASE[GD_IMC_B_N] = {
    { "cas_rd",  PLAT_IMC_EV_CAS,         PLAT_IMC_UM_CAS_RD },
    { "cas_wr",  PLAT_IMC_EV_CAS,         PLAT_IMC_UM_CAS_WR },
    { "rpq_ins", PLAT_IMC_EV_RPQ_INSERTS, PLAT_IMC_UM_RPQ_INSERTS },
};

/* iMC, pass `queue` -- controller queue (ds §5.1 group iMC-Q). RPQ_OCCUPANCY
 * has NO combined PCH0|PCH1 umask, so the two half-channel events are read
 * separately and the caller sums them; RPQ_INSERTS and WPQ_INSERTS each cover
 * both halves in one umask (plat_pmon_imc.h). Occupancy is in uncore cycles,
 * which is why plat_cha_uncore_pin() has to be in force before the first
 * window -- an unpinned mesh clock makes a residency comparison across rungs
 * meaningless. */
static const plat_imc_evt_t GD_IMC_QUEUE[PLAT_IMC_SLOTS] = {
    { "rpq_occ0", PLAT_IMC_EV_RPQ_OCC_PCH0, PLAT_IMC_UM_RPQ_OCC },
    { "rpq_occ1", PLAT_IMC_EV_RPQ_OCC_PCH1, PLAT_IMC_UM_RPQ_OCC },
    { "rpq_ins",  PLAT_IMC_EV_RPQ_INSERTS,  PLAT_IMC_UM_RPQ_INSERTS },
    { "wpq_ins",  PLAT_IMC_EV_WPQ_INSERTS,  PLAT_IMC_UM_WPQ_INSERTS },
};

/* M2M -- the SAME table in both passes (plan §1). The M2M box has its own
 * 4-counter budget, so nothing is gained by splitting it, and keeping it
 * identical makes the memory-side path columns directly comparable between
 * `base` and `queue` rows of the same logical cell. DIRECTORY_LOOKUP is the
 * home-side witness that the in-memory directory was consulted; IMC_READS is
 * the mesh-side count of reads handed to the controller; the PREFCAM pair
 * separates a speculative memory read that was ISSUED from one that was
 * DROPPED, so a CAS delta is not read as demand traffic when it was
 * prefetch-camera activity. */
static const plat_imc_evt_t GD_M2M_TBL[PLAT_IMC_SLOTS] = {
    { "m2m_dir_lookup",   GD_M2M_EV_DIR_LOOKUP,   GD_M2M_UM_DIR_LOOKUP },
    { "m2m_imc_reads",    PLAT_M2M_EV_IMC_READS,  PLAT_M2M_UM_IMC_READS_ALL },
    { "m2m_prefcam_ins",  GD_M2M_EV_PREFCAM_INS,  GD_M2M_UM_PREFCAM },
    { "m2m_prefcam_drop", GD_M2M_EV_PREFCAM_DROP, GD_M2M_UM_PREFCAM },
};

/* CHA, pass `queue_write` -- the home CHA's WRITE-BACK ingress.
 *
 * WHY WBQ AND NOT A WRITE-FLAVOURED TOR CLASS. The write traffic this pass
 * exists to see arrives at the home CHA from the OTHER socket, and the remote
 * queue a writeback lands in is the WBQ (plat_msr.h: UM_RXC_INS_WBQ 0x80,
 * TOR_UMASK_WBQ 0x80 "remote-socket write-backs"). It is the write twin of the
 * RRQ argument spelled out above GD_CHA_QUEUE, and it fails the same way if
 * ignored: an IA-class write counter on the home socket counts a different
 * population entirely and nets NEGATIVE against the solo bracket.
 *
 * SLOT 0 IS NOT NEGOTIABLE, for the second time in this file. RxC_OCCUPANCY
 * (0x11) is counter-0 ONLY on SPR (plat_msr.h, and the uncore guide's Table
 * 2-109 note). In any other slot it reads a silent 0 -- indistinguishable from
 * "the write-back queue never held anything", which is the one thing this pass
 * is here to test. It is also why RxC_OCCUPANCY and TOR_OCCUPANCY can never
 * share a pass, and therefore why `queue` and `queue_write` are two passes and
 * not one wider table.
 *
 * SLOT 3 IS THE INGRESS ANCHOR. RxC_INSERTS.RRQ is slot 2 of `queue`; carrying
 * it here as well gives the two queue passes of one logical cell a counter
 * they must agree on, independently of the memory side's CAS anchor. */
static const plat_cha_evt_t GD_CHA_QUEUE_WR[PLAT_CHA_SLOTS] = {
    { "rxc_occ_wbq", CHA_EV_RxC_OCCUPANCY,   UM_RXC_OCC_WBQ,     0 },
    { "rxc_ins_wbq", CHA_EV_RxC_INSERTS,     UM_RXC_INS_WBQ,     0 },
    { "rxc_rej_wbq", CHA_EV_RxC_WBQ1_REJECT, UM_RXC_REJ1_STRUCT, 0 },
    { "rxc_ins_rrq", CHA_EV_RxC_INSERTS,     UM_RXC_INS_RRQ,     0 },
};

/* CHA, pass `deep` -- WHY the ingress was not admitting, split by reason class.
 *
 * SET 0 AND SET 1 ARE TWO DIFFERENT QUESTIONS, NOT TWO HALVES OF ONE. Verified
 * against the uncore guide pp.110-113 (Tables 2-114 and 2-115) on 2026-09-01:
 *
 *   RxC_REQ_Q0_RETRY (0x2A) umasks are the CREDIT reasons -- AD_REQ_VN0,
 *   AD_RSP_VN0, BL_RSP_VN0, BL_WB_VN0, BL_NCB_VN0, BL_NCS_VN0, AK_NON_UPI,
 *   IV_NON_UPI. That is UM_RXC_RETRY0_*, and ANY is 0xFF.
 *
 *   RxC_REQ_Q1_RETRY (0x2B) umasks are the STRUCTURAL reasons -- ANY0, HA,
 *   LLC_VICTIM, SF_VICTIM, VICTIM, LLC_OR_SF_WAY, ALLOW_SNP, PA_MATCH. That is
 *   the UM_RXC_REJ1_* set, and UM_RXC_REJ1_STRUCT (0xFE) is all of it with the
 *   ANY0 catch-all excluded so the total is not double counted.
 *
 * Programming a set-1 event with the set-0 umask therefore does not widen the
 * count, it counts a DIFFERENT list of reasons under the wrong name -- the
 * same silent-mislabel failure as the 2026-08-25 census umask corrections. The
 * two slots below are deliberately one of each, so "the queue could not get a
 * credit" and "the queue hit a structural conflict" are separable rather than
 * summed into an uninterpretable retry total.
 *
 * A RETRY IS NOT A REJECT. `queue` and `queue_write` carry the rejects
 * (RRQ1 / WBQ1); these are the re-injection attempts. Slot 0 is once more the
 * counter-0-only occupancy, and slot 3 is the shared RRQ insert anchor. */
static const plat_cha_evt_t GD_CHA_DEEP[PLAT_CHA_SLOTS] = {
    { "rxc_occ_rrq",      CHA_EV_RxC_OCCUPANCY,    UM_RXC_OCC_RRQ,     0 },
    { "rxc_retry_credit", CHA_EV_RxC_REQ_Q0_RETRY, UM_RXC_RETRY0_ANY,  0 },
    { "rxc_retry_struct", CHA_EV_RxC_REQ_Q1_RETRY, UM_RXC_REJ1_STRUCT, 0 },
    { "rxc_ins_rrq",      CHA_EV_RxC_INSERTS,      UM_RXC_INS_RRQ,     0 },
};

/* iMC, pass `queue_write` -- the WRITE pending queue, the mirror of `queue`.
 *
 * WPQ_OCCUPANCY has no combined PCH0|PCH1 umask, exactly like RPQ_OCCUPANCY,
 * so the two half-channel events are read separately and the caller sums them.
 * Encodings 0x82 / 0x83 are from the uncore guide p.161 and are NOT derivable
 * from RPQ's 0x80 / 0x81 by any rule -- see plat_pmon_imc.h, where the FULL
 * pair is the counter-example.
 *
 * SLOT 3 IS THE CROSS-PASS ANCHOR. `base` carries CAS_WR; this pass carries it
 * too, so G_PMON_PASS_MATCH can hold a write cell's queue numbers to the same
 * achieved write bandwidth the base pass measured. (`queue`'s anchor is
 * RPQ_INSERTS, which `base` also has.)
 *
 * WHAT WPQ RESIDENCY IS NOT. A write is complete for the rest of the system as
 * soon as it POSTS to the controller, so occupancy/inserts measures how deep
 * the write queue ran, not how long a write took (uncore guide p.160). */
static const plat_imc_evt_t GD_IMC_QUEUE_WR[PLAT_IMC_SLOTS] = {
    { "wpq_occ0", PLAT_IMC_EV_WPQ_OCC_PCH0, PLAT_IMC_UM_WPQ_OCC },
    { "wpq_occ1", PLAT_IMC_EV_WPQ_OCC_PCH1, PLAT_IMC_UM_WPQ_OCC },
    { "wpq_ins",  PLAT_IMC_EV_WPQ_INSERTS,  PLAT_IMC_UM_WPQ_INSERTS },
    { "cas_wr",   PLAT_IMC_EV_CAS,          PLAT_IMC_UM_CAS_WR },
};

/* iMC, pass `deep` -- occupied-at-all and FULL, which are different questions.
 *
 * NE ("not empty") divides an occupancy accumulation into an average depth;
 * FULL is an admission signal -- while the queue is full the home agent cannot
 * issue another request of that direction into the controller at all. The FULL
 * pair is per half-channel and its PCH1 code is 0x16, NOT the code after PCH0's
 * 0x22 (uncore guide p.159-160). Both halves are carried because a controller
 * can saturate one and not the other. */
static const plat_imc_evt_t GD_IMC_DEEP[PLAT_IMC_SLOTS] = {
    { "rpq_cycles_ne", PLAT_IMC_EV_RPQ_CYCLES_NE,     PLAT_IMC_UM_Q_CYCLES_NE },
    { "wpq_cycles_ne", PLAT_IMC_EV_WPQ_CYCLES_NE,     PLAT_IMC_UM_Q_CYCLES_NE },
    { "wpq_full0",     PLAT_IMC_EV_WPQ_CYC_FULL_PCH0, PLAT_IMC_UM_Q_CYC_FULL },
    { "wpq_full1",     PLAT_IMC_EV_WPQ_CYC_FULL_PCH1, PLAT_IMC_UM_Q_CYC_FULL },
};

/* UPI, per pass. `base` has NO UPI table on purpose -- see gd_pmon.h.
 *
 * ONE BOX PER LINK, OPENED ON BOTH PACKAGES. uncore_upi_N is indexed by LINK;
 * the package is chosen by which CPU perf_event_open() is called on. A path4
 * cell's request leaves S1 on an S1 Tx link and arrives on an S0 Rx link, so
 * the two directions are two different boxes and must never be summed.
 *
 * TxL_FLITS.ALL_DATA IS NOT A BYTE OR PACKET COUNT. The umask opens all three
 * slot bits, and one flit carries up to three mesh packets, so a single data
 * flit can add 0..3 (plat_pmon_imc.h). These columns are published as raw
 * event deltas and rates; nothing here converts them to bandwidth.
 *
 * TxL_INSERTS / TxL_OCCUPANCY have no unit-mask table (umask 0); RxL_INSERTS
 * and RxL_OCCUPANCY are per-slot and take PLAT_UPI_UM_SLOTS. The L0p cycle
 * pair is the link POWER STATE: a link that spent the window entering and
 * leaving a low-power state has a latency term that has nothing to do with
 * queueing, and without these two counters that term is invisible. */
static const plat_imc_evt_t GD_UPI_QUEUE[PLAT_IMC_SLOTS] = {
    { "txl_all_data", PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA },
    { "rxl_all_data", PLAT_UPI_EV_RXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA },
    { "txl_non_data", PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_NON_DATA },
    { "rxl_non_data", PLAT_UPI_EV_RXL_FLITS, PLAT_UPI_UM_FLITS_NON_DATA },
};

static const plat_imc_evt_t GD_UPI_QUEUE_WR[PLAT_IMC_SLOTS] = {
    { "txq_inserts",  PLAT_UPI_EV_TXL_BUF_INSERTS, 0 },
    { "txq_occ",      PLAT_UPI_EV_TXL_BUF_OCC,     0 },
    { "txl0p_cycles", PLAT_UPI_EV_TXL0P_CYCLES,    0 },
    { "rxl0p_cycles", PLAT_UPI_EV_RXL0P_CYCLES,    0 },
};

static const plat_imc_evt_t GD_UPI_DEEP[PLAT_IMC_SLOTS] = {
    { "upi_clockticks", PLAT_UPI_EV_CLOCKTICKS,      0 },
    { "rxq_inserts",    PLAT_UPI_EV_RXL_BUF_INSERTS, PLAT_UPI_UM_SLOTS },
    { "rxq_occ",        PLAT_UPI_EV_RXL_BUF_OCC,     PLAT_UPI_UM_SLOTS },
    { "txq_occ",        PLAT_UPI_EV_TXL_BUF_OCC,     0 },
};

/* ---- table lookup ------------------------------------------------------- */

static const plat_cha_evt_t *cha_tbl(gd_pass_t p, int *n)
{
    if (n) *n = PLAT_CHA_SLOTS;
    switch (p) {
    case GD_PASS_QUEUE:    return GD_CHA_QUEUE;
    case GD_PASS_QUEUE_WR: return GD_CHA_QUEUE_WR;
    case GD_PASS_DEEP:     return GD_CHA_DEEP;
    default:               return GD_CHA_BASE;
    }
}

static const plat_imc_evt_t *imc_tbl(gd_pass_t p, int *n)
{
    switch (p) {
    case GD_PASS_QUEUE:    if (n) *n = PLAT_IMC_SLOTS; return GD_IMC_QUEUE;
    case GD_PASS_QUEUE_WR: if (n) *n = PLAT_IMC_SLOTS; return GD_IMC_QUEUE_WR;
    case GD_PASS_DEEP:     if (n) *n = PLAT_IMC_SLOTS; return GD_IMC_DEEP;
    default:               if (n) *n = GD_IMC_B_N;     return GD_IMC_BASE;
    }
}

/* NULL for `base`, which programs no UPI box at all. */
static const plat_imc_evt_t *upi_tbl(gd_pass_t p, int *n)
{
    if (n) *n = PLAT_IMC_SLOTS;
    switch (p) {
    case GD_PASS_QUEUE:    return GD_UPI_QUEUE;
    case GD_PASS_QUEUE_WR: return GD_UPI_QUEUE_WR;
    case GD_PASS_DEEP:     return GD_UPI_DEEP;
    default:               if (n) *n = 0; return NULL;
    }
}

static const plat_imc_evt_t *m2m_tbl(int *n)
{
    if (n) *n = PLAT_IMC_SLOTS;
    return GD_M2M_TBL;
}

/* ---- pass names --------------------------------------------------------- */

const char *gd_pass_name(gd_pass_t p)
{
    switch (p) {
    case GD_PASS_BASE:     return "base";
    case GD_PASS_QUEUE:    return "queue";
    case GD_PASS_QUEUE_WR: return "queue_write";
    case GD_PASS_DEEP:     return "deep";
    default:               return "?";
    }
}

int gd_pass_parse(const char *s, gd_pass_t *out)
{
    if (!s) return -1;
    if (strcmp(s, "base") == 0)  { if (out) *out = GD_PASS_BASE;  return 0; }
    if (strcmp(s, "queue") == 0) { if (out) *out = GD_PASS_QUEUE; return 0; }
    /* dram_rw_bwlat's vocabulary spells the read-side pass `queue_read`; both
     * spellings parse to the same pass so a CLI or a manifest written in
     * either vocabulary round-trips. gd_pass_name() still returns "queue". */
    if (strcmp(s, "queue_read") == 0)  { if (out) *out = GD_PASS_QUEUE;    return 0; }
    if (strcmp(s, "queue_write") == 0) { if (out) *out = GD_PASS_QUEUE_WR; return 0; }
    if (strcmp(s, "deep") == 0)        { if (out) *out = GD_PASS_DEEP;     return 0; }
    return -1;
}

/* ---- the handle --------------------------------------------------------- */

struct gd_pmon {
    plat_cha_t *cha;            /* BORROWED -- never closed here             */
    int         home_sock;
    gd_pass_t   pass;

    plat_imc_t *imc;            /* owned                                     */
    plat_imc_t *m2m;            /* owned; NULL when the boxes did not open   */
    /* BOTH packages, because a cross-socket cell's request leaves on one
     * package's Tx link and arrives on the other's Rx link. NULL for `base`,
     * which programs no UPI at all, and NULL for a package whose boxes did not
     * open -- gd_pmon_nupi() reports 0 and the caller writes EMPTY. */
    plat_imc_t *upi[GD_UPI_SOCKS];
    int         no_m2m;
    int         unavail;        /* summed (box, event) fds that never opened */

    plat_cha_snap_t cha_a, cha_b;
    plat_imc_snap_t imc_a, imc_b;
    plat_imc_snap_t m2m_a, m2m_b;
    plat_imc_snap_t upi_a[GD_UPI_SOCKS], upi_b[GD_UPI_SOCKS];

    uint64_t    t_begin_ns;
    uint64_t    t_end_ns;
    int         have_window;    /* 0 until one begin/end pair has completed  */
};

/* CLOCK_MONOTONIC nanoseconds. Local because this is a WALL clock for a
 * multi-second window, not the TSC path plat_timer.h owns -- and because a
 * window's denominator must not depend on host_timer_calibrate() having been
 * called. */
static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

gd_pmon_t *gd_pmon_open(plat_cha_t *cha, int home_sock, gd_pass_t pass)
{
    if (!cha || home_sock < 0 || home_sock >= PLAT_CHA_SOCKETS) return NULL;
    if (pass < 0 || pass >= GD_PASS_N) return NULL;

    int ncha = 0, nimc = 0, nm2m = 0, nupi = 0;
    const plat_cha_evt_t *ct = cha_tbl(pass, &ncha);
    const plat_imc_evt_t *it = imc_tbl(pass, &nimc);
    const plat_imc_evt_t *mt = m2m_tbl(&nm2m);
    const plat_imc_evt_t *ut = upi_tbl(pass, &nupi);

    /* Reprograms BOTH sockets (plat_cha_program always does) and returns with
     * the shutter CLOSED, which is the state begin() expects. */
    if (plat_cha_program(cha, ct, ncha) < 0) return NULL;

    gd_pmon_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->cha       = cha;
    m->home_sock = home_sock;
    m->pass      = pass;

    /* No iMC box at all is FATAL: without the per-box CAS vector there is no
     * placement evidence, so every row this run could produce would be
     * unfalsifiable. A PARTIAL open is not fatal but is counted. */
    m->imc = plat_imc_open(home_sock, it, nimc);
    if (!m->imc) { free(m); return NULL; }
    m->unavail = plat_imc_unavailable(m->imc);

    /* A missing M2M only costs the memory-side path witness, and the CAS
     * vector still answers the placement question -- so it is survivable, and
     * the caller writes the m2m_* columns EMPTY for the whole run. */
    m->m2m = plat_m2m_open(home_sock, mt, nm2m);
    if (!m->m2m) m->no_m2m = 1;
    else         m->unavail += plat_imc_unavailable(m->m2m);

    /* UPI IS OPTIONAL AND NEVER FATAL, on both counts deliberately. `base`
     * programs no UPI table at all (ut == NULL), and a package whose boxes
     * refuse to open costs only the link witness -- which just three of the
     * eight panels can use anyway. A missing link vector must reach the CSV as
     * an EMPTY field, never as a zero: an fd that never opened reads back 0,
     * and a measured 0 on a UPI link is the conclusion "nothing crossed", which
     * is exactly the claim a path4 row would be making. */
    if (ut && nupi > 0) {
        for (int sk = 0; sk < GD_UPI_SOCKS; sk++) {
            m->upi[sk] = plat_upi_open(sk, ut, nupi);
            if (m->upi[sk]) m->unavail += plat_imc_unavailable(m->upi[sk]);
        }
    }

    return m;
}

void gd_pmon_close(gd_pmon_t *m)
{
    if (!m) return;
    plat_imc_close(m->imc);
    plat_imc_close(m->m2m);
    for (int sk = 0; sk < GD_UPI_SOCKS; sk++) plat_imc_close(m->upi[sk]);
    /* m->cha is the caller's. Closing it here would restore the uncore ratio
     * and unfreeze mid-run. */
    free(m);
}

void gd_pmon_begin(gd_pmon_t *m)
{
    if (!m) return;

    /* Snapshot with the shutter still CLOSED, so the ~1 ms of preads a CHA
     * snapshot costs is not itself inside the window. */
    plat_cha_snap(m->cha, &m->cha_a);
    plat_imc_snap(m->imc, &m->imc_a);
    if (m->m2m) plat_imc_snap(m->m2m, &m->m2m_a);
    else        memset(&m->m2m_a, 0, sizeof(m->m2m_a));
    for (int sk = 0; sk < GD_UPI_SOCKS; sk++) {
        if (m->upi[sk]) plat_imc_snap(m->upi[sk], &m->upi_a[sk]);
        else            memset(&m->upi_a[sk], 0, sizeof(m->upi_a[sk]));
    }

    plat_cha_shutter(m->cha, 0);
    m->t_begin_ns = now_ns();
}

void gd_pmon_end(gd_pmon_t *m)
{
    if (!m) return;

    m->t_end_ns = now_ns();
    plat_cha_shutter(m->cha, 1);

    plat_cha_snap(m->cha, &m->cha_b);
    plat_imc_snap(m->imc, &m->imc_b);
    if (m->m2m) plat_imc_snap(m->m2m, &m->m2m_b);
    else        memset(&m->m2m_b, 0, sizeof(m->m2m_b));
    for (int sk = 0; sk < GD_UPI_SOCKS; sk++) {
        if (m->upi[sk]) plat_imc_snap(m->upi[sk], &m->upi_b[sk]);
        else            memset(&m->upi_b[sk], 0, sizeof(m->upi_b[sk]));
    }

    m->have_window = 1;
}

void gd_pmon_last(const gd_pmon_t *m, gd_win_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!m || !m->have_window) return;

    /* plat_cha_delta() is the ONLY legal place to difference a CHA counter --
     * it is where the 48-bit mask lives (plat_pmon_cha.h). */
    plat_cha_delta_t cd;
    plat_cha_delta(&m->cha_a, &m->cha_b, &cd);
    for (int c = 0; c < PLAT_CHA_MAX; c++)
        for (int s = 0; s < PLAT_CHA_SLOTS; s++)
            out->cha[c][s] = plat_cha_at(&cd, m->home_sock, c, s);
    out->ncha_active = plat_cha_nactive(m->cha, m->home_sock);

    plat_imc_delta_t id;
    plat_imc_delta(&m->imc_a, &m->imc_b, &id);
    out->nimc = id.nbox;
    for (int b = 0; b < id.nbox && b < PLAT_IMC_MAX_BOX; b++) {
        out->imc_box[b] = plat_imc_box_id(m->imc, b);
        for (int e = 0; e < PLAT_IMC_SLOTS; e++) out->imc[b][e] = id.d[b][e];
    }

    if (m->m2m) {
        plat_imc_delta_t md;
        plat_imc_delta(&m->m2m_a, &m->m2m_b, &md);
        out->nm2m = md.nbox;
        for (int b = 0; b < md.nbox && b < PLAT_IMC_MAX_BOX; b++) {
            out->m2m_box[b] = plat_imc_box_id(m->m2m, b);
            for (int e = 0; e < PLAT_IMC_SLOTS; e++)
                out->m2m[b][e] = md.d[b][e];
        }
    }

    for (int sk = 0; sk < GD_UPI_SOCKS; sk++) {
        if (!m->upi[sk]) continue;
        plat_imc_delta_t ud;
        plat_imc_delta(&m->upi_a[sk], &m->upi_b[sk], &ud);
        int nb = ud.nbox;
        if (nb > PLAT_UPI_BOXES) nb = PLAT_UPI_BOXES;
        out->nupi[sk] = nb;
        for (int b = 0; b < nb; b++) {
            out->upi_link[sk][b] = plat_imc_box_id(m->upi[sk], b);
            for (int e = 0; e < PLAT_IMC_SLOTS; e++)
                out->upi[sk][b][e] = ud.d[b][e];
        }
    }

    out->wall_ns = (m->t_end_ns > m->t_begin_ns)
                 ? (m->t_end_ns - m->t_begin_ns) : 0;
}

int gd_pmon_unavailable(const gd_pmon_t *m) { return m ? m->unavail : 0; }
int gd_pmon_no_m2m(const gd_pmon_t *m)      { return m ? m->no_m2m : 1; }

int gd_pmon_nupi(const gd_pmon_t *m, int sock)
{
    if (!m || sock < 0 || sock >= GD_UPI_SOCKS || !m->upi[sock]) return 0;
    const int n = plat_imc_nbox(m->upi[sock]);
    return n > PLAT_UPI_BOXES ? PLAT_UPI_BOXES : n;
}

int gd_pmon_upi_link(const gd_pmon_t *m, int sock, int b)
{
    if (b < 0 || b >= gd_pmon_nupi(m, sock)) return -1;
    return plat_imc_box_id(m->upi[sock], b);
}

/* ---- manifest reporting ------------------------------------------------- */

const char *gd_pmon_evt_name(gd_pass_t p, int dom, int slot)
{
    if (p < 0 || p >= GD_PASS_N || slot < 0) return NULL;

    int n = 0;
    if (dom == 0) {
        const plat_cha_evt_t *t = cha_tbl(p, &n);
        return (slot < n) ? t[slot].name : NULL;
    }
    if (dom == 1) {
        const plat_imc_evt_t *t = imc_tbl(p, &n);
        return (slot < n) ? t[slot].name : NULL;
    }
    if (dom == 2) {
        const plat_imc_evt_t *t = m2m_tbl(&n);
        return (slot < n) ? t[slot].name : NULL;
    }
    if (dom == 3) {
        const plat_imc_evt_t *t = upi_tbl(p, &n);
        /* NULL for `base`, which programs no UPI box at all -- that is the
         * answer, not an error. */
        return (t && slot < n) ? t[slot].name : NULL;
    }
    return NULL;
}

void gd_pmon_dump_events(gd_pass_t p, FILE *f)
{
    if (!f || p < 0 || p >= GD_PASS_N) return;

    int n = 0;
    const plat_cha_evt_t *ct = cha_tbl(p, &n);
    for (int i = 0; i < n; i++)
        /* `ext` is the RAW umask_ext as programmed, i.e. ALREADY shifted into
         * bits [63:32] -- TOR_XTRA_IA prints as 0xc001ff00000000, not
         * 0xc001ff. Printing the pre-shift value would hide exactly the
         * mistake (a forgotten TOR_XTRA_SHIFT) that this line exists to
         * catch. */
        fprintf(f, "cha.%d=%s ev=0x%02x um=0x%02x ext=0x%llx\n",
                i, ct[i].name, (unsigned)ct[i].event, (unsigned)ct[i].umask,
                (unsigned long long)ct[i].umask_ext);

    /* For the perf boxes the stored umask is the COMBINED value
     * `low | (xtra << 8)` (plat_pmon_imc.h), so it is split back into the two
     * halves here to keep one format across all three domains. */
    const plat_imc_evt_t *it = imc_tbl(p, &n);
    for (int i = 0; i < n; i++)
        fprintf(f, "imc.%d=%s ev=0x%02x um=0x%02x ext=0x%x\n",
                i, it[i].name, (unsigned)it[i].event,
                (unsigned)(it[i].umask & 0xffu),
                (unsigned)(it[i].umask >> 8));

    const plat_imc_evt_t *mt = m2m_tbl(&n);
    for (int i = 0; i < n; i++)
        fprintf(f, "m2m.%d=%s ev=0x%02x um=0x%02x ext=0x%x\n",
                i, mt[i].name, (unsigned)mt[i].event,
                (unsigned)(mt[i].umask & 0xffu),
                (unsigned)(mt[i].umask >> 8));

    /* `base` prints no upi.* line at all, which is how the manifest states
     * "this pass carried no link witness" without writing a zero. */
    const plat_imc_evt_t *ut = upi_tbl(p, &n);
    if (ut)
        for (int i = 0; i < n; i++)
            fprintf(f, "upi.%d=%s ev=0x%02x um=0x%02x ext=0x%x\n",
                    i, ut[i].name, (unsigned)ut[i].event,
                    (unsigned)(ut[i].umask & 0xffu),
                    (unsigned)(ut[i].umask >> 8));
}

/* ---- window arithmetic (PURE) ------------------------------------------- */

static int slot_ok(int slot) { return slot >= 0 && slot < PLAT_CHA_SLOTS; }

int64_t gd_win_cha_sum(const gd_win_t *w, int slot)
{
    if (!w || !slot_ok(slot)) return 0;
    int64_t s = 0;
    for (int c = 0; c < PLAT_CHA_MAX; c++) s += w->cha[c][slot];
    return s;
}

int64_t gd_win_cha_at(const gd_win_t *w, int cha, int slot)
{
    if (!w || !slot_ok(slot) || cha < 0 || cha >= PLAT_CHA_MAX) return 0;
    return w->cha[cha][slot];
}

int64_t gd_win_cha_set(const gd_win_t *w, const int *cha, int n, int slot)
{
    if (!w || !cha || n <= 0 || !slot_ok(slot)) return 0;
    int64_t s = 0;
    for (int i = 0; i < n; i++) s += gd_win_cha_at(w, cha[i], slot);
    return s;
}

int64_t gd_win_imc_sum(const gd_win_t *w, int slot)
{
    if (!w || !slot_ok(slot)) return 0;
    int64_t s = 0;
    for (int b = 0; b < w->nimc && b < PLAT_IMC_MAX_BOX; b++)
        s += w->imc[b][slot];
    return s;
}

int64_t gd_win_m2m_sum(const gd_win_t *w, int slot)
{
    if (!w || !slot_ok(slot)) return 0;
    int64_t s = 0;
    for (int b = 0; b < w->nm2m && b < PLAT_IMC_MAX_BOX; b++)
        s += w->m2m[b][slot];
    return s;
}

/* Dense slot of the box labelled @box, or -1. The dense index is meaningless
 * on its own -- it only means a controller together with box[] -- so every
 * cross-window lookup goes through the LABEL, never the index. */
static int find_box(const int *boxes, int n, int box)
{
    if (!boxes || n <= 0) return -1;
    if (n > PLAT_IMC_MAX_BOX) n = PLAT_IMC_MAX_BOX;
    for (int b = 0; b < n; b++) if (boxes[b] == box) return b;
    return -1;
}

int64_t gd_win_imc_box(const gd_win_t *w, int box, int slot, int *ok)
{
    if (ok) *ok = 0;
    if (!w || !slot_ok(slot)) return 0;
    int b = find_box(w->imc_box, w->nimc, box);
    if (b < 0) return 0;
    if (ok) *ok = 1;
    return w->imc[b][slot];
}

int64_t gd_win_upi_at(const gd_win_t *w, int sock, int link, int slot, int *ok)
{
    if (ok) *ok = 0;
    if (!w || !slot_ok(slot)) return 0;
    if (sock < 0 || sock >= GD_UPI_SOCKS) return 0;
    if (link < 0 || link >= w->nupi[sock]) return 0;
    if (ok) *ok = 1;
    return w->upi[sock][link][slot];
}

/**
 * One cell of gd_win_net().
 *
 * baseline = the MEAN of the two solo windows' RAW counts, NOT their mean rate
 * scaled to the loaded window's wall time. That choice is measured, not
 * stylistic, and it is worth the paragraph:
 *
 *   The three windows end on a SAMPLE COUNT, not a duration (plan §3), so the
 *   probe issues exactly the same number of hops in all three -- but a loaded
 *   window is several times LONGER in wall time (measured 2026-08-27 on the
 *   smoke run: 944 ns/hop loaded against 166 ns/hop solo, a factor of 5.7).
 *   The baseline therefore has two parts that scale differently:
 *
 *     the probe's own counters   FIXED per window (same hops)   -> subtract 1x
 *     ambient background         proportional to TIME           -> scale by wall
 *
 *   Scaling the whole baseline multiplies the probe's fixed part by the wall
 *   ratio and over-subtracts it. On the smoke run that showed up directly:
 *   with scaling, the `SS` unpaced cell reported 0.914 read CAS per completed
 *   pressure op; unscaled it reports 1.002. One 64 B cold read is ONE read CAS
 *   on its box -- imc_pa_mapping measured that at a median 0.998/op over 2032
 *   cells -- so the scaled form was biased low by exactly the probe's fixed
 *   contribution, and the effect landed hardest on the placements where the
 *   pressure is slowest, i.e. the ones the whole experiment is about.
 *
 *   The cost of the unscaled form is the other way round: the AMBIENT part is
 *   now under-subtracted, by (wall_loaded - wall_solo) x ambient_rate. That
 *   term is what G_IDLE bounds -- and the parked rung measures it directly,
 *   since there the loaded window IS a solo window and the net is pure
 *   residual (measured: -1946 .. +591 read CAS against signals of 10^5).
 *
 * A missing bracket is dropped from the mean rather than averaged in as a
 * zero: halving a real baseline because one window degenerated would bias
 * `net` upward, which is the direction that manufactures an effect.
 */
static int64_t net_cell(int64_t loaded, uint64_t wl,
                        int oka, int64_t sa, uint64_t wa,
                        int okb, int64_t sb, uint64_t wb)
{
    (void)wl; (void)wa; (void)wb;   /* see the note above: NOT wall-scaled */

    double base = 0.0;
    int    n    = 0;

    if (oka) { base += (double)sa; n++; }
    if (okb) { base += (double)sb; n++; }
    if (n == 0) return loaded;                 /* nothing to subtract */

    base /= (double)n;
    /* Signed on purpose: a negative net means the bracket caught more ambient
     * than the loaded window did. That is information (it is what G_IDLE
     * reads), not something to clamp to 0. */
    return loaded - (int64_t)llround(base);
}

void gd_win_net(const gd_win_t *loaded, const gd_win_t *solo_a,
                const gd_win_t *solo_b, gd_win_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!loaded) return;

    /* The geometry -- which CHAs are active, which boxes exist and what they
     * are labelled -- is the LOADED window's. A net window is that window with
     * its ambient removed, not a fourth topology. */
    out->ncha_active = loaded->ncha_active;
    out->nimc        = loaded->nimc;
    out->nm2m        = loaded->nm2m;
    out->wall_ns     = loaded->wall_ns;
    memcpy(out->imc_box, loaded->imc_box, sizeof(out->imc_box));
    memcpy(out->m2m_box, loaded->m2m_box, sizeof(out->m2m_box));

    const uint64_t wl = loaded->wall_ns;
    const uint64_t wa = solo_a ? solo_a->wall_ns : 0;
    const uint64_t wb = solo_b ? solo_b->wall_ns : 0;

    for (int c = 0; c < PLAT_CHA_MAX; c++)
        for (int s = 0; s < PLAT_CHA_SLOTS; s++)
            out->cha[c][s] = net_cell(
                loaded->cha[c][s], wl,
                solo_a != NULL, solo_a ? solo_a->cha[c][s] : 0, wa,
                solo_b != NULL, solo_b ? solo_b->cha[c][s] : 0, wb);

    for (int b = 0; b < out->nimc && b < PLAT_IMC_MAX_BOX; b++) {
        int box = out->imc_box[b];
        int ba  = solo_a ? find_box(solo_a->imc_box, solo_a->nimc, box) : -1;
        int bb  = solo_b ? find_box(solo_b->imc_box, solo_b->nimc, box) : -1;
        for (int s = 0; s < PLAT_IMC_SLOTS; s++)
            out->imc[b][s] = net_cell(
                loaded->imc[b][s], wl,
                ba >= 0, ba >= 0 ? solo_a->imc[ba][s] : 0, wa,
                bb >= 0, bb >= 0 ? solo_b->imc[bb][s] : 0, wb);
    }

    for (int b = 0; b < out->nm2m && b < PLAT_IMC_MAX_BOX; b++) {
        int box = out->m2m_box[b];
        int ba  = solo_a ? find_box(solo_a->m2m_box, solo_a->nm2m, box) : -1;
        int bb  = solo_b ? find_box(solo_b->m2m_box, solo_b->nm2m, box) : -1;
        for (int s = 0; s < PLAT_IMC_SLOTS; s++)
            out->m2m[b][s] = net_cell(
                loaded->m2m[b][s], wl,
                ba >= 0, ba >= 0 ? solo_a->m2m[ba][s] : 0, wa,
                bb >= 0, bb >= 0 ? solo_b->m2m[bb][s] : 0, wb);
    }
}
