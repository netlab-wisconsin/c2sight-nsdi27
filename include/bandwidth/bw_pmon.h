/**
 * File: include/bandwidth/bw_pmon.h
 * Author: Peichen Guo
 * Description:
 *   PMON evidence collection for the bandwidth harness.
 *
 *   Methodology (matches the repo's established PMON practice): a counter
 *   total taken across a busy window is meaningless on its own, because the
 *   machine has ambient coherence traffic. Every group therefore runs a WORK
 *   window (the measured stream) and an IDLE window of the same shape and
 *   duration with the buffer still allocated, and reports NET = WORK - IDLE.
 *   Per-op figures are net / completed_ops.
 *
 *   Only 4 CHA counters exist per box, so the events are split into groups
 *   and one group is programmed per invocation; the sweeper reruns plateau
 *   points once per group.
 */
#ifndef __BW_PMON_H__
#define __BW_PMON_H__

#include <stdint.h>
#include "cha_mon.h"

typedef enum {
    BW_PMON_NONE  = -1,
    BW_PMON_FLOW  = 0,   /* TOR_INSERTS.IA / IA_MISS, SNOOPS_SENT, DIR_LOOKUP */
    BW_PMON_OCC   = 1,   /* TOR occupancy + LLC/SF lookup                     */
    BW_PMON_SNOOP = 2,   /* SNOOP_RESP.LND, SNOOPS_SENT, OSB, HITME           */
    BW_PMON_SRC   = 3,   /* WHERE the data came from: SF_E, SF_S, LLC_M, LND  */
    BW_PMON_SRC_CLEAN = 4, /* the CLEAN half of the same question:
                            * LLC_S, LLC_E, SF_ANY, LND. The `src` group
                            * carries LLC_M only, so a clean-LLC placement
                            * (host_llc / CLDEMOTE) is invisible to it — every
                            * witness reads ~0 and the row looks like DRAM.  */
    BW_PMON_TORQ = 5,      /* IA vs IO TOR residency pairs: the queueing witness
                            * (doc/closed_issues/host_device_queueing_effect_plan.md
                            * §3.1). TOR_OCCUPANCY.IA / TOR_INSERTS.IA is the
                            * host request residency, the IO twin is the
                            * device's (CXL traffic enters TOR via the IIO PRQ
                            * queue). Both are WORK-IDLE net. */
    BW_PMON_TORQ_REMOTE = 6, /* the remote-path half of the same question
                              * (plan §3.1 optional group): RRQ = remote-socket
                              * reads seen at the HOME CHA (UPI -> home), IPQ =
                              * snoops received, WBQ = remote write-backs.
                              * Only ONE TOR_OCCUPANCY per group is possible
                              * (ctr0-only), so the OCC/IPQ pair the plan
                              * sketched is not encodable in one group; the
                              * RRQ residency pair is the one that matters for
                              * the host-remote-read stream. */
    BW_PMON_TOR_DRD = 7,   /* the DEMAND-CLASS residency pair (bw-lat
                            * decomposition): TOR_OCCUPANCY/INSERTS.IA_MISS_DRD
                            * is the same Little's-law figure as the `occ`
                            * group but filtered to demand data reads that
                            * missed the LLC — the victim chase's own class.
                            * The aggregate-IA pair mixes >99% pressure
                            * traffic (prefetch-heavy) and at mid load its
                            * residency EXCEEDS the victim p50; this pair is
                            * the fix. IA_DRD (hit+miss) and plain IA ride
                            * along as denominators/cross-checks. */
    BW_PMON_INGRESS = 8,   /* the PRE-TOR queue (bw-lat decomposition):
                            * RxC_OCCUPANCY/INSERTS.IRQ is the CHA ingress
                            * queue residency — core requests that arrived at
                            * the CHA but have NOT yet allocated a TOR entry.
                            * This window is OUTSIDE the TOR window, so it is
                            * the first measurable slice of the "hidden"
                            * (outside-TOR) latency. IRQ_REJ counts inserts
                            * that bounced (TOR full / no credit); TOR_INSERTS
                            * .IA rides along so ingress inserts can be
                            * cross-checked against TOR inserts. */
    BW_PMON_PRQ = 9,       /* THE DEVICE-SIDE TWIN of `ingress` (device bw-lat
                            * decomposition). The host request path enters the
                            * CHA through IRQ; the CXL.cache D2H path enters
                            * through PRQ, and the uncore guide gives PRQ an
                            * INSERTS umask (0x10) and a rejected-inserts twin
                            * (PRQ_REJ, 0x20) but NO occupancy umask at all —
                            * RxC_OCCUPANCY (Table 2-109) lists only IPQ, RRQ
                            * and WBQ. So the device ingress QUEUE RESIDENCY is
                            * not measurable on SPR and this group does not
                            * pretend otherwise: it pairs the device TOR
                            * residency (slots 0/1) with the reject COUNT
                            * (slots 2/3), which is the decidable half. */
    BW_PMON_TORQ_CXL = 10, /* The device TOR residency pair again, filtered to
                            * CXL memory accesses, PLUS its own unfiltered
                            * control in the same window. The filter bit is
                            * undocumented (plat_msr.h TOR_XTRA_CXL_MEM_ACC),
                            * so the control is not optional — it is what turns
                            * the group into an A/B that decides what the bit
                            * means before any number from it is quoted. */
    BW_PMON_PRQ_OCC = 11,  /* The device TOR residency with the umask the
                            * manual actually lists for it: TOR_OCCUPANCY
                            * .PRQ_NON_IOSF (Table 2-125 sheet 7, umask 0x20,
                            * xtra 0xC001FF) over TOR_INSERTS.PRQ_NON_IOSF.
                            * Added 2026-08-21 (admission-split ds s12) after
                            * the IO umask (PRQ-IOSF = PCIe only) had read ~0
                            * for CXL.cache traffic; whether THIS umask counts
                            * in silicon is what the group decides. Slots 2/3:
                            * TOR_INSERTS.ALL for the device's share of all
                            * inserts, and the PRQ reject count. */
    BW_PMON_ALL_OCC = 12,  /* The un-masked reference: TOR_OCCUPANCY.ALL over
                            * TOR_INSERTS.ALL = the mean residency of EVERY
                            * request in the window, with the device's and
                            * the cores' insert shares beside it (slots 2/3).
                            * If the device owns >90 % of the inserts and the
                            * mean is hundreds of ns, device requests cannot
                            * be sitting microseconds in the TOR (ds s12.4). */
    /* ---- ldir_sf_busy's four passes (ds 2026-08-21-ldir-sf-busy §5.2) ----
     * TEN groups, not four, because three of the passes need a per-INGRESS-
     * QUEUE flavour: the queue-agnostic reject events (RxC_REQ_Q0/Q1_RETRY,
     * 0x2A/0x2B) read ZERO on this part against a 780 M reject reference, so
     * the reasons have to be read from the queue the requests actually arrive
     * on -- IRQ for a core of this socket, PRQ for the CXL device, RRQ for
     * anything that came over UPI.  bw_pmon_sfb_pass() maps a group back to
     * its pass number and bw_pmon_sfb_is_ingress() picks the pass-1 family,
     * so a caller never has to know the numbering. */
    BW_PMON_TORQ_WBQ = 105, /* THE WRITE-SIDE TWIN of `torq_remote`
                            * (work order 2026-09-02 E8).  A remote WRITE
                            * arrives at the home CHA on the WBQ ingress
                            * queue, not the RRQ: measured 2026-09-02, a far
                            * full-line NT store stream puts 1.003 WBQ inserts
                            * per op at the home and 0.000 on the near path.
                            * `torq_remote` spends its one occupancy slot
                            * (ctr0-only) on RRQ, so it can count those inserts
                            * and cannot time them.  This group moves the
                            * occupancy to WBQ and keeps RRQ/IPQ as inserts. */
    BW_PMON_SFB_INGRESS_IRQ = 13, /* pass 1: TOR residency + ingress + rejects */
    BW_PMON_SFB_INGRESS_PRQ = 14,
    BW_PMON_SFB_INGRESS_RRQ = 15,
    BW_PMON_SFB_REASON_IRQ  = 16, /* pass 2: the STRUCTURAL reject reasons     */
    BW_PMON_SFB_REASON_PRQ  = 17,
    BW_PMON_SFB_REASON_RRQ  = 18,
    BW_PMON_SFB_CREDIT_IRQ  = 19, /* pass 3: the CREDIT reject reasons         */
    BW_PMON_SFB_CREDIT_PRQ  = 20,
    BW_PMON_SFB_CREDIT_RRQ  = 21,
    BW_PMON_SFB_SF_STATE    = 22, /* pass 4: the pressure's self-witness (G9)  */

    /* ---- v2.3's QUEUE CENSUS (ds doc/specs/2026-08-25-ldir-sf-busy-update-
     * ds.zh.md §5, passes 6-35) --------------------------------------------
     *
     * WHY THIRTY MORE GROUPS.  v2's five passes counted ONE ingress queue's
     * inserts/rejects plus a CLASS-AVERAGE TOR residency, and that turned out
     * to be too coarse to answer "which segment" for any of the four open
     * questions: the probe's own share is ~1/1000 of a saturated CHA's traffic
     * (Q-A, Q-C), the mesh between the cores and the CHA had no counter at all
     * (Q-B), and the home side of a device-initiated remote read was never
     * broken past "a TOR entry was held" (Q-D).  Each group below is one
     * four-counter window aimed at one of those segments.
     *
     * READ THE GROUP COMMENT BEFORE THE NUMBERS.  Four of these encodings are
     * UNDOCUMENTED (plat_msr.h: RxC_OCCUPANCY.IRQ / .PRQ, RxC_EXT_STARVED's
     * event code, TOR_OCCUPANCY.RRQ) and one whole family -- the CMS events --
     * has no published counter restriction at all.
     *
     * THREE PLACES THIS SET DEVIATES FROM THE ds, all forced by the manual:
     *  1. pass 11 gets TWO groups, an IRQ flavour and a PRQ flavour, the same
     *     per-queue split passes 1-3 already need.  The ds names one group and
     *     says "the device rows swap in PRQ 0x10".
     *  2. passes 19 and 22 carry ONE occupancy event each, not two.  The ds
     *     offers the fallback itself ("if the ctr0 restriction holds, use
     *     INSERTS"), and the restriction is unknown for CMS while this repo
     *     has already lost a figure to two occupancy events aliasing onto
     *     counter 0 (bw_pmon.c, the TORQ withdrawal note).  Taken.
     *  3. pass 35 is NEW: it is ds §4.7 row 3's slot A/B, which the ds calls
     *     for but gives no pass number.  It cannot be run as "the same event
     *     in slot 0 and slot 1" -- if aliasing is what happens, the two slots
     *     read EQUAL and the A/B says "no restriction" when the truth is the
     *     opposite.  So it pairs each occupancy with its own inserts twin and
     *     is read against passes 17 and 20 of the SAME cell. */
    BW_PMON_SFB_OWN_TOR       = 23, /* pass 6:  tid=probe, the probe's own TOR */
    BW_PMON_SFB_OWN_REJ       = 24, /* pass 7:  tid=probe, was IT rejected     */
    BW_PMON_SFB_OWN_PRESS     = 25, /* pass 8:  tid=one pressure core          */
    BW_PMON_SFB_ISMQ          = 26, /* pass 9:  the RESPONSE queue             */
    BW_PMON_SFB_RETRYQ        = 27, /* pass 10: re-rejects, and REQ_Q re-check */
    BW_PMON_SFB_RXC_OCC_IRQ   = 28, /* pass 11 IRQ flavour  (UNDOCUMENTED)     */
    BW_PMON_SFB_RXC_OCC_PRQ   = 29, /* pass 11 PRQ flavour  (UNDOCUMENTED)     */
    BW_PMON_SFB_TOR_CLASS     = 30, /* pass 12: residency split by class       */
    BW_PMON_SFB_TOR_EVICT     = 31, /* pass 13: the VICTIM's own TOR entry     */
    BW_PMON_SFB_TORQ_REMOTE2  = 32, /* pass 14: TOR_OCCUPANCY.RRQ, formalised  */
    BW_PMON_SFB_SNOOP2        = 33, /* pass 15: the forward leg's shape        */
    BW_PMON_SFB_HA_MISC       = 34, /* pass 16: SF slow path + throttle control*/
    BW_PMON_SFB_CMS_RX_AD     = 35, /* pass 17: requests at the mesh stop      */
    BW_PMON_SFB_CMS_RX_BL     = 36, /* pass 18: data at the mesh stop          */
    BW_PMON_SFB_CMS_RX_IVAK   = 37, /* pass 19: snoop + snoop-response legs    */
    BW_PMON_SFB_CMS_TX_H      = 38, /* pass 20: horizontal egress              */
    BW_PMON_SFB_CMS_TX_V      = 39, /* pass 21: vertical egress                */
    BW_PMON_SFB_CMS_TX_BL     = 40, /* pass 22: data egress                    */
    BW_PMON_SFB_CMS_BOUNCE    = 41, /* pass 23: "the mesh is full"             */
    BW_PMON_SFB_CMS_INUSE     = 42, /* pass 24: ring utilisation, AD/BL        */
    BW_PMON_SFB_CMS_INUSE_IVAK= 43, /* pass 25: ring utilisation, IV/AK        */
    BW_PMON_SFB_CMS_DISTRESS  = 44, /* pass 26: the ACTIVE throttle            */
    BW_PMON_SFB_CMS_CRD       = 45, /* pass 27: transgress credits             */
    BW_PMON_SFB_CMS_ORDER     = 46, /* pass 28: ordering, NACK, misc           */
    BW_PMON_SFB_RRQ_OPC_CUR   = 47, /* pass 29: Q-D -- is the device RdCur     */
    BW_PMON_SFB_RRQ_OPC_DATA  = 48, /* pass 30: Q-D -- is the `c` row RdData   */
    BW_PMON_SFB_RRQ_OPC_MIG   = 49, /* pass 31: Q-D -- the rest, + a re-check  */
    BW_PMON_SFB_HOME_SERVE    = 50, /* pass 32: Q-D -- fwd or writeback        */
    BW_PMON_SFB_HOME_WB       = 51, /* pass 33: Q-D -- the iMC write leg       */
    BW_PMON_SFB_HOME_GO       = 52, /* pass 34: Q-D -- fast GO or slow         */
    BW_PMON_SFB_CMS_SLOT_AB   = 53, /* pass 35: ds §4.7 row 3, the slot A/B    */

    /* ---- v2.4's EGRESS patch (ds doc/specs/2026-08-26-ldir-sf-busy-egress-
     * ds.zh.md §3.2 and §3.1's pass-21 note) -------------------------------
     * The census left both remaining questions at the SAME place -- outside
     * the CHA -- and stopped.  These two groups are what it needs to go one
     * step further:
     *
     *  - pass 36 answers HOW HOME SERVED THE READ, which the census only ever
     *    inferred.  It counts the data-less snoop responses (the census's
     *    pass 15 carries only the data-carrying ones), the reads the CHA
     *    actually issued to the iMC, and which pipeline wrote the directory.
     *    Together those turn "the device's read goes to memory" from a
     *    reading of two zeroes into three positive counts.
     *
     *  - pass 37 says WHICH VERTICAL CMS AGENT a core injects on.  Nothing in
     *    the guide maps a core to an agent, and pass 21 used to program
     *    AD_AG0 alone -- so a saturated tile could have read a flat zero and
     *    been reported as "the core's egress is not the wait".  Pass 21 now
     *    counts BOTH agents (UM_CMS_VERT_AD_ALL) and can no longer be blind;
     *    pass 37 splits the same two events per agent so the identification
     *    is made once, on the record, instead of assumed. */
    BW_PMON_SFB_HOME_PATH     = 54, /* pass 36: how home SERVED the read       */
    BW_PMON_SFB_CMS_TX_V_AG   = 55, /* pass 37: which vertical agent the core is*/

    /* ---- v2.4 patch two (egress ds §13.2): the probe's own wait in CHA X's
     * IRQ, BEFORE its TOR entry exists.  Pass 6 showed the tid'd TOR window
     * does not stretch; pass 11's IRQ occupancy is a class average the
     * holders' RFO stream dominates.  This is pass 11's slot 0 with pass 6's
     * tid, plus the two counts that let the reading check itself. */
    BW_PMON_SFB_OWN_IRQ_OCC   = 56, /* pass 38: tid=probe, its wait IN THE IRQ */

    /* ---- v2.5 ATTRIBUTION (attribution ds 2026-08-26 §3.2) -------------
     * Q-D's counters mix TWO transactions per op: the holder's RFO (local,
     * IRQ) and the requester's read (remote, RRQ).  Pass 36 read
     * SNOOPS_SENT.LOCAL ~ 1 and RSPI|RSPS ~ 1 as "home snooped the holder";
     * the guide defines SNOOPS_SENT.LOCAL as the snoops sent FOR A LOCAL
     * REQUEST, which is the holder's RFO, not the device's read.  These four
     * split the lumped readings so the `nc` row -- where RdCur leaves no
     * coherent copy for an RFO to invalidate -- can decide the attribution.
     * Slot 0 of all four is TOR_OCCUPANCY.RRQ: the residency and the counts
     * that must explain it belong in ONE window (v2.3 §12.8). */
    BW_PMON_SFB_RESP_A        = 57, /* pass 39: RspFwd / RspCnflct / RspI     */
    BW_PMON_SFB_RESP_B        = 58, /* pass 40: RspS + is LOCAL a broadcast?  */
    BW_PMON_SFB_OSB           = 59, /* pass 41: was the snoop an OSB bcast    */
    BW_PMON_SFB_HITME         = 60, /* pass 42: the HitMe allocation rule     */

    /* ---- v2.5 QUEUE CENSUS (doc/specs/2026-08-26-sfb-queue-census-plan.zh.md
     * §4).  One group = one queue x one kind of counter, queue-agnostic like
     * the v2.3 census, and every one a 32-tile census pass.
     *
     * THE PASS NUMBERS ARE THE PLAN'S PLUS THREE.  That sheet was written for
     * 40..84, but the attribution ds took 39..42 first (it runs first), so
     * every Q pass moves by exactly +3: 43..87, with the plan's deliberate
     * hole at 47 landing on 50 (pass 14 IS the RRQ TOR group).  One rule, one
     * offset -- do not renumber individual groups.
     *
     * Tier 1: the totals, one queue each. */
    BW_PMON_SFB_Q_IRQ             =  61, /* pass 43: sfb_q_irq */
    BW_PMON_SFB_Q_IRQ_TOR         =  62, /* pass 44: sfb_q_irq_tor */
    BW_PMON_SFB_Q_PRQ             =  63, /* pass 45: sfb_q_prq */
    BW_PMON_SFB_Q_PRQ_TOR         =  64, /* pass 46: sfb_q_prq_tor */
    BW_PMON_SFB_Q_IPQ             =  65, /* pass 47: sfb_q_ipq */
    BW_PMON_SFB_Q_IPQ_TOR         =  66, /* pass 48: sfb_q_ipq_tor */
    BW_PMON_SFB_Q_RRQ             =  67, /* pass 49: sfb_q_rrq */
    BW_PMON_SFB_Q_WBQ             =  68, /* pass 51: sfb_q_wbq */
    BW_PMON_SFB_Q_WBQ_TOR         =  69, /* pass 52: sfb_q_wbq_tor */
    BW_PMON_SFB_Q_TOR_ALL         =  70, /* pass 53: sfb_q_tor_all */
    BW_PMON_SFB_Q_SF_STATE        =  71, /* pass 54: sfb_q_sf_state */
    /* Tier 2: the eight reason bits of each reject / retry event, four to a
     * group -- a carries bits 0-3, b carries bits 4-7.  Only run for a queue
     * whose tier-1 ANY (0xFF, the OR of all eight) came back non-zero; a zero
     * ANY proves every bit is zero, so skipping it is lossless (plan G-Q5). */
    BW_PMON_SFB_Q_IRQ_REJ1A       =  72, /* pass 55: sfb_q_irq_rej1a */
    BW_PMON_SFB_Q_IRQ_REJ1B       =  73, /* pass 56: sfb_q_irq_rej1b */
    BW_PMON_SFB_Q_IRQ_REJ0A       =  74, /* pass 57: sfb_q_irq_rej0a */
    BW_PMON_SFB_Q_IRQ_REJ0B       =  75, /* pass 58: sfb_q_irq_rej0b */
    BW_PMON_SFB_Q_PRQ_REJ1A       =  76, /* pass 59: sfb_q_prq_rej1a */
    BW_PMON_SFB_Q_PRQ_REJ1B       =  77, /* pass 60: sfb_q_prq_rej1b */
    BW_PMON_SFB_Q_PRQ_REJ0A       =  78, /* pass 61: sfb_q_prq_rej0a */
    BW_PMON_SFB_Q_PRQ_REJ0B       =  79, /* pass 62: sfb_q_prq_rej0b */
    BW_PMON_SFB_Q_IPQ_REJ1A       =  80, /* pass 63: sfb_q_ipq_rej1a */
    BW_PMON_SFB_Q_IPQ_REJ1B       =  81, /* pass 64: sfb_q_ipq_rej1b */
    BW_PMON_SFB_Q_IPQ_REJ0A       =  82, /* pass 65: sfb_q_ipq_rej0a */
    BW_PMON_SFB_Q_IPQ_REJ0B       =  83, /* pass 66: sfb_q_ipq_rej0b */
    BW_PMON_SFB_Q_RRQ_REJ1A       =  84, /* pass 67: sfb_q_rrq_rej1a */
    BW_PMON_SFB_Q_RRQ_REJ1B       =  85, /* pass 68: sfb_q_rrq_rej1b */
    BW_PMON_SFB_Q_RRQ_REJ0A       =  86, /* pass 69: sfb_q_rrq_rej0a */
    BW_PMON_SFB_Q_RRQ_REJ0B       =  87, /* pass 70: sfb_q_rrq_rej0b */
    BW_PMON_SFB_Q_WBQ_REJ1A       =  88, /* pass 71: sfb_q_wbq_rej1a */
    BW_PMON_SFB_Q_WBQ_REJ1B       =  89, /* pass 72: sfb_q_wbq_rej1b */
    BW_PMON_SFB_Q_WBQ_REJ0A       =  90, /* pass 73: sfb_q_wbq_rej0a */
    BW_PMON_SFB_Q_WBQ_REJ0B       =  91, /* pass 74: sfb_q_wbq_rej0b */
    BW_PMON_SFB_Q_ISMQ_REJ0A      =  92, /* pass 75: sfb_q_ismq_rej0a */
    BW_PMON_SFB_Q_ISMQ_REJ0B      =  93, /* pass 76: sfb_q_ismq_rej0b */
    BW_PMON_SFB_Q_ISMQ_RETRY0A    =  94, /* pass 77: sfb_q_ismq_retry0a */
    BW_PMON_SFB_Q_ISMQ_RETRY0B    =  95, /* pass 78: sfb_q_ismq_retry0b */
    BW_PMON_SFB_Q_ISMQ_SET1       =  96, /* pass 79: sfb_q_ismq_set1 */
    BW_PMON_SFB_Q_REQQ_RETRY0A    =  97, /* pass 80: sfb_q_reqq_retry0a */
    BW_PMON_SFB_Q_REQQ_RETRY0B    =  98, /* pass 81: sfb_q_reqq_retry0b */
    BW_PMON_SFB_Q_REQQ_RETRY1A    =  99, /* pass 82: sfb_q_reqq_retry1a */
    BW_PMON_SFB_Q_REQQ_RETRY1B    = 100, /* pass 83: sfb_q_reqq_retry1b */
    BW_PMON_SFB_Q_OTHER_RETRY0A   = 101, /* pass 84: sfb_q_other_retry0a */
    BW_PMON_SFB_Q_OTHER_RETRY0B   = 102, /* pass 85: sfb_q_other_retry0b */
    BW_PMON_SFB_Q_OTHER_RETRY1A   = 103, /* pass 86: sfb_q_other_retry1a */
    BW_PMON_SFB_Q_OTHER_RETRY1B   = 104, /* pass 87: sfb_q_other_retry1b */
    /* ---- the WRITE self-load SAME-OP pair -----------------------------
     * (ds doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md section 5.1).
     *
     * WHY TWO MORE CLASS WINDOWS AND NOT THE `occ` PAIR.  `occ` times EVERY
     * iA request in the window, and the write self-load runs two different
     * requests per line: the seed's RFO read and the CLFLUSH writeback.
     * Their residencies are not the same number and adding them is not the
     * cost of anything, so the aggregate pair cannot answer "how long does
     * one writeback wait".  These two groups split it: `tor_clflush` is the
     * writeback class -- the SAME IDI opcode the probe itself issues, which
     * is what makes the loaded-cell residency describable as the probe's own
     * request (ds section 0) -- and `tor_rfo` is the seed's read class.
     * REPORT THEM SEPARATELY, NEVER SUMMED: one seed and one flush are two
     * TOR entries, not two halves of one (ds section 6.8). */
    BW_PMON_TOR_CLFLUSH = 106, /* TOR_OCCUPANCY/INSERTS.IA + TOR_XTRA_IA_CLFLUSH
                                * = the CLFlush (IDI 0x118) class window.  Both
                                * the probe's timed writeback and every pressure
                                * worker's flush land here; slots 2/3 carry the
                                * all-iA insert count and the RFO insert count
                                * as denominators, so one run can check the
                                * opcode-identity gate (G-op) without a second
                                * pass. */
    BW_PMON_TOR_RFO     = 107, /* The seed half: TOR_OCCUPANCY/INSERTS.IA +
                                * TOR_XTRA_IA_MISS_RFO.  A store to a line that
                                * is not in the private cache is an RFO read,
                                * and the write self-load pays exactly one per
                                * flushed line -- the fingerprint of an
                                * ordinary-store kernel and the reason its
                                * media traffic is twice its flush bandwidth
                                * (ds section 10 blind spot 1). */
    BW_PMON_TOR_WBMTOI  = 108, /* The DIAGNOSTIC twin of `tor_clflush`, added
                                * 2026-09-03 when the ds section 11 fallback
                                * decision needed a reason and not just a zero.
                                * CLFLUSHOPT reads 0.0000 CLFlush inserts per
                                * flushed line while its data demonstrably
                                * reaches DRAM, so the request exists under
                                * another IDI opcode; WbMtoI (0x184, the dirty
                                * writeback evict) is the candidate.  Slots 2/3
                                * carry the CLFlush and all-iA insert counts, so
                                * ONE run holds both candidates and their
                                * denominator and the answer needs no join. */
    /* ---- the HOST SELF-LOAD THREAD LADDER ------------------------------
     * (ds doc/specs/2026-09-03-host-selfload-threads-ds.zh.md section 4.2.)
     *
     * The thread ladder pins every probe line on ONE CHA X, so X's counters
     * minus a matched no-probe window are the probe's OWN residency at every
     * rung -- not only at the parked one.  Three groups is what that costs:
     * one class window for the NT kernel, which had none, and two tid-filtered
     * groups that answer the same question by a SECOND, independent algorithm
     * so the two can check each other (ds section 6 item 4). */
    BW_PMON_TOR_WCILF   = 109, /* TOR_OCCUPANCY/INSERTS.IA + TOR_XTRA_IA_WCILF
                                * = the full-line streaming-store class (IDI
                                * 0x10C, WCiLF).  The `nt` kernel's opcode, and
                                * the third member of the class-window family
                                * beside `tor_drd` (rd) and `tor_clflush` (wb):
                                * ONE class per kernel, so the loaded-cell
                                * residency describes the request the probe
                                * actually issues.  Slots 2/3 are the same two
                                * denominators tor_clflush carries -- all-iA
                                * and MISS_RFO -- so G-op and "the NT stream
                                * really did not read" come out of one run. */
    /* MEASURED 2026-09-03, BEFORE YOU USE SLOT 0: on this part FILTER0.tid
     * gates TOR_INSERTS and does NOT gate TOR_OCCUPANCY.  From one control
     * register with tid_en set, at 31 pressure threads: inserts came back at
     * 0.00044 of the socket (the filter works) and occupancy at 0.38 of it
     * (38 % of a 32-core socket is not one core).  So this group counts one
     * core's REQUESTS and times NOBODY's.  Slot 0 is kept because the ratio
     * between it and the unfiltered pair is the evidence for that sentence,
     * and because an unexplained absence invites someone to re-add it.
     * Same family as the "WITHDRAWN 2026-08-21" note plat_msr.h carries
     * against TOR_OCCUPANCY.IO. */
    BW_PMON_TOR_OWN     = 110, /* TOR_OCCUPANCY/INSERTS.IA under FILTER0.tid =
                                * the PROBE core (pass 6's shape, but all-iA
                                * rather than HIT_DRD: this probe's kernels are
                                * a read, a flush and a streaming store, and
                                * only the aggregate class covers all three).
                                * FILTER0 IS PER BOX, so slots 2/3 are filtered
                                * too -- there is no "unfiltered denominator"
                                * to be had in a tid'd run, and this group does
                                * not pretend to one.  Slot 2 repeats the
                                * insert event so a mis-programmed slot shows
                                * as two counters that must be equal and are
                                * not; slot 3 carries the DRd class so a read
                                * run still sees its own opcode inside the
                                * tid'd window.  THE TID IS THE
                                * SECOND ALGORITHM for the probe's own window;
                                * the first is the X-minus-control difference,
                                * and ds section 6 item 4 says they must agree
                                * within 10 % at every rung. */
    BW_PMON_IRQ_OWN     = 111, /* RxC_OCCUPANCY/INSERTS.IRQ under the same tid
                                * (pass 38's shape): the probe's own wait in
                                * the PRE-TOR ingress queue.  core_ns = p50 -
                                * own_ing_res - own_res needs both halves from
                                * the same requester, and the class-average
                                * ingress pair cannot supply either.  Slots 2/3
                                * are the probe's own IRQ REJECTS and its own
                                * TOR inserts -- also tid'd, because FILTER0 is
                                * per box.  The reject count matters: a bounced
                                * request spends that time with no ingress
                                * entry, so a large one means the occupancy
                                * UNDER-reports the wait. */
    /* ---- the QUEUE-CHAIN CENSUS -----------------------------------------
     * (ds doc/specs/2026-09-04-selfload-queue-chain-ds.zh.md section 5.1
     * row 4.)  The census walks every queue between the probe core and the
     * iMC that has an occupancy + inserts PAIR, and sums their residencies.
     * The mesh egress already had that pair for the REQUEST ring: the AD
     * half is `sfb_cms_tx_h` / `sfb_cms_tx_v` (passes 20/21).  The DATA ring
     * had none -- `sfb_cms_tx_bl` (pass 22) mixes a HORZ occupancy with a
     * VERT inserts, so its two slots are not a pair and no residency can be
     * formed from it.  A streaming store's 64 B travel on BL, so on the `nt`
     * kernel the source tile's egress wait is exactly the segment pass 22
     * cannot supply.  These two groups are the missing pairs, one per
     * direction, in the same shape as passes 20 and 21.
     *
     * They are CMS events programmed in the CHA box, so they are censuses
     * (bw_pmon_sfb_is_census) and carry no FILTER0 tid. */
    BW_PMON_CMS_TX_H_BL = 112, /* TxR_HORZ_OCCUPANCY/INSERTS.BL_ALL, the
                                * horizontal data egress.  SLOT 3 USES A
                                * DIFFERENT UMASK ON PURPOSE, the same trap
                                * pass 20 carries: TxR_HORZ_STARVED (0xA5,
                                * Table 2-50 p68) re-maps its low bits, so
                                * BL_ALL is 0x04 there and not 0x44
                                * (UM_CMS_STARVED_BL_ALL). */
    BW_PMON_CMS_TX_V_BL = 113, /* TxR_VERT_OCCUPANCY0/INSERTS0.BL_ALL, the
                                * vertical data egress.  BOTH AGENTS (0x44 =
                                * BL_AG0 | BL_AG1 in the *0 bit layout,
                                * UM_CMS_VERT_BL_ALL) for the reason pass 21
                                * states: the guide publishes no map from a
                                * core to one of a stop's two agents, so one
                                * agent alone can read a flat zero for the
                                * very tile the pass was aimed at.  The VERT
                                * STARVED event does NOT re-map its low bits
                                * (plat_msr.h), so slot 3 keeps 0x44. */
    /* ---- rsf_bwlat (ds 2026-09-05-rsf-bwlat s5.1) --------------------------
     * rs_ipq: the REQUESTER socket's snoop queue.  A home CHA that inserts an
     * RSF entry into a full RSF evicts one and back-invalidates the remote
     * copy; the remote socket sees that as a TOR_INSERTS.IPQ.  The sampler
     * programs every group on BOTH sockets, so the socket-0 sum of slot 1 is
     * the witness and the socket-1 sum is the home's own ambient.  Slot 3 is
     * SNOOPS_SENT.ALL, kept because rsf_ws_bwlat measured that it does NOT
     * corroborate IPQ -- recording the asymmetry again is the point. */
    BW_PMON_RS_IPQ = 114,
    /* tor_cxl_ia: the A/B plat_msr.h asks for on TOR_XTRA_CXL_MEM_ACC -- the
     * same IA inserts with and without xtra bit 28, in one window, beside
     * their IA_MISS_DRD class.  Whether the bit is a target filter is DECIDED
     * by phase 0's HDM-vs-DRAM pair, never assumed (ds s5.4). */
    BW_PMON_TOR_CXL_IA = 115,
    /* ntw_nail (ds 2026-09-05 s5): the home CHA's directory traffic per op --
     * DIR_LOOKUP.SNP / NO_SNP (a lookup that did / did not need a snoop) and
     * DIR_UPDATE.HA / TOR.  Read at CHA X and at the home CHA X like every
     * other group; slot 0 is NOT an occupancy, so the residency the probe
     * derives from slots 0/1 is meaningless for this group. */
    BW_PMON_DIR = 116,
    /* ---- llc_counter_smoke (ds 2026-09-11-llc-counter-smoke s5.2) ---------
     * Twelve LLC-side census groups.  Each is run once on every load row of
     * the smoke, which returns a verdict per slot (alive / dead /
     * ambient_only / unexplained) BEFORE any breakdown pass uses the counter
     * (ds 2026-09-11-llc-breakdown-counters s6).  Plain counts, no
     * occupancy except tor_evict_ab slot 0, no tid, not a census of the CMS.
     * The slot names are the two ds documents' vocabulary; do not rename. */
    BW_PMON_LLC_WR_STATE      = 117, /* LLC_LOOKUP writes x any/I/M/E+S     */
    BW_PMON_LLC_WR_SRC        = 118, /* LLC_LOOKUP writes x source bits     */
    BW_PMON_LLC_REQ_CLASS     = 119, /* LLC_LOOKUP DRd / RFO / flush / CRd  */
    BW_PMON_LLC_MISS_CLASS    = 120, /* LLC_LOOKUP.I x any/DRd/RFO/writes   */
    BW_PMON_LLC_VICTIMS_STATE = 121, /* LLC_VICTIMS M / E / S / ALL         */
    BW_PMON_LLC_VICTIMS_SRC   = 122, /* LLC_VICTIMS IA / IO / LOCAL / REMOTE */
    BW_PMON_WB_PUSH           = 123, /* WB_PUSH_MTOI LLC / MEM + two TOR    */
    BW_PMON_HA_MISC           = 124, /* MISC 0x39                           */
    BW_PMON_MISC2_LLC         = 125, /* MISC2 0x6A                          */
    BW_PMON_TOR_EVICT_AB      = 126, /* TOR EVICT, xtra NOFILT vs 0 (A/B)   */
    BW_PMON_TOR_VICTIM_OPC    = 127, /* TOR ISMQ opcodes Victim / LLCVictim */
    BW_PMON_HITME_WB          = 128, /* HITME_LOOKUP / HITME_HIT write side */
    BW_PMON_NGROUPS = 129,
} bw_pmon_group_t;

/* Which CORE, if any, a group's FILTER0 tid must be aimed at. bw_pmon cannot
 * resolve a cpu number -- only the experiment knows which core is the probe
 * and which are the pressure -- so the group carries the ROLE and the caller
 * turns it into a tid with plat_cpu_core_id() + CHA_FILTER0_TID(). */
typedef enum {
    BW_PMON_TID_NONE  = 0,   /* class average: FILTER0 written 0, tid_en clear */
    BW_PMON_TID_PROBE = 1,
    BW_PMON_TID_PRESS = 2,
} bw_pmon_tid_role_t;

bw_pmon_tid_role_t bw_pmon_sfb_tid_role(bw_pmon_group_t g);

/* 1 when @g's readings must be kept for EVERY CHA rather than only for X and
 * Y. The CMS groups are programmed in the CHA box but describe that box's MESH
 * STOP, so their answer ("does this socket throttle at all, and where") only
 * exists as a 32-tile picture (ds §2, "census pass"). */
int bw_pmon_sfb_is_census(bw_pmon_group_t g);

/* 1 when @g may ONLY be programmed on the HOME side of a cross-socket row.
 * The Q-D groups filter the TOR by an RRQ opcode, and an opcode filter does
 * not match a PRQ entry -- worse, on counter 3 it fakes a hit
 * (project_tor_inserts_prq_non_iosf). So a requester-side run of one of these
 * would return a plausible, wrong number. The probe refuses instead. */
int bw_pmon_sfb_is_home_only(bw_pmon_group_t g);

/* 1 when @g programs an encoding the uncore guide does not document, so its
 * read-back belongs in the manifest's `undoc_umask_ab` field and in no summary
 * until the A/B of ds §4.7 passes. */
int bw_pmon_sfb_is_undoc(bw_pmon_group_t g);

/* 4 events per group, indexed [group][slot]. */
extern const cha_mon_evt_t BW_PMON_GROUPS[BW_PMON_NGROUPS][CHA_MON_MAX_EVENTS];
extern const char *const   BW_PMON_GROUP_NAMES[BW_PMON_NGROUPS];

/* Which of ldir_sf_busy's passes @g belongs to (1..4, 6..48 and 51..87), or 0 when @g
 * is not one of that experiment's groups.  Pass 5 has no group of its own -- it
 * REUSES pass 1's ingress group aimed at the other queue, which is why it does
 * not appear here (ds §5.2).  The map is INJECTIVE apart from pass 11, whose
 * two flavours both return 11; the unit test pins that. */
int bw_pmon_sfb_pass(bw_pmon_group_t g);
/* 1 when @g is one of the three pass-1 ingress flavours.  The pass-1 groups
 * are the only ones whose slot MEANINGS differ between flavours (the RRQ one
 * has no TOR occupancy and puts RxC_OCCUPANCY in slot 0), so a reader of their
 * slots must know it is holding one. */
int bw_pmon_sfb_is_ingress(bw_pmon_group_t g);

/* Per-slot event names, so a caller can log the four RAW net values of
 * whichever group ran. The fixed CSV column set can only name six figures;
 * every group carries slots that map to none of them (TOR_INSERTS.IA_MISS,
 * LLC_LOOKUP.LLC_ANY, OSB, HITME, and all of the SRC group's location
 * witnesses). Those are exactly the counters the replan's witness rule needs,
 * so they must not be dropped — they go into the notes field verbatim. */
const char *bw_pmon_slot_name(int group, int slot);

/* Named CSV slots the harness fills from whichever group ran. A value of
 * -1.0 means "this group does not carry that counter". */
typedef struct {
    double tor_inserts;
    double tor_occupancy;
    double sf_lookup;
    double dir_lookup;
    double snoops_sent;
    double snoop_resp_lnd;
    int    group;
    int    valid;
} bw_pmon_res_t;

/* Map a WORK-minus-IDLE net snapshot onto the CSV slots for @group.
 * @net is indexed [socket][event]; @nsock is 1 or 2. Values are summed over
 * sockets (the sweeper records per-socket detail in the raw log). */
void bw_pmon_map(int group, const double net[CHA_MON_MAX_SOCKETS][CHA_MON_MAX_EVENTS],
                 int nsock, bw_pmon_res_t *out);

/* ---- iMC CAS counters ---------------------------------------------------- */
/* True memory-controller CAS counts (the CHA 0x59 proxy is dead on SPR).
 * Programming lifted from src/lat_breakdown/imc_cas_corner.c. */

typedef struct bw_imc bw_imc_t;

typedef struct {
    uint64_t cas_read;
    uint64_t cas_write;
    int      nchannels;
} bw_imc_res_t;

/* Open every iMC channel on @socket. Returns NULL if the MMIO/PMON path is
 * unavailable (harness then reports empty CAS columns rather than failing). */
bw_imc_t *bw_imc_open(int socket);
int       bw_imc_read(bw_imc_t *m, bw_imc_res_t *out);  /* cumulative */
void      bw_imc_close(bw_imc_t *m);
/* Worst time_running/time_enabled of the last bw_imc_read(): 1.0 = the counts
 * are exact, below 1.0 = another handle shares these boxes, the kernel rotated
 * and the counts were scaled back up (estimates). See plat_pmon_imc.h. */
double    bw_imc_mux_frac(const bw_imc_t *m);

/* ---- iMC RPQ/WPQ queue counters ------------------------------------------ */
/* The memory-controller pending queues (host_device_queueing plan section
 * 3.2): RPQ = read pending queue, WPQ = write pending queue.  Occupancy is
 * entry-cycles (sum per cycle of valid entries), inserts are allocations, so
 * occ/ins is the mean queue residency in iMC-clock cycles - Little's law, the
 * iMC twin of the TOR figure.
 *
 * Four events fill the box's four general counters exactly, so nothing is
 * multiplexed:
 *   RPQ_INSERTS        event 0x10, umask 0x03 (PCH0|PCH1, Table 2-164)
 *   RPQ_OCCUPANCY_PCH0 event 0x80                      (Table 2-134 sheet 2)
 *   RPQ_OCCUPANCY_PCH1 event 0x81
 *   WPQ_INSERTS        event 0x20, umask 0x03 (PCH0|PCH1, Table 2-178)
 * WPQ OCCUPANCY is deliberately NOT opened: the streams here are read-only,
 * and the box has no fifth counter without kernel multiplexing.
 * Encodings from doc/manuals/uncore_performance_monitor_guide.pdf tables
 * 2-134/2-164/2-178; CAS uses the same event|umask<<8 programming shape. */

typedef struct bw_imc_queue bw_imc_queue_t;

typedef struct {
    uint64_t rpq_inserts;
    uint64_t rpq_occupancy;   /* PCH0 + PCH1; 0 in the WRITE flavour */
    uint64_t wpq_inserts;
    uint64_t wpq_occupancy;   /* PCH0 + PCH1; 0 in the READ flavour  */
    int      nchannels;
} bw_imc_queue_res_t;

/* READ flavour: RPQ_INSERTS + RPQ_OCCUPANCY(PCH0,PCH1) + WPQ_INSERTS -- the
 * historical set, and what a read stream needs. */
bw_imc_queue_t *bw_imc_queue_open(int socket);

/* WRITE flavour (2026-09-02, work order E8): RPQ_INSERTS + WPQ_INSERTS +
 * WPQ_OCCUPANCY(PCH0,PCH1).  The box has four counters and the read flavour
 * already fills them, so the write residency is a DIFFERENT programming, not
 * an addition.
 *
 * WHAT WPQ RESIDENCY MEANS.  The uncore guide (p.160, WPQ_CYCLES_NE) states
 * that a write "completes" for the rest of the system as soon as it is POSTED
 * to the controller, so occupancy/inserts is how DEEP the write queue ran, NOT
 * how long a write took.  Any caller quoting it must say so. */
bw_imc_queue_t *bw_imc_queue_open_wr(int socket);
int       bw_imc_queue_read(bw_imc_queue_t *q, bw_imc_queue_res_t *out);
void      bw_imc_queue_close(bw_imc_queue_t *q);

/* ---- Core-side pending/backpressure counters ------------------------------ */
/* The requester's view (plan section 3.4): per-CPU occupancy-style events on
 * the host worker cores, so a host-side queueing effect that never reaches
 * the uncore boxes still shows up here.  Four events fill the four general
 * core counters exactly:
 *   L1D_PEND_MISS.PENDING                       0x48 umask 0x01  (JSON)
 *   OFFCORE_REQUESTS_OUTSTANDING.DEMAND_DATA_RD 0x20 umask 0x01
 *   CPU_CLK_UNHALTED.THREAD                     0x3c umask 0x00  (arch)
 *   MEMORY_ACTIVITY.STALLS_L3_MISS              0x47 umask 0x09
 * Normalize the two occupancy figures by CLK (not by the ambiguous
 * CYCLES_WITH umask, whose upstream JSON entry is inconsistent).
 * Encodings from the upstream kernel SPR pmu-events JSON
 * (arch/x86/sapphirerapids/{cache,memory}.json), verified on this machine via
 * `perf stat -e <alias>` acceptance. */

typedef struct bw_core_pend bw_core_pend_t;

typedef struct {
    uint64_t l1d_pending;        /* sum over cpus of L1D_PEND_MISS.PENDING   */
    uint64_t offc_outstanding;   /* sum over cpus of OFFCORE_..._DATA_RD     */
    uint64_t core_clk;           /* sum over cpus of CPU_CLK_UNHALTED.THREAD */
    uint64_t stall_l3_miss;      /* sum over cpus of MEMORY_ACTIVITY.STALLS_L3_MISS */
    int      ncpus;
} bw_core_pend_res_t;

/* Open the four events on each of @cpus/@ncpus.  Returns NULL if perf_event
 * cannot be opened (no CAP_PERFMON / paranoid); the harness then reports
 * core_*=unavailable instead of failing the run. */
bw_core_pend_t *bw_core_pend_open(const int *cpus, int ncpus);

/* Same multi-CPU reader, but with one of the BW_VCORE_SET_* event sets below
 * instead of the fixed table above.  Added 2026-08-19 for the path1 (cache
 * HIT) saturation family: a hot, cache-resident bandwidth run needs a witness
 * that says WHICH LEVEL served the loads, and the socket-wide iMC CAS witness
 * cannot do it -- CAS/op is ~0 for every cache hit regardless of level, and on
 * a shared box another tenant's DRAM traffic lands in it.  BW_VCORE_SET_LEVELS
 * is per-thread and retirement-based, so it is neither ambiguous nor
 * pollutable.
 *
 * The result struct is REUSED across sets exactly as bw_vcore_res_t is, so
 * under BW_VCORE_SET_LEVELS the four fields carry:
 *   l1d_pending      MEM_LOAD_RETIRED.L1_HIT
 *   offc_outstanding MEM_LOAD_RETIRED.L2_HIT
 *   core_clk         MEM_LOAD_RETIRED.L3_HIT   (NOT a cycle count -- do not
 *                                               normalize the others by it)
 *   stall_l3_miss    MEM_LOAD_RETIRED.L3_MISS
 * The caller must record which set ran; bw_run writes it as core_set= in the
 * CSV notes.  Returns NULL on a bad @set or if no CPU opened all four. */
/* Sentinel for "the fixed table above", which is NOT BW_VCORE_SET_OFFCORE:
 * the two carry different events in a different slot order, so a caller that
 * confused them would relabel its own columns. */
#define BW_CORE_SET_PEND (-1)
bw_core_pend_t *bw_core_pend_open_set(const int *cpus, int ncpus, int set);
int       bw_core_pend_read(bw_core_pend_t *c, bw_core_pend_res_t *out);
void      bw_core_pend_close(bw_core_pend_t *c);

/* ---- Victim-core demand-read residency pair ------------------------------- */
/* The victim's OWN per-request residency, core frame (bw-lat decomposition).
 * Per-core counters on ONE cpu, so unlike every socket-wide CHA/iMC figure
 * this pair belongs to the victim chase alone (its SMT sibling is idle by
 * construction in the bw-lat probes).  Little's law:
 *   residency_cycles = offc_occ / offc_ins   (L2-miss issue -> data return,
 *                      the "super queue" window; excludes L1/L2 pipeline)
 * Four events fill the four general core counters exactly:
 *   OFFCORE_REQUESTS_OUTSTANDING.DEMAND_DATA_RD 0x20 umask 0x01 (occupancy)
 *   OFFCORE_REQUESTS.DEMAND_DATA_RD             0x21 umask 0x01 (inserts)
 *   CPU_CLK_UNHALTED.THREAD                     0x3c umask 0x00 (cycle base)
 *   L1D_PEND_MISS.PENDING                       0x48 umask 0x01 (L1-frame twin)
 * Encodings verified on this machine via `perf list --details`
 * (offcore_requests.demand_data_rd = event 0x21 umask 0x1, etc.).
 * Convert cycles to ns with the core's pinned frequency (the probes record
 * scaling_cur_freq in the manifest); both counters freeze together during
 * halt so the occ/ins ratio itself is halt-safe. */

typedef struct bw_vcore bw_vcore_t;

typedef struct {
    uint64_t offc_occ;    /* OFFCORE_REQUESTS_OUTSTANDING.DEMAND_DATA_RD */
    uint64_t offc_ins;    /* OFFCORE_REQUESTS.DEMAND_DATA_RD             */
    uint64_t clk;         /* CPU_CLK_UNHALTED.THREAD                     */
    uint64_t l1d_pend;    /* L1D_PEND_MISS.PENDING                       */
} bw_vcore_res_t;

/* Open the four events on @cpu (the victim core).  Returns NULL if
 * perf_event cannot be opened; callers then leave the vcore columns empty. */
bw_vcore_t *bw_vcore_open(int cpu);

/* Alternate vcore event set, selected per run (@set):
 *   BW_VCORE_SET_OFFCORE (0) -- the default table above.
 *   BW_VCORE_SET_WALK    (1) -- the "no-miss window" split (2026-08-18): the
 *     duty-cycle analysis found 11.6% of the victim's unhalted cycles at the
 *     HDM ceiling carry NO outstanding L1D miss; page walks are invisible to
 *     both the L1D and the offcore-demand frames, so this set measures them
 *     directly, plus the interrupt count for the OS hypothesis:
 *       slot->offc_occ  DTLB_LOAD_MISSES.WALK_ACTIVE  0x12 um 0x10 cmask 1
 *                       (cycles >=1 PMH busy for a demand-load walk; perf
 *                       JSON encoding, this machine)
 *       slot->offc_ins  DTLB_LOAD_MISSES.WALK_COMPLETED 0x12 um 0x0e
 *       slot->clk       CPU_CLK_UNHALTED.THREAD         0x3c um 0x00
 *       slot->l1d_pend  HW_INTERRUPTS.RECEIVED          0xcb um 0x01
 *                       (validated live: 184 counts / 2 s on the idle
 *                       victim core, 2026-08-18)
 *     The result struct is REUSED with these meanings -- the probe records
 *     which set ran in its manifest (vcore_set) and the CSV columns keep
 *     their generic names.
 *   BW_VCORE_SET_CLEARS  (2) -- the kill-inflight discriminator (2026-08-18):
 *     does the +0.35 extra demand reads/hop at the HDM ceiling come from
 *     snoop-killed inflight loads (SF back-invalidations from the pressure
 *     stream's LLC/SF churn)?
 *       slot->offc_occ  MACHINE_CLEARS.MEMORY_ORDERING  0xc3 um 0x02
 *       slot->offc_ins  OFFCORE_REQUESTS.DEMAND_DATA_RD 0x21 um 0x01
 *       slot->clk       CPU_CLK_UNHALTED.THREAD         0x3c um 0x00
 *       slot->l1d_pend  MACHINE_CLEARS.COUNT            0xc3 um 0x01
 *                       edge cmask 1 (perf JSON encoding, this machine)
 *   BW_VCORE_SET_LEVELS  (3) -- which cache level served the victim's loads.
 *     This is the defining witness for a cache-HIT (path1) run.  All four
 *     events are MEM_LOAD_RETIRED (0xd1), so they are per-thread and
 *     retirement-based: unlike the socket-wide iMC CAS witness they cannot be
 *     polluted by another tenant's traffic on the same socket, which is
 *     exactly why the hit gate uses them and not cas/hop.
 *       slot->offc_occ  MEM_LOAD_RETIRED.L1_HIT   0xd1 um 0x01
 *       slot->offc_ins  MEM_LOAD_RETIRED.L2_HIT   0xd1 um 0x02
 *       slot->clk       MEM_LOAD_RETIRED.L3_HIT   0xd1 um 0x04
 *       slot->l1d_pend  MEM_LOAD_RETIRED.L3_MISS  0xd1 um 0x20
 *     Encodings from `perf list --details` on this machine, 2026-08-19.
 *     The result struct is REUSED, so slot->clk is NOT a cycle count under
 *     this set and the vcore_khz ns conversion does not apply to it. */
#define BW_VCORE_SET_OFFCORE 0
#define BW_VCORE_SET_WALK    1
#define BW_VCORE_SET_CLEARS  2
#define BW_VCORE_SET_LEVELS  3
/*   BW_VCORE_SET_XSNP    (4) -- WHERE a load that stayed on-package was
 *     served from.  BW_VCORE_SET_LEVELS answers "did it reach memory"; when
 *     the answer is no, this one says whether the data came out of the L3
 *     itself or out of ANOTHER CORE's cache, which plain MEM_LOAD_RETIRED
 *     cannot express: a cross-core snoop transfer is counted under neither
 *     L3_HIT nor L3_MISS, so it shows up there only as an unexplained
 *     shortfall.
 *       slot->offc_occ  MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD     0xd2 um 0x04
 *                       (HitM from a sharing core -- the cache-to-cache case)
 *       slot->offc_ins  MEM_LOAD_L3_HIT_RETIRED.XSNP_NO_FWD  0xd2 um 0x02
 *       slot->clk       MEM_LOAD_L3_HIT_RETIRED.XSNP_NONE    0xd2 um 0x08
 *                       (a plain L3 hit, no snoop)
 *       slot->l1d_pend  MEM_LOAD_RETIRED.L3_MISS             0xd1 um 0x20
 *                       (kept in the same slot as the LEVELS set, so the
 *                        --expect hit gate reads the same field either way)
 *     Encodings from `perf list --details` on this machine, 2026-08-20. */
#define BW_VCORE_SET_XSNP    4
/*   BW_VCORE_SET_REMOTE  (5) -- the CROSS-SOCKET twin of BW_VCORE_SET_XSNP,
 *     added 2026-08-20 for path1 v3's Inter-C row (the probe reads a line
 *     another SOCKET's core holds in M).  XSNP_* only counts loads that stayed
 *     ON PACKAGE: a line forwarded from the far socket is an L3 MISS here and
 *     lands in none of the three XSNP slots, so on Inter-C that set reports
 *     "no forward" for a run that is nothing but forwards.  0xd3 is the
 *     L3-miss data-source breakdown and is where those loads actually land.
 *       slot->offc_occ  MEM_LOAD_L3_MISS_RETIRED.REMOTE_HITM 0xd3 um 0x04
 *                       (the far core held it DIRTY -- a true HitM forward)
 *       slot->offc_ins  MEM_LOAD_L3_MISS_RETIRED.REMOTE_FWD  0xd3 um 0x08
 *                       (forwarded CLEAN from a far cache -- what an
 *                        interferer's read leaves behind, see path1 v3 H3)
 *       slot->clk       MEM_LOAD_L3_MISS_RETIRED.REMOTE_DRAM 0xd3 um 0x02
 *                       (NOT a cycle count: the negative control -- a load
 *                        that reached far MEMORY instead of a far cache)
 *       slot->l1d_pend  MEM_LOAD_RETIRED.L3_MISS             0xd1 um 0x20
 *                       (same slot as LEVELS and XSNP, so a gate that reads
 *                        the miss count reads the same field in all three)
 *     The forward witness is (offc_occ + offc_ins) / loads; REMOTE_DRAM is
 *     the term that must stay small.  Encodings from `perf list --details`
 *     on this machine, 2026-08-20:
 *       mem_load_l3_miss_retired.remote_hitm  event=0xd3,umask=0x4
 *       mem_load_l3_miss_retired.remote_fwd   event=0xd3,umask=0x8
 *       mem_load_l3_miss_retired.remote_dram  event=0xd3,umask=0x2 */
#define BW_VCORE_SET_REMOTE  5
/*   BW_VCORE_SET_RFO     (6) -- the WRITE probe's core-frame residency, added
 *     2026-09-02 for E8a.  The read sets above are all load-retirement events
 *     (0xd1 / 0xd2 / 0xd3) and a store retires without any of them, so a write
 *     probe under BW_VCORE_SET_XSNP or _REMOTE reads zero on every slot and
 *     its G1 forward gate is structurally unjudgeable -- the same fact
 *     doc/opened_issues/wr_saturation/README.md blind spot 4 records for
 *     `bw_run --core-set`.  What a store CAN be watched with is the offcore
 *     RFO queue:
 *       slot 0  OFFCORE_REQUESTS_OUTSTANDING.DEMAND_RFO   0x20 umask 0x04
 *               the occupancy accumulator: +N every cycle for N outstanding
 *               demand RFOs.  PROVENANCE, and read this before trusting it:
 *               `perf list --details` on this host publishes
 *               OFFCORE_REQUESTS_OUTSTANDING.CYCLES_WITH_DEMAND_RFO as
 *               `event=0x20,umask=0x4,cmask=0x1` but does NOT publish the
 *               plain occupancy name.  The umask is therefore VERIFIED; the
 *               "drop the cmask to get the accumulator" step is INFERRED from
 *               the DATA_RD pair, where perf publishes both
 *               `..._outstanding.data_rd` (0x20/0x8, no cmask) and
 *               `..._outstanding.cycles_with_data_rd` (0x20/0x8, cmask 1).
 *               Slot 1 is what makes the inference checkable at run time.
 *       slot 1  OFFCORE_REQUESTS_OUTSTANDING.CYCLES_WITH_DEMAND_RFO
 *               0x20 umask 0x04 cmask 1 -- verbatim from perf.  slot 0 must be
 *               >= slot 1 always, and slot0/slot1 is the mean queue depth
 *               while non-empty; if slot 0 came back EQUAL to slot 1 the cmask
 *               inference is wrong and the pair says so.
 *       slot 2  CPU_CLK_UNHALTED.THREAD                   0x3c
 *       slot 3  L1D_PEND_MISS.PENDING                     0x48 umask 0x01
 *     There is deliberately NO inserts counter: this host's `perf list` has no
 *     OFFCORE_REQUESTS.DEMAND_RFO at all, and inventing an encoding for it is
 *     how doc/manuals/... SNOOP_RESP went wrong.  The denominator for Little's
 *     law is the probe's OWN sample count, which it knows exactly. */
#define BW_VCORE_SET_RFO     6
/*   BW_VCORE_SET_STORE   (7) -- the STREAMING-STORE probe's core-frame set,
 *     added 2026-09-04 for the queue-chain census (ds section 5.1 row 1').
 *     It is NOT a residency set and must not be read as one.  A streaming
 *     store leaves the core through a write-combining buffer, and this host's
 *     `perf list --details` publishes OFFCORE_REQUESTS_OUTSTANDING for only
 *     four umasks -- data_rd, demand_data_rd, demand_rfo, l3_miss_demand_
 *     data_rd -- none of which covers a streaming store.  There is therefore
 *     no occupancy accumulator to pair with an inserts count, and inventing
 *     one is how SNOOP_RESP went wrong.  What this set gives instead is one
 *     COUNT and two BLOCKED-CYCLE witnesses:
 *       slot 0  OFFCORE_REQUESTS.ALL_REQUESTS            0x21 umask 0x80
 *               the RE-ISSUE WITNESS.  One probe sample is one line, so this
 *               divided by the sample count must be 1.0; a value above 1
 *               means the core sent the line more than once and the
 *               "the gap is not retry" reading of the thread ladder falls.
 *               `offcore_requests.all_requests
 *                default_core/event=0x21,period=0x186a3,umask=0x80/`
 *       slot 1  L1D_PEND_MISS.FB_FULL                    0x48 umask 0x02
 *               cycles a demand request waited with no fill buffer free.
 *               `default_core/event=0x48,period=0xf4243,umask=0x2/`
 *       slot 2  CPU_CLK_UNHALTED.THREAD                  0x3c
 *               the denominator both witnesses are divided by.
 *       slot 3  EXE_ACTIVITY.BOUND_ON_STORES  0xa6 umask 0x40 CMASK 2
 *               cycles the store buffer was full and no load stalled.
 *               `default_core/event=0xa6,cmask=0x2,period=0xf4243,umask=0x40/`
 *               -- the cmask is part of the published encoding, not an
 *               inference, so it is programmed with the event.
 *     The core-side LIFETIME of a streaming store is measured by the
 *     `--probe-op nt_burst` TSC probe instead (ds section 3 item 4); this set
 *     is what says whether the core was BLOCKED while it waited. */
#define BW_VCORE_SET_STORE   7
#define BW_VCORE_NSETS       8
bw_vcore_t *bw_vcore_open_set(int cpu, int set);
int       bw_vcore_read(bw_vcore_t *v, bw_vcore_res_t *out);  /* cumulative */
void      bw_vcore_close(bw_vcore_t *v);

/* ---- CXL.cache H2D request-channel counters ------------------------------- */
/* The only device-side witness that survives a host antagonist: beats on the
 * CXL.cache H2D request channel = snoops TOWARD the device. A host core cannot
 * generate one, so unlike the socket-wide iMC counters this channel stays
 * clean at any host load.
 *
 * Two raw events with no perf alias:
 *   uncore_cxldp/event=0x2,umask=0x1/    config 0x102
 *   uncore_cxlcm/event=0x2,umask=0x41/   config 0x4102
 * Both live on the device's socket; the socket is selected through the PMU's
 * cpumask exactly like the iMC boxes. Counts are cumulative; the caller
 * brackets a window by reading before and after. */

typedef struct bw_h2d bw_h2d_t;

typedef struct {
    uint64_t cxldp;      /* beats on uncore_cxldp (H2D request channel)     */
    uint64_t cxlcm;      /* beats on uncore_cxlcm (same channel, other PMU) */
    int      cxldp_ok;   /* 0 = PMU absent/unreadable, the count is not one */
    int      cxlcm_ok;
} bw_h2d_res_t;

/* Open the two H2D counters on @socket (the device's socket). Returns NULL if
 * the PMU path is unavailable — callers then leave the h2d columns empty. */
bw_h2d_t *bw_h2d_open(int socket);
int       bw_h2d_read(bw_h2d_t *h, bw_h2d_res_t *out);  /* cumulative */
void      bw_h2d_close(bw_h2d_t *h);

#endif /* __BW_PMON_H__ */
