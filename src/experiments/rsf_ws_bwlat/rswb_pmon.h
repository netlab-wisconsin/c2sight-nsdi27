/**
 * File: src/experiments/rsf_ws_bwlat/rswb_pmon.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md §5.1, §5.2.
 *   Execution plan: doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md Task 5.
 *
 *   THIS FILE DEFINES EVENT GROUPS AND NOTHING ELSE. ds §5.2 is explicit:
 *   "实验可以定义自己的 plat_cha_evt_t table，但禁止复制 PMON
 *   program/snap/delta machinery；必须走 plat_pmon_cha window API." So there
 *   is no MSR fd here, no g_cha_active map, no snap(), no delta_set(). The
 *   probe calls plat_cha_program()/shutter()/snap()/delta() with the tables
 *   below. Nine hand-copied CHA blocks already cost this project one silent
 *   bug (eight of them missing the 48-bit mask); a tenth is not a style
 *   problem.
 *
 *   FIVE PASSES, AND WHY IT IS FIVE RATHER THAN ds §5.2's FOUR.
 *   ds §5.2 item 1 asks for S0's TOR_OCCUPANCY.IPQ / TOR_INSERTS.IPQ *and*
 *   RxC_OCCUPANCY.IPQ / RxC_INSERTS.IPQ. Those cannot share a pass: BOTH
 *   TOR_OCCUPANCY (uncore guide Table 2-76) and RxC_OCCUPANCY (Table 2-109)
 *   are COUNTER-0-ONLY events on this part, and an occupancy event
 *   programmed into slot 1..3 reads a silent zero -- from which a residency
 *   would be computed as a real-looking number. So item 1 becomes two matched
 *   replay passes, `q_ipq_tor` and `q_ipq_rxc`, tied back to one logical cell
 *   by G_PASS_MATCH. Item 2 and item 3 fit in one pass together. Item 4 is
 *   the reject/retry pass. This changes the pass COUNT, not the methodology.
 *
 *   THE PRIMARY PASS IS PROGRAMMED ON BOTH SOCKETS AND READ ASYMMETRICALLY.
 *   plat_cha_program() writes every CHA of every open socket, so all four
 *   slots exist on both. The BACK-INVALIDATION WITNESS is a pair read from
 *   two different sockets: TOR_INSERTS.IPQ from S0 (snoops the caching socket
 *   RECEIVED) and SNOOPS_SENT.ALL from S1 (snoops the HDM home SENT).
 *   SF_EVICTION is read on both and is the LOCAL-SF control -- it is not the
 *   RSF and must never be reported as one.
 *
 *   These encodings are byte-for-byte the ones src/re/re_rsf_probe.c's
 *   BI_SLOT validated, which ds §5.1 names as the authority. The unit test
 *   compares them against plat_msr.h's constants rather than trusting this
 *   comment.
 */

#ifndef RSWB_PMON_H
#define RSWB_PMON_H

#include <stdint.h>

#include "platform/plat_pmon_cha.h"

/* One pass fills all four CHA counters. PLAT_CHA_SLOTS is 4 and slot 0 is
 * the only one an occupancy event may use. */
#define RSWB_PMON_NSLOT PLAT_CHA_SLOTS

typedef enum {
    RSWB_PMON_PRIMARY   = 0,   /* ds §5.1 -- A, C and B all run this        */
    RSWB_PMON_Q_IPQ_TOR = 1,   /* ds §5.2 item 1a -- B only                 */
    RSWB_PMON_Q_IPQ_RXC = 2,   /* ds §5.2 item 1b -- B only                 */
    RSWB_PMON_Q_RRQ     = 3,   /* ds §5.2 items 2+3 -- B only               */
    RSWB_PMON_Q_REJECT  = 4,   /* ds §5.2 item 4 -- B only                  */
    RSWB_PMON_NPASS     = 5
} rswb_pmon_id_t;

/* Slot names of the PRIMARY pass. Every other pass names its slots in its
 * own comment; only this one is read from two sockets asymmetrically, so its
 * indices are shared with the probe and the unit test. */
enum { RSWB_PM_IPQ = 0, RSWB_PM_SNOOP = 1, RSWB_PM_SFEV = 2, RSWB_PM_CLK = 3 };

/* Slot names of the queue passes. */
enum { RSWB_QT_OCC = 0, RSWB_QT_INS = 1, RSWB_QT_AUX = 2, RSWB_QT_CLK = 3 };
/* q_ipq_rxc's fourth slot is the CLOCKTICKS validator, NOT a second reject
 * counter. UM_RXC_REJ1_ANY (0xFF) has bit 0 = ANY0 = "any condition the SET-0
 * counter lists" (plat_msr.h), so IPQ1_REJECT.ANY is already the "was there a
 * reject at all" total and IPQ0_REJECT.ANY would be redundant here. Without a
 * validator, a reject count of 0 -- which is the EXPECTED reading -- could not
 * be told apart from a shutter that never opened. Splitting the total into
 * reasons (set 0's IV_NON_UPI is the one credit wall an SF back-invalidation
 * can cause) is the refine pass ds §5.2 item 4 opens only when the total is
 * non-zero. */
enum { RSWB_QR_OCC = 0, RSWB_QR_INS = 1, RSWB_QR_REJ = 2, RSWB_QR_CLK = 3 };
enum { RSWB_QJ_RRQ1 = 0, RSWB_QJ_RRQ0 = 1, RSWB_QJ_REQQ1 = 2, RSWB_QJ_CLK = 3 };

typedef struct {
    const char      *name;      /* the CSV/manifest `pass_id`               */
    const char      *why;       /* one line, for report.txt                 */
    plat_cha_evt_t   evt[RSWB_PMON_NSLOT];
} rswb_pmon_pass_t;

/* The pass table. NULL for an out-of-range id. PURE. */
const rswb_pmon_pass_t *rswb_pmon_pass(int id);
/* Parse a pass name ("primary", "q_ipq_tor", ...). Returns the id or -1. */
int rswb_pmon_pass_parse(const char *s);

/**
 * rswb_residency_ns - uncore-cycle occupancy per insert, in nanoseconds.
 *
 * @occ:        TOR_OCCUPANCY / RxC_OCCUPANCY delta, in uncore cycles.
 * @ins:        the matching INSERTS delta.
 * @uncore_hz:  the RECORDED uncore frequency, from the pin ratio -- never a
 *              constant. Uncore DVFS otherwise modulates every figure whose
 *              unit is uncore cycles.
 *
 * Returns NAN when the denominator is zero, when the frequency is unknown, or
 * when either delta came back negative (which means plat_cha_delta() clamped
 * a glitched read). ds §5.2 asks for BOTH the raw cycles/insert and the ns,
 * so the caller keeps @occ and @ins in the CSV beside this value. PURE.
 */
double rswb_residency_ns(int64_t occ, int64_t ins, double uncore_hz);

/* The uncore frequency a raw 100 MHz multiplier stands for, in Hz. 0 for a
 * ratio of 0 (meaning "this part's current max", which the caller must read
 * back rather than assume). PURE. */
double rswb_uncore_hz(uint64_t ratio);

#endif /* RSWB_PMON_H */
