/**
 * File: src/experiments/rsf_ws_bwlat/rswb_pmon.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The `rsf_ws_bwlat` CHA event tables. Contract and the counter-0 argument
 *   in rswb_pmon.h. Design spec:
 *   doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md §5.1, §5.2.
 *
 *   PURE: a constant table plus two conversions. No MSR, no fd, no globals.
 *   That is what lets tests/unit/rswb_plan_test.c cross-check every encoding
 *   against plat_msr.h without root.
 *
 *   EVERY ENCODING HERE WAS CROSS-CHECKED AGAINST AN EXISTING GROUP, as ds
 *   §5.2 requires ("event group 与既有 BW_PMON_SFB_Q_IPQ[_TOR]、
 *   BW_PMON_TORQ_REMOTE 编码逐项交叉检查，不得'差不多'重写 umask"):
 *     TOR_INSERTS.IPQ / SNOOPS_SENT.ALL / SF_EVICTION / CLOCKTICKS
 *         <- src/re/re_rsf_probe.c BI_SLOT
 *     TOR_OCCUPANCY.IPQ / TOR_INSERTS.IPQ / TOR_INSERTS.ALL
 *         <- src/bandwidth/bw_pmon.c BW_PMON_SFB_Q_IPQ_TOR
 *     RxC_OCCUPANCY.IPQ / RxC_INSERTS.IPQ / IPQ1_REJECT.ANY
 *         <- src/bandwidth/bw_pmon.c BW_PMON_SFB_Q_IPQ
 *     TOR_OCCUPANCY.RRQ / TOR_INSERTS.RRQ / TOR_INSERTS.WBQ
 *         <- src/bandwidth/bw_pmon.c BW_PMON_TORQ_REMOTE
 *     RRQ0/RRQ1_REJECT, REQ_Q1_RETRY
 *         <- src/bandwidth/bw_pmon.c BW_PMON_SFB_Q_RRQ / SFB_Q_SET1_*
 *
 *   THE NON-IA QUEUES TAKE TOR_XTRA_NOFILT, NOT TOR_XTRA_IA. IPQ, RRQ and
 *   WBQ are not core requests; filtering them by the iA opcode set would
 *   count nothing at all, silently. plat_msr.h also warns that the ext
 *   field's loc/rem NAMES are inverted against their values, which is a
 *   second reason not to "improve" these constants in place.
 */

#include <math.h>
#include <string.h>

#include "platform/plat_msr.h"

#include "rswb_pmon.h"

/* The ext field is a raw [57:32] value that must be shifted by the caller --
 * plat_pmon_cha.h is explicit that it is OR'd in verbatim. */
#define EXT(x) ((uint64_t)(x) << TOR_XTRA_SHIFT)

static const rswb_pmon_pass_t PASS[RSWB_PMON_NPASS] = {
    [RSWB_PMON_PRIMARY] = {
        .name = "primary",
        .why  = "ds 5.1: the back-invalidation consequence pair (S0 IPQ, S1 "
                "SNOOPS_SENT), the local-SF control, and the shutter validator",
        .evt  = {
            /* Read on S0: the snoops the CACHING socket received. */
            [RSWB_PM_IPQ]   = { "TOR_INSERTS.IPQ", CHA_EV_TOR_INSERTS,
                                TOR_UMASK_IPQ, EXT(TOR_XTRA_NOFILT) },
            /* Read on S1: the snoops the HDM HOME sent. */
            [RSWB_PM_SNOOP] = { "SNOOPS_SENT.ALL", CHA_EV_SNOOPS_SENT,
                                SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
            /* Read on BOTH: the LOCAL per-CHA snoop filter. It is the
             * control, not the RSF -- ds §10.1 item 8. */
            [RSWB_PM_SFEV]  = { "SF_EVICTION.ANY", CHA_EV_SF_EVICTION,
                                UM_SF_EVICTION_ANY, 0 },
            /* A zero here means the window never opened, which a leaked
             * global freeze bit would otherwise hide. */
            [RSWB_PM_CLK]   = { "CLOCKTICKS", CHA_EV_CLOCKTICKS, 0x00, 0 },
        },
    },
    [RSWB_PMON_Q_IPQ_TOR] = {
        .name = "q_ipq_tor",
        .why  = "ds 5.2 item 1: S0 IPQ TOR residency, with TOR_INSERTS.ALL as "
                "the closure denominator. TOR_OCCUPANCY is counter-0 only",
        .evt  = {
            [RSWB_QT_OCC] = { "TOR_OCCUPANCY.IPQ", CHA_EV_TOR_OCCUPANCY,
                              TOR_UMASK_IPQ, EXT(TOR_XTRA_NOFILT) },
            [RSWB_QT_INS] = { "TOR_INSERTS.IPQ", CHA_EV_TOR_INSERTS,
                              TOR_UMASK_IPQ, EXT(TOR_XTRA_NOFILT) },
            [RSWB_QT_AUX] = { "TOR_INSERTS.ALL", CHA_EV_TOR_INSERTS,
                              TOR_UMASK_ALL, EXT(TOR_XTRA_NOFILT) },
            [RSWB_QT_CLK] = { "CLOCKTICKS", CHA_EV_CLOCKTICKS, 0x00, 0 },
        },
    },
    [RSWB_PMON_Q_IPQ_RXC] = {
        .name = "q_ipq_rxc",
        .why  = "ds 5.2 item 1: S0 IPQ INGRESS residency plus the reject total. "
                "RxC_OCCUPANCY is counter-0 only, so it cannot share the TOR "
                "pass",
        .evt  = {
            [RSWB_QR_OCC]  = { "RxC_OCCUPANCY.IPQ", CHA_EV_RxC_OCCUPANCY,
                               UM_RXC_OCC_IPQ, 0 },
            [RSWB_QR_INS]  = { "RxC_INSERTS.IPQ", CHA_EV_RxC_INSERTS,
                               UM_RXC_INS_IPQ, 0 },
            /* 0xFF is the "was there a reject at all" total: its bit 0 is
             * ANY0, "any condition the SET-0 counter lists". So one counter
             * covers both sets and slot 3 can carry the validator. */
            [RSWB_QR_REJ] = { "IPQ1_REJECT.ANY", CHA_EV_RxC_IPQ1_REJECT,
                              UM_RXC_REJ1_ANY, 0 },
            [RSWB_QR_CLK] = { "CLOCKTICKS", CHA_EV_CLOCKTICKS, 0x00, 0 },
        },
    },
    [RSWB_PMON_Q_RRQ] = {
        .name = "q_rrq",
        .why  = "ds 5.2 items 2 and 3: S1 RRQ residency (remote reads arriving "
                "at the home) plus TOR_INSERTS.WBQ, the write dirty-return "
                "witness",
        .evt  = {
            [RSWB_QT_OCC] = { "TOR_OCCUPANCY.RRQ", CHA_EV_TOR_OCCUPANCY,
                              TOR_UMASK_RRQ, EXT(TOR_XTRA_NOFILT) },
            [RSWB_QT_INS] = { "TOR_INSERTS.RRQ", CHA_EV_TOR_INSERTS,
                              TOR_UMASK_RRQ, EXT(TOR_XTRA_NOFILT) },
            [RSWB_QT_AUX] = { "TOR_INSERTS.WBQ", CHA_EV_TOR_INSERTS,
                              TOR_UMASK_WBQ, EXT(TOR_XTRA_NOFILT) },
            [RSWB_QT_CLK] = { "CLOCKTICKS", CHA_EV_CLOCKTICKS, 0x00, 0 },
        },
    },
    [RSWB_PMON_Q_REJECT] = {
        .name = "q_reject",
        .why  = "ds 5.2 item 4: the queue reject/retry ANY counters. A "
                "reason-bit refine pass is opened ONLY when one of these is "
                "non-zero",
        .evt  = {
            [RSWB_QJ_RRQ1]  = { "RRQ1_REJECT.ANY", CHA_EV_RxC_RRQ1_REJECT,
                                UM_RXC_REJ1_ANY, 0 },
            [RSWB_QJ_RRQ0]  = { "RRQ0_REJECT.ANY", CHA_EV_RxC_RRQ0_REJECT,
                                UM_RXC_RETRY0_ANY, 0 },
            /* REQ_Q1 is the union queue: "REQUESTQ includes IRQ, PRQ, IPQ,
             * RRQ, WBQ (everything except ISMQ)" -- Table 2-115's own
             * definition. One event covers every ingress class. */
            [RSWB_QJ_REQQ1] = { "REQ_Q1_RETRY.ANY", CHA_EV_RxC_REQ_Q1_RETRY,
                                UM_RXC_REJ1_ANY, 0 },
            [RSWB_QJ_CLK]   = { "CLOCKTICKS", CHA_EV_CLOCKTICKS, 0x00, 0 },
        },
    },
};

const rswb_pmon_pass_t *rswb_pmon_pass(int id)
{
    return (id >= 0 && id < RSWB_PMON_NPASS) ? &PASS[id] : NULL;
}

int rswb_pmon_pass_parse(const char *s)
{
    if (!s || !*s) return -1;
    for (int i = 0; i < RSWB_PMON_NPASS; i++)
        if (!strcmp(s, PASS[i].name)) return i;
    return -1;
}

double rswb_residency_ns(int64_t occ, int64_t ins, double uncore_hz)
{
    /* A negative delta means plat_cha_delta() clamped a glitched read-back,
     * so the window has no usable occupancy. Report NOTHING rather than a
     * number the caller cannot tell from a measurement. */
    if (occ < 0 || ins <= 0) return NAN;
    if (!isfinite(uncore_hz) || uncore_hz <= 0.0) return NAN;
    return ((double)occ / (double)ins) / uncore_hz * 1e9;
}

double rswb_uncore_hz(uint64_t ratio)
{
    return ratio ? (double)ratio * 1e8 : 0.0;   /* the raw 100 MHz multiplier */
}
