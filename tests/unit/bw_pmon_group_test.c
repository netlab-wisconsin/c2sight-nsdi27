/**
 * File: tests/unit/bw_pmon_group_test.c
 * Author: Peichen Guo
 * Description:
 *   The CHA event GROUP TABLE's structural rules (src/bandwidth/bw_pmon.c).
 *   Asked for by doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §8 ("occupancy
 *   rule"), written to cover EVERY group rather than only that spec's six,
 *   because the rule it pins is a property of the hardware and not of one
 *   experiment.
 *
 *   THE RULE, AND WHY IT NEEDS A TEST AND NOT A COMMENT.  On Sapphire Rapids
 *   the two occupancy events -- TOR_OCCUPANCY (0x36) and RxC_OCCUPANCY (0x11)
 *   -- are COUNTER-0 ONLY (uncore guide Table 2-76 / 2-109).  Programmed into
 *   any other slot they do not fail: they silently read 0.  So a group that
 *   puts occupancy in slot 2 produces a residency of exactly zero, in a
 *   column whose name says nanoseconds, with every other counter in the group
 *   correct.  There is no run-time gate that can see it -- a residency of 0 is
 *   also what "nothing queued" looks like, which is the answer several of
 *   these experiments are hoping for.
 *
 *   The second half of the rule follows from the first: TWO occupancy events
 *   in one group cannot both sit in slot 0, so one of them is guaranteed to be
 *   the silent zero.  That is not hypothetical -- it is what BW_PMON_TORQ did
 *   until 2026-08-21, and it is why plat_msr.h now carries a WITHDRAWN note
 *   against "TOR_OCCUPANCY.IO counts device traffic".
 *
 *   NO ROOT, NO FPGA, NO COUNTERS.  Everything here reads the static table.
 */
#include <stdio.h>
#include <string.h>

#include "bandwidth/bw_pmon.h"
#include "platform/plat_msr.h"

/* bw_pmon.c's private spelling of the extended-umask shift, repeated here on
 * purpose: this test exists to catch a table whose ext field is wrong, and a
 * shared macro would make both sides wrong together. */
#define TEST_TOR_EXT(xtra) (((uint64_t)(xtra)) << TOR_XTRA_SHIFT)

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) {                                                     \
            fails++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

/* The counter-0-only events. Add one here the day a new one is programmed. */
static int is_occupancy(uint8_t ev)
{
    return ev == CHA_EV_TOR_OCCUPANCY || ev == CHA_EV_RxC_OCCUPANCY;
}

/* THE ONE KNOWN VIOLATION, KEPT ON PURPOSE.  BW_PMON_TORQ carries
 * TOR_OCCUPANCY.IO in slot 2, where it reads 0.  That is the bug plat_msr.h's
 * "WITHDRAWN 2026-08-21" note describes, and it is not fixed here because the
 * group's four slots are a DATA CONTRACT for runs already taken
 * (doc/closed_issues/host_device_queueing_effect.md): re-pointing slot 2 would
 * silently change what a re-run of an old command line means, while leaving
 * every already-published number attached to an event that is no longer in
 * that slot.  BW_PMON_PRQ_OCC is the replacement group; new work uses it.
 *
 * The exemption is one named group, not a relaxed rule: any OTHER group that
 * aliases an occupancy event still fails this test. */
static int is_known_alias_exception(int g)
{
    return g == BW_PMON_TORQ;
}

static void test_occupancy_slot_rule(void)
{
    int exceptions_seen = 0;
    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        int nocc = 0, bad_slot = 0;
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][slot];
            if (!e->name || !e->name[0]) continue;   /* short group: legal */
            if (!is_occupancy(e->event)) continue;
            nocc++;
            if (slot != 0) bad_slot++;
            if (is_known_alias_exception(g)) continue;
            CHECK(slot == 0,
                  "group %d (%s): occupancy event %s is in slot %d -- it will "
                  "read 0", g, BW_PMON_GROUP_NAMES[g], e->name, slot);
        }
        if (is_known_alias_exception(g)) {
            /* The exemption must stay EARNED: if someone fixes torq, this
             * fires and the exception list goes away with the same commit. */
            CHECK(nocc == 2 && bad_slot == 1,
                  "group %d (%s) no longer has the documented aliasing (%d "
                  "occupancy events, %d off slot 0) -- drop the exception",
                  g, BW_PMON_GROUP_NAMES[g], nocc, bad_slot);
            exceptions_seen++;
            continue;
        }
        CHECK(nocc <= 1,
              "group %d (%s): %d occupancy events; all but slot 0 read 0",
              g, BW_PMON_GROUP_NAMES[g], nocc);
    }
    CHECK(exceptions_seen == 1, "expected exactly one exempted group, saw %d",
          exceptions_seen);
}

/* Every group must have a name and every programmed slot must have one too:
 * bw_pmon_slot_name() is what the raw cell log prints beside the four numbers,
 * and an unnamed slot puts a bare integer in an artifact nobody can decode
 * later. */
static void test_names(void)
{
    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        CHECK(BW_PMON_GROUP_NAMES[g] && BW_PMON_GROUP_NAMES[g][0],
              "group %d has no name", g);
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][slot];
            if (!e->event && !e->umask && !e->umask_ext) continue; /* empty */
            CHECK(bw_pmon_slot_name(g, slot) != NULL,
                  "group %d (%s) slot %d is programmed but unnamed",
                  g, BW_PMON_GROUP_NAMES[g], slot);
        }
        /* Group names are how a CSV row says which four events it holds, so
         * two groups may not share one. */
        for (int h = g + 1; h < BW_PMON_NGROUPS; h++)
            CHECK(strcmp(BW_PMON_GROUP_NAMES[g], BW_PMON_GROUP_NAMES[h]) != 0,
                  "groups %d and %d share the name %s", g, h,
                  BW_PMON_GROUP_NAMES[g]);
    }
    CHECK(bw_pmon_slot_name(-1, 0) == NULL, "bad group rejected");
    CHECK(bw_pmon_slot_name(0, CHA_MON_MAX_EVENTS) == NULL, "bad slot rejected");
}

/* ---- the ldir_sf_busy passes (ds §5.2) --------------------------------- */

static void test_sfb_passes(void)
{
    /* The pass mapping is total and one-way: every sfb group has a pass in
     * [1,4], and nothing else has one. */
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_INGRESS_IRQ) == 1, "irq is pass 1");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_INGRESS_PRQ) == 1, "prq is pass 1");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_INGRESS_RRQ) == 1, "rrq is pass 1");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_REASON_IRQ)  == 2, "reason irq is pass 2");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_REASON_PRQ)  == 2, "reason prq is pass 2");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_REASON_RRQ)  == 2, "reason rrq is pass 2");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_CREDIT_IRQ)  == 3, "credit irq is pass 3");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_CREDIT_PRQ)  == 3, "credit prq is pass 3");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_CREDIT_RRQ)  == 3, "credit rrq is pass 3");
    CHECK(bw_pmon_sfb_pass(BW_PMON_SFB_SF_STATE)    == 4, "state is pass 4");
    CHECK(bw_pmon_sfb_pass(BW_PMON_TOR_DRD) == 0, "a non-sfb group has no pass");
    CHECK(bw_pmon_sfb_pass(-1) == 0 && bw_pmon_sfb_pass(9999) == 0,
          "out-of-range groups have no pass");

    CHECK(bw_pmon_sfb_is_ingress(BW_PMON_SFB_INGRESS_RRQ), "rrq is ingress");
    CHECK(!bw_pmon_sfb_is_ingress(BW_PMON_SFB_REASON_IRQ), "reason is not");

    /* PASS 2 MUST BE A SET-1 EVENT AND PASS 3 A SET-0 ONE.  This is the
     * assertion that protects the experiment's verdict: the two families look
     * alike (0x18/0x19, 0x20/0x21, 0x26/0x27 -- same eight umask bits) and
     * they answer OPPOSITE questions.  Set 1 is "a cache structure said no",
     * set 0 is "there was no credit".  Swapping them would file every credit
     * reject under the snoop filter.
     *
     * They must ALSO be the per-queue events and never the REQUESTQ union:
     * RxC_REQ_Q1_RETRY (0x2B) and its set-0 twin (0x2A) read 0 on this part
     * against 780 M measured rejects (bw_pmon.c carries the measurement). */
    struct { int g, ev; const char *what; } R1[] = {
        { BW_PMON_SFB_REASON_IRQ, CHA_EV_RxC_IRQ1_REJECT, "irq" },
        { BW_PMON_SFB_REASON_PRQ, CHA_EV_RxC_PRQ1_REJECT, "prq" },
        { BW_PMON_SFB_REASON_RRQ, CHA_EV_RxC_RRQ1_REJECT, "rrq" },
    };
    for (size_t i = 0; i < sizeof R1 / sizeof R1[0]; i++)
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *r = &BW_PMON_GROUPS[R1[i].g][slot];
            CHECK(r->event == R1[i].ev,
                  "reason_%s slot %d is event 0x%02x, not the SET-1 reject "
                  "for that queue (0x%02x)", R1[i].what, slot, r->event,
                  R1[i].ev);
            CHECK(r->event != CHA_EV_RxC_REQ_Q1_RETRY,
                  "reason_%s uses the DEAD REQUESTQ union event", R1[i].what);
        }
    struct { int g, ev; const char *what; } R0[] = {
        { BW_PMON_SFB_CREDIT_IRQ, CHA_EV_RxC_IRQ0_REJECT, "irq" },
        { BW_PMON_SFB_CREDIT_PRQ, CHA_EV_RxC_PRQ0_REJECT, "prq" },
        { BW_PMON_SFB_CREDIT_RRQ, CHA_EV_RxC_RRQ0_REJECT, "rrq" },
    };
    for (size_t i = 0; i < sizeof R0 / sizeof R0[0]; i++) {
        const cha_mon_evt_t *cr = BW_PMON_GROUPS[R0[i].g];
        for (int slot = 0; slot < 3; slot++) {
            CHECK(cr[slot].event == R0[i].ev,
                  "credit_%s slot %d is event 0x%02x, not the SET-0 reject "
                  "for that queue (0x%02x)", R0[i].what, slot, cr[slot].event,
                  R0[i].ev);
            CHECK(cr[slot].event != CHA_EV_RxC_REQ_Q0_RETRY,
                  "credit_%s uses the DEAD REQUESTQ union event", R0[i].what);
        }
        CHECK(cr[3].event == CHA_EV_READ_NO_CREDITS,
              "credit_%s slot 3 is the iMC wall", R0[i].what);
        CHECK(cr[3].umask == 0x3F, "READ_NO_CREDITS umask is 0x%02x, not 0x3F",
              cr[3].umask);
    }
    const cha_mon_evt_t *cr = BW_PMON_GROUPS[BW_PMON_SFB_CREDIT_IRQ];
    (void)cr;

    /* The SF-attribution slots are exactly the two reasons that indict the
     * snoop filter, plus PA_MATCH (an address hazard) and the set-0 total.
     * A group that quietly picked LLC_VICTIM instead would attribute an LLC
     * capacity event to the SF.  The three queue flavours must agree, or a
     * cross-socket row's column would mean something else than a near one's. */
    for (size_t i = 0; i < sizeof R1 / sizeof R1[0]; i++) {
        CHECK(BW_PMON_GROUPS[R1[i].g][0].umask == UM_RXC_REJ1_SF_VICTIM,
              "reason_%s slot 0 is SF_VICTIM", R1[i].what);
        CHECK(BW_PMON_GROUPS[R1[i].g][1].umask == UM_RXC_REJ1_LLC_OR_SF_WAY,
              "reason_%s slot 1 is LLC_OR_SF_WAY", R1[i].what);
        CHECK(BW_PMON_GROUPS[R1[i].g][2].umask == UM_RXC_REJ1_PA_MATCH,
              "reason_%s slot 2 is PA_MATCH", R1[i].what);
        CHECK(BW_PMON_GROUPS[R1[i].g][3].umask == UM_RXC_REJ1_ANY0,
              "reason_%s slot 3 is ANY0", R1[i].what);
    }
    CHECK((UM_RXC_REJ1_SF_ANY & UM_RXC_REJ1_LLC_VICTIM) == 0,
          "SF_ANY must not include the LLC victim bit");

    /* Pass 1's three flavours must count THREE DIFFERENT QUEUES. The rows
     * differ only in who issues the probe's request, so a copy-paste that
     * left two flavours on the same umask would report the core queue's
     * numbers for the device row. */
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_INGRESS_IRQ][2].umask == UM_RXC_INS_IRQ,
          "irq flavour counts IRQ inserts");
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_INGRESS_PRQ][2].umask == UM_RXC_INS_PRQ,
          "prq flavour counts PRQ inserts");
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_INGRESS_RRQ][1].umask == UM_RXC_INS_RRQ,
          "rrq flavour counts RRQ inserts");
    /* The device flavour must NOT use TOR_UMASK_IO: that umask is PRQ-IOSF
     * (PCIe) and reads ~0 for CXL.cache, which would print a device residency
     * of zero -- the shape of the answer the experiment is looking for. */
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_INGRESS_PRQ][0].umask
              == TOR_UMASK_PRQ_NON_IOSF,
          "the device residency must use PRQ_NON_IOSF, not the IOSF umask");
    /* The RRQ flavour is the only one with a pre-TOR occupancy, because it is
     * the only queue the manual gives one for. */
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_INGRESS_RRQ][0].event
              == CHA_EV_RxC_OCCUPANCY,
          "the rrq flavour carries the ingress occupancy");

    /* Pass 4 is the pressure's self-witness: without SF_EVICTION a flat probe
     * curve cannot be told from a pressure generator that did nothing. */
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_SF_STATE][0].event == CHA_EV_SF_EVICTION
              && BW_PMON_GROUPS[BW_PMON_SFB_SF_STATE][0].umask
                     == UM_SF_EVICTION_ANY,
          "pass 4 leads with SF_EVICTION over all three states");
}

/* bw_pmon_map() must never claim a value it does not have. Every group that
 * has no named-column mapping has to come back valid-but-empty, so a caller
 * writes an empty CSV cell instead of a measured zero. */
static void test_map_defaults(void)
{
    double net[CHA_MON_MAX_SOCKETS][CHA_MON_MAX_EVENTS];
    bw_pmon_res_t r;
    memset(net, 0, sizeof net);
    for (int s = 0; s < CHA_MON_MAX_SOCKETS; s++)
        for (int e = 0; e < CHA_MON_MAX_EVENTS; e++) net[s][e] = 1000.0 + e;

    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        bw_pmon_map(g, net, 2, &r);
        CHECK(r.valid, "group %d (%s) maps to nothing at all", g,
              BW_PMON_GROUP_NAMES[g]);
        CHECK(r.group == g, "group %d mis-stamped as %d", g, r.group);
        if (bw_pmon_sfb_pass(g)) {
            /* The sfb passes are read slot by slot by their own probe; none
             * of them is the all-IA TOR pair, so they must not fill the
             * tor_* columns a reader would attribute to that pair. */
            CHECK(r.tor_inserts < 0.0 && r.tor_occupancy < 0.0,
                  "sfb group %d filled the shared tor_* columns", g);
        }
    }
    /* A bad argument must leave the result INVALID, not zero-valued. */
    bw_pmon_map(-1, net, 2, &r);
    CHECK(!r.valid, "bad group returned valid");
    bw_pmon_map(BW_PMON_FLOW, NULL, 2, &r);
    CHECK(!r.valid, "NULL net returned valid");
    bw_pmon_map(BW_PMON_FLOW, net, 0, &r);
    CHECK(!r.valid, "nsock 0 returned valid");
}

/* THE HOST SELF-LOAD LADDER'S THREE GROUPS (ds 2026-09-03 section 4.2).
 *
 * Each is pinned by its ENCODING, not by its name: a group that programs the
 * wrong opcode reads a plausible number for the wrong request class, and the
 * only place that can be caught is here.  The tid groups get one extra check
 * -- that they DECLARE a tid role -- because plat_cha_program_tid() is what
 * actually writes FILTER0, and a group whose role reads NONE would be
 * programmed unfiltered and would silently report the whole socket's traffic
 * as the probe's own. */
static void test_selfload_groups(void)
{
    /* nt: the full-line streaming store, IDI 0x10C. */
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_WCILF][0].event == CHA_EV_TOR_OCCUPANCY,
          "tor_wcilf slot 0 is not the TOR occupancy");
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_WCILF][0].umask_ext
              == TEST_TOR_EXT(TOR_XTRA_IA_WCILF),
          "tor_wcilf slot 0 does not carry the WCiLF opcode filter");
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_WCILF][1].event == CHA_EV_TOR_INSERTS
              && BW_PMON_GROUPS[BW_PMON_TOR_WCILF][1].umask_ext
                     == TEST_TOR_EXT(TOR_XTRA_IA_WCILF),
          "tor_wcilf slots 0/1 are not the same class");
    CHECK(TOR_XTRA_IA_WCILF == (TOR_XTRA_IA | TOR_XTRA_OPC(0x10C)),
          "TOR_XTRA_IA_WCILF is no longer IA | opcode 0x10C");
    /* The two denominators G-op and the no-read gate divide by. */
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_WCILF][2].umask_ext
              == TEST_TOR_EXT(TOR_XTRA_IA),
          "tor_wcilf slot 2 is not the all-iA denominator");
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_WCILF][3].umask_ext
              == TEST_TOR_EXT(TOR_XTRA_IA_MISS_RFO),
          "tor_wcilf slot 3 is not the RFO witness");

    /* tor_own: the aggregate iA pair, tid-filtered by the caller. */
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_OWN][0].event == CHA_EV_TOR_OCCUPANCY
              && BW_PMON_GROUPS[BW_PMON_TOR_OWN][0].umask_ext
                     == TEST_TOR_EXT(TOR_XTRA_IA),
          "tor_own slot 0 is not the all-iA TOR occupancy");
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_OWN][1].event == CHA_EV_TOR_INSERTS
              && BW_PMON_GROUPS[BW_PMON_TOR_OWN][1].umask_ext
                     == TEST_TOR_EXT(TOR_XTRA_IA),
          "tor_own slot 1 is not its insert twin");
    CHECK(bw_pmon_sfb_tid_role(BW_PMON_TOR_OWN) == BW_PMON_TID_PROBE,
          "tor_own does not declare the probe tid role");

    /* irq_own: the pre-TOR pair, same tid. */
    CHECK(BW_PMON_GROUPS[BW_PMON_IRQ_OWN][0].event == CHA_EV_RxC_OCCUPANCY,
          "irq_own slot 0 is not the ingress occupancy");
    CHECK(BW_PMON_GROUPS[BW_PMON_IRQ_OWN][1].event == CHA_EV_RxC_INSERTS
              && BW_PMON_GROUPS[BW_PMON_IRQ_OWN][1].umask == UM_RXC_INS_IRQ,
          "irq_own slot 1 is not the IRQ insert count");
    CHECK(BW_PMON_GROUPS[BW_PMON_IRQ_OWN][2].umask == UM_RXC_INS_IRQ_REJ,
          "irq_own slot 2 is not the IRQ reject count");
    CHECK(bw_pmon_sfb_tid_role(BW_PMON_IRQ_OWN) == BW_PMON_TID_PROBE,
          "irq_own does not declare the probe tid role");
    /* Its occupancy umask is undocumented, exactly like pass 38's, so the
     * run that uses it must be flagged. */
    CHECK(bw_pmon_sfb_is_undoc(BW_PMON_IRQ_OWN),
          "irq_own uses the undocumented RxC umask without declaring it");
    CHECK(!bw_pmon_sfb_is_undoc(BW_PMON_TOR_OWN)
              && !bw_pmon_sfb_is_undoc(BW_PMON_TOR_WCILF),
          "a documented group was flagged undocumented");

    /* None of the three is an ldir_sf_busy pass, a census or home-only: they
     * run on the requester side of an ordinary --cha-group sweep. */
    CHECK(!bw_pmon_sfb_pass(BW_PMON_TOR_WCILF)
              && !bw_pmon_sfb_pass(BW_PMON_TOR_OWN)
              && !bw_pmon_sfb_pass(BW_PMON_IRQ_OWN),
          "a self-load group claims an ldir_sf_busy pass number");
    CHECK(!bw_pmon_sfb_is_home_only(BW_PMON_TOR_OWN)
              && !bw_pmon_sfb_is_census(BW_PMON_TOR_OWN),
          "tor_own mis-classified");

    /* The names the CLI and the manifest resolve. */
    CHECK(!strcmp(BW_PMON_GROUP_NAMES[BW_PMON_TOR_WCILF], "tor_wcilf"),
          "tor_wcilf renamed");
    CHECK(!strcmp(BW_PMON_GROUP_NAMES[BW_PMON_TOR_OWN], "tor_own"),
          "tor_own renamed");
    CHECK(!strcmp(BW_PMON_GROUP_NAMES[BW_PMON_IRQ_OWN], "irq_own"),
          "irq_own renamed");
}

/* ---- the queue-chain census's two BL egress groups (ds 2026-09-04 s5.1) -- */

static void test_qchain_groups(void)
{
    /* The pair that makes a residency: occupancy in slot 0, its inserts twin
     * in slot 1, SAME umask.  A group whose two halves select different
     * classes divides one class by another and reports it in nanoseconds --
     * which is exactly what sfb_cms_tx_bl (pass 22) does and why these two
     * groups exist instead of it. */
    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][0].event
              == CMS_EV_TxR_HORZ_OCCUPANCY
          && BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][0].umask == UM_CMS_BL_ALL,
          "cms_tx_h_bl slot 0 is not TxR_HORZ_OCCUPANCY.BL_ALL");
    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][1].event
              == CMS_EV_TxR_HORZ_INSERTS
          && BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][1].umask == UM_CMS_BL_ALL,
          "cms_tx_h_bl slot 1 is not TxR_HORZ_INSERTS.BL_ALL");
    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][2].event
              == CMS_EV_TxR_HORZ_CYCLES_FULL
          && BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][2].umask == UM_CMS_BL_ALL,
          "cms_tx_h_bl slot 2 is not TxR_HORZ_CYCLES_FULL.BL_ALL");
    /* THE TRAP.  TxR_HORZ_STARVED (0xA5) re-maps its low bits, so BL_ALL is
     * 0x04 there.  Programming the family umask 0x44 on it selects two
     * unrelated bits and the group reads a plausible wrong number. */
    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][3].event
              == CMS_EV_TxR_HORZ_STARVED
          && BW_PMON_GROUPS[BW_PMON_CMS_TX_H_BL][3].umask
              == UM_CMS_STARVED_BL_ALL,
          "cms_tx_h_bl slot 3 uses the family umask on TxR_HORZ_STARVED");
    CHECK(UM_CMS_STARVED_BL_ALL != UM_CMS_BL_ALL,
          "the STARVED umask trap has gone away -- re-read plat_msr.h");

    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_V_BL][0].event
              == CMS_EV_TxR_VERT_OCCUPANCY0
          && BW_PMON_GROUPS[BW_PMON_CMS_TX_V_BL][0].umask == UM_CMS_VERT_BL_ALL,
          "cms_tx_v_bl slot 0 is not TxR_VERT_OCCUPANCY0.BL_ALL");
    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_V_BL][1].event
              == CMS_EV_TxR_VERT_INSERTS0
          && BW_PMON_GROUPS[BW_PMON_CMS_TX_V_BL][1].umask == UM_CMS_VERT_BL_ALL,
          "cms_tx_v_bl slot 1 is not TxR_VERT_INSERTS0.BL_ALL");
    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_V_BL][2].event
              == CMS_EV_TxR_VERT_CYCLES_FULL0,
          "cms_tx_v_bl slot 2 is not TxR_VERT_CYCLES_FULL0");
    /* The VERT twin does NOT re-map: 0x44 is correct on all four slots. */
    CHECK(BW_PMON_GROUPS[BW_PMON_CMS_TX_V_BL][3].event
              == CMS_EV_TxR_VERT_STARVED0
          && BW_PMON_GROUPS[BW_PMON_CMS_TX_V_BL][3].umask == UM_CMS_VERT_BL_ALL,
          "cms_tx_v_bl slot 3 is not TxR_VERT_STARVED0.BL_ALL");

    /* Both are CMS events in the CHA box, so both are censuses and neither
     * carries a FILTER0 tid.  A tid on a census would filter every tile's
     * counter to one core and the 32-tile picture would be one core's. */
    CHECK(bw_pmon_sfb_is_census(BW_PMON_CMS_TX_H_BL)
              && bw_pmon_sfb_is_census(BW_PMON_CMS_TX_V_BL),
          "a BL egress group is not declared a census");
    CHECK(bw_pmon_sfb_tid_role(BW_PMON_CMS_TX_H_BL) == BW_PMON_TID_NONE
              && bw_pmon_sfb_tid_role(BW_PMON_CMS_TX_V_BL) == BW_PMON_TID_NONE,
          "a BL egress group carries a tid role");
    CHECK(!bw_pmon_sfb_pass(BW_PMON_CMS_TX_H_BL)
              && !bw_pmon_sfb_pass(BW_PMON_CMS_TX_V_BL),
          "a BL egress group claims an ldir_sf_busy pass number");
    CHECK(!bw_pmon_sfb_is_home_only(BW_PMON_CMS_TX_H_BL)
              && !bw_pmon_sfb_is_home_only(BW_PMON_CMS_TX_V_BL),
          "a BL egress group was marked home-only");
    /* Every encoding is in the guide's CMS tables, so nothing is quarantined. */
    CHECK(!bw_pmon_sfb_is_undoc(BW_PMON_CMS_TX_H_BL)
              && !bw_pmon_sfb_is_undoc(BW_PMON_CMS_TX_V_BL),
          "a documented BL egress group was flagged undocumented");

    CHECK(!strcmp(BW_PMON_GROUP_NAMES[BW_PMON_CMS_TX_H_BL], "cms_tx_h_bl"),
          "cms_tx_h_bl renamed");
    CHECK(!strcmp(BW_PMON_GROUP_NAMES[BW_PMON_CMS_TX_V_BL], "cms_tx_v_bl"),
          "cms_tx_v_bl renamed");
    /* The census's run list is written against these ids; a silent renumber
     * would move a run's group without moving its CSV label. */
    CHECK(BW_PMON_CMS_TX_H_BL == 112 && BW_PMON_CMS_TX_V_BL == 113,
          "the queue-chain group ids moved");
    /* NGROUPS itself is pinned by the newest group's test (append-only). */
}

/* ---- the streaming-store vcore set (ds 2026-09-04 s5.1 row 1') ---------- */

static void test_store_vcore_set(void)
{
    /* bw_pmon.c's BW_VCORE_SETS[] is static, so the encodings cannot be read
     * from here.  What CAN be pinned is the set's identity and count, which
     * is what a caller passes to bw_vcore_open_set()/bw_core_pend_open_set()
     * and what the CSV's `vcore_set` column names. */
    CHECK(BW_VCORE_SET_STORE == 7, "the store vcore set id moved");
    CHECK(BW_VCORE_NSETS == 8, "BW_VCORE_NSETS was not bumped with it");
    CHECK(BW_VCORE_SET_STORE < BW_VCORE_NSETS,
          "the store set is outside the set table");
    /* It is a DIFFERENT set from the read probe's: the queue-chain runner
     * picks offcore for `rd` and store for `nt`, and one id for both would
     * silently give the NT probe a set of load-retirement events that read
     * zero on every slot. */
    CHECK(BW_VCORE_SET_STORE != BW_VCORE_SET_OFFCORE
              && BW_VCORE_SET_STORE != BW_VCORE_SET_RFO,
          "the store set collides with another set id");
}

/* ---- rsf_bwlat (ds 2026-09-05 s5.1) ---------------------------------- */

/* The back-invalidation witness lives on the REQUESTER socket's IPQ (snoops
 * received), and the CXL_MEM_ACC filter is an A/B: the same IA inserts with
 * and without xtra bit 28, in one window, beside their IA_MISS_DRD class. */
static void test_rsf_groups(void)
{
    const cha_mon_evt_t *g = BW_PMON_GROUPS[BW_PMON_RS_IPQ];
    CHECK(!strcmp(BW_PMON_GROUP_NAMES[BW_PMON_RS_IPQ], "rs_ipq"), "rs_ipq name");
    CHECK(g[0].event == CHA_EV_TOR_OCCUPANCY && g[0].umask == TOR_UMASK_IPQ,
          "rs_ipq slot 0 is TOR_OCCUPANCY.IPQ");
    CHECK(g[1].event == CHA_EV_TOR_INSERTS && g[1].umask == TOR_UMASK_IPQ,
          "rs_ipq slot 1 is TOR_INSERTS.IPQ");
    CHECK(g[2].event == CHA_EV_TOR_INSERTS && g[2].umask == TOR_UMASK_IA,
          "rs_ipq slot 2 is TOR_INSERTS.IA");
    CHECK(g[3].event == CHA_EV_SNOOPS_SENT
              && g[3].umask == SNOOPS_SENT_PMON_UMASK_ALL_MASK,
          "rs_ipq slot 3 is SNOOPS_SENT.ALL");
    const cha_mon_evt_t *c = BW_PMON_GROUPS[BW_PMON_TOR_CXL_IA];
    CHECK(!strcmp(BW_PMON_GROUP_NAMES[BW_PMON_TOR_CXL_IA], "tor_cxl_ia"),
          "tor_cxl_ia name");
    CHECK(c[0].event == CHA_EV_TOR_OCCUPANCY && c[0].umask == TOR_UMASK_IA
              && c[0].umask_ext == TEST_TOR_EXT(TOR_XTRA_IA),
          "tor_cxl_ia slot 0 is TOR_OCCUPANCY.IA");
    CHECK(c[1].event == CHA_EV_TOR_INSERTS
              && c[1].umask_ext == TEST_TOR_EXT(TOR_XTRA_IA),
          "tor_cxl_ia slot 1 is the unfiltered IA inserts");
    CHECK(c[2].umask_ext == TEST_TOR_EXT(TOR_XTRA_CXL_MEM_ACC),
          "tor_cxl_ia slot 2 carries the CXL_MEM_ACC bit");
    CHECK((c[2].umask_ext ^ c[1].umask_ext)
              == TEST_TOR_EXT(1ULL << TOR_XTRA_CXL_MEM_ACC_BIT),
          "the A/B pair differs by xtra bit 28 only");
    CHECK(c[3].umask_ext == TEST_TOR_EXT(TOR_XTRA_IA_MISS_DRD),
          "tor_cxl_ia slot 3 is IA_MISS_DRD");
    CHECK(bw_pmon_sfb_tid_role(BW_PMON_RS_IPQ) == BW_PMON_TID_NONE
              && bw_pmon_sfb_tid_role(BW_PMON_TOR_CXL_IA) == BW_PMON_TID_NONE,
          "neither rsf group is tid-filtered");
    CHECK(!bw_pmon_sfb_is_census(BW_PMON_RS_IPQ)
              && !bw_pmon_sfb_is_census(BW_PMON_TOR_CXL_IA),
          "neither rsf group is a CMS census");
    /* ntw_nail (ds 2026-09-05 s5) appended BW_PMON_DIR after the two rsf
     * groups: four plain directory counts, no occupancy, no tid, no census. */
    CHECK(BW_PMON_DIR == BW_PMON_TOR_CXL_IA + 1, "dir follows tor_cxl_ia");
    CHECK(BW_PMON_DIR == 116, "the dir group id moved");
    CHECK(strcmp(BW_PMON_GROUP_NAMES[BW_PMON_DIR], "dir") == 0, "the dir group is named dir");
    const cha_mon_evt_t *d = BW_PMON_GROUPS[BW_PMON_DIR];
    CHECK(d[0].event == CHA_EV_DIR_LOOKUP && d[0].umask == UM_DIR_LOOKUP_SNP,
          "dir slot 0 is DIR_LOOKUP.SNP");
    CHECK(d[1].event == CHA_EV_DIR_LOOKUP && d[1].umask == UM_DIR_LOOKUP_NO_SNP,
          "dir slot 1 is DIR_LOOKUP.NO_SNP");
    CHECK(d[2].event == CHA_EV_DIR_UPDATE && d[2].umask == UM_DIR_UPDATE_HA,
          "dir slot 2 is DIR_UPDATE.HA");
    CHECK(d[3].event == CHA_EV_DIR_UPDATE && d[3].umask == UM_DIR_UPDATE_TOR,
          "dir slot 3 is DIR_UPDATE.TOR");
    CHECK(bw_pmon_sfb_tid_role(BW_PMON_DIR) == BW_PMON_TID_NONE
              && !bw_pmon_sfb_is_census(BW_PMON_DIR),
          "the dir group is neither tid-filtered nor a CMS census");
}

/* ---- llc_counter_smoke (ds 2026-09-11-llc-counter-smoke s5.2, s8) ------ */

/* bw_pmon.c's shift for the LLC_LOOKUP xtra, spelled out for the same reason
 * TEST_TOR_EXT is: a shared macro would make a wrong table and a wrong test
 * agree. */
#define TEST_LLC_EXT(xtra) (((uint64_t)(xtra)) << 32)

/* THE LLC_LOOKUP AND RULE, OVER EVERY GROUP.  Table 2-74: "The Request field
 * will be ANDed with State and HOM fields", and p94: without a state the
 * event "will count nothing".  So a slot with a zero state umask, or no
 * request-type, source or home bit in its xtra, reads a silent zero that
 * looks like "this never happens".  Rule (c) of the smoke ds. */
static void test_llc_lookup_fields(void)
{
    for (int g = 0; g < BW_PMON_NGROUPS; g++)
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][slot];
            if (!e->name || e->event != CHA_EV_LLC_LOOKUP) continue;
            uint64_t x = e->umask_ext >> 32;
            CHECK(e->umask != 0, "group %d (%s) slot %d: LLC_LOOKUP with no "
                  "state bit counts nothing", g, BW_PMON_GROUP_NAMES[g], slot);
            CHECK((e->umask_ext & 0xFFFFFFFFULL) == 0,
                  "group %d (%s) slot %d: xtra is not shifted by 32", g,
                  BW_PMON_GROUP_NAMES[g], slot);
            CHECK(x & 0x003F, "group %d (%s) slot %d: no request-type bit "
                  "(b32..b37)", g, BW_PMON_GROUP_NAMES[g], slot);
            CHECK(x & 0x07C0, "group %d (%s) slot %d: no source bit "
                  "(b38..b42)", g, BW_PMON_GROUP_NAMES[g], slot);
            CHECK(x & 0x1800, "group %d (%s) slot %d: no home bit "
                  "(b43/b44)", g, BW_PMON_GROUP_NAMES[g], slot);
        }
}

/* LLC_VICTIMS, OVER EVERY GROUP.  Table 2-90 puts the homing qualifier in the
 * xtra (LOCAL_ONLY 0x20, REMOTE_ONLY 0x80).  A stale nonzero xtra turns ALL
 * into LOCAL_ALL or REMOTE_ALL with no error, so the only legal xtras are 0
 * and exactly those two.  Rule (b) of the smoke ds. */
static void test_llc_victims_xtra(void)
{
    for (int g = 0; g < BW_PMON_NGROUPS; g++)
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][slot];
            if (!e->name || e->event != CHA_EV_LLC_VICTIMS) continue;
            CHECK(e->umask_ext == 0 || e->umask_ext == (0x20ULL << 32)
                      || e->umask_ext == (0x80ULL << 32),
                  "group %d (%s) slot %d: LLC_VICTIMS xtra 0x%llx is neither "
                  "0, LOCAL_ONLY nor REMOTE_ONLY", g, BW_PMON_GROUP_NAMES[g],
                  slot, (unsigned long long)(e->umask_ext >> 32));
            if (e->umask_ext)
                CHECK(e->umask & 0x0F, "group %d (%s) slot %d: a homing "
                      "qualifier with no state bit", g, BW_PMON_GROUP_NAMES[g],
                      slot);
        }
}

/* The twelve groups, pinned by ENCODING and by NAME.  The encodings below are
 * typed from the uncore guide's tables, not from plat_msr.h, so a wrong macro
 * fails here instead of agreeing with itself.  The slot names are the
 * vocabulary of both 2026-09-11 ds documents and of verdict.csv. */
static void test_llc_smoke_groups(void)
{
    static const struct {
        int g; const char *name; const char *slot[4];
        uint8_t ev[4]; uint8_t um[4]; uint64_t ext[4];
    } T[] = {
        { BW_PMON_LLC_WR_STATE, "llc_wr_state",
          { "llc_wr_any", "llc_wr_miss", "llc_wr_m", "llc_wr_es" },
          { 0x34, 0x34, 0x34, 0x34 }, { 0xFF, 0x01, 0x40, 0x30 },
          { TEST_LLC_EXT(0x1FC2), TEST_LLC_EXT(0x1FC2), TEST_LLC_EXT(0x1FC2),
            TEST_LLC_EXT(0x1FC2) } },
        { BW_PMON_LLC_WR_SRC, "llc_wr_src",
          { "llc_wr_local", "llc_wr_rnosnp", "llc_wr_rsnp",
            "llc_wr_manual_local" },
          { 0x34, 0x34, 0x34, 0x34 }, { 0xFF, 0xFF, 0xFF, 0xFF },
          { TEST_LLC_EXT(0x1842), TEST_LLC_EXT(0x1C02), TEST_LLC_EXT(0x1A02),
            TEST_LLC_EXT(0x0842) } },
        { BW_PMON_LLC_REQ_CLASS, "llc_req_class",
          { "llc_drd_any", "llc_rfo_any", "llc_flush_any", "llc_crd_any" },
          { 0x34, 0x34, 0x34, 0x34 }, { 0xFF, 0xFF, 0xFF, 0xFF },
          { TEST_LLC_EXT(0x1FC1), TEST_LLC_EXT(0x1FC8), TEST_LLC_EXT(0x1FC4),
            TEST_LLC_EXT(0x1FD0) } },
        { BW_PMON_LLC_MISS_CLASS, "llc_miss_class",
          { "llc_miss_all", "llc_drd_miss", "llc_rfo_miss", "llc_wr_miss2" },
          { 0x34, 0x34, 0x34, 0x34 }, { 0x01, 0x01, 0x01, 0x01 },
          { TEST_LLC_EXT(0x1FE0), TEST_LLC_EXT(0x1FC1), TEST_LLC_EXT(0x1FC8),
            TEST_LLC_EXT(0x1FC2) } },
        { BW_PMON_LLC_VICTIMS_STATE, "llc_victims_state",
          { "llc_vic_m", "llc_vic_e", "llc_vic_s", "llc_vic_all" },
          { 0x37, 0x37, 0x37, 0x37 }, { 0x01, 0x02, 0x04, 0x0F },
          { 0, 0, 0, 0 } },
        { BW_PMON_LLC_VICTIMS_SRC, "llc_victims_src",
          { "llc_vic_ia", "llc_vic_io", "llc_vic_local", "llc_vic_remote" },
          { 0x37, 0x37, 0x37, 0x37 }, { 0x20, 0x10, 0x0F, 0x0F },
          { 0, 0, 0x20ULL << 32, 0x80ULL << 32 } },
        /* 0xCC27FF = IA_WBMTOI, Table 2-124 sheet 6 p121; 0xC001FF = ALL. */
        { BW_PMON_WB_PUSH, "wb_push",
          { "wbpush_llc", "wbpush_mem", "tor_ins_ia_wbmtoi", "tor_ins_all" },
          { 0x56, 0x56, 0x35, 0x35 }, { 0x01, 0x02, 0x01, 0xFF },
          { 0, 0, TEST_TOR_EXT(0xCC27FF), TEST_TOR_EXT(0xC001FF) } },
        { BW_PMON_HA_MISC, "ha_misc",
          { "misc_rspi_fse", "misc_wc_alias", "misc_rfo_hit_s",
            "misc_cv0_pref" },
          { 0x39, 0x39, 0x39, 0x39 }, { 0x01, 0x02, 0x08, 0x30 },
          { 0, 0, 0, 0 } },
        { BW_PMON_MISC2_LLC, "misc2_llc",
          { "misc2_rmw_llc_cv", "misc2_gotrk_ins", "misc2_gotrck_in",
            "misc2_gt1_akc" },
          { 0x6A, 0x6A, 0x6A, 0x6A }, { 0x10, 0x01, 0x02, 0x20 },
          { 0, 0, 0, 0 } },
        /* LLCVictim 0x031 (Table 3-2 p347): 0xC001FF | 0x600 | 0x031 << 11
         * = 0xC18FFF.  Victim 0x01B: 0xC001FF | 0x600 | 0x01B << 11 =
         * 0xC0DFFF. */
        { BW_PMON_TOR_EVICT_AB, "tor_evict_ab",
          { "tor_occ_evict", "tor_ins_evict_nf", "tor_ins_evict_x0",
            "tor_ins_llcvictim" },
          { 0x36, 0x35, 0x35, 0x35 }, { 0x02, 0x02, 0x02, 0xFF },
          { TEST_TOR_EXT(0xC001FF), TEST_TOR_EXT(0xC001FF), 0,
            TEST_TOR_EXT(0xC18FFF) } },
        { BW_PMON_TOR_VICTIM_OPC, "tor_victim_opc",
          { "tor_ins_victim", "tor_ins_evict_llcv", "tor_ins_llcvictim2",
            "tor_ins_all2" },
          { 0x35, 0x35, 0x35, 0x35 }, { 0xFF, 0x02, 0xFF, 0xFF },
          { TEST_TOR_EXT(0xC0DFFF), TEST_TOR_EXT(0xC18FFF),
            TEST_TOR_EXT(0xC18FFF), TEST_TOR_EXT(0xC001FF) } },
        { BW_PMON_HITME_WB, "hitme_wb",
          { "hitme_lk_read", "hitme_lk_write", "hitme_hit_wbmtoe",
            "hitme_hit_wbmtoi_s" },
          { 0x5E, 0x5E, 0x5F, 0x5F }, { 0x01, 0x02, 0x08, 0x10 },
          { 0, 0, 0, 0 } },
    };
    const int n = (int)(sizeof T / sizeof T[0]);

    /* Append-only ids: the runner and verdict.csv name groups by number. */
    CHECK(n == 12, "the smoke has twelve new groups, not %d", n);
    CHECK(BW_PMON_LLC_WR_STATE == 117 && BW_PMON_HITME_WB == 128,
          "the llc_counter_smoke group ids moved");
    CHECK(BW_PMON_NGROUPS == 129, "NGROUPS follows hitme_wb");
    for (int i = 0; i < n; i++) {
        const int g = T[i].g;
        CHECK(g == 117 + i, "%s is group %d, not %d", T[i].name, g, 117 + i);
        CHECK(!strcmp(BW_PMON_GROUP_NAMES[g], T[i].name),
              "group %d is named %s, not %s", g, BW_PMON_GROUP_NAMES[g],
              T[i].name);
        for (int s = 0; s < 4; s++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][s];
            CHECK(e->name && !strcmp(e->name, T[i].slot[s]),
                  "%s slot %d is named %s, not %s", T[i].name, s,
                  e->name ? e->name : "(null)", T[i].slot[s]);
            CHECK(e->event == T[i].ev[s], "%s.%s: event 0x%02x, not 0x%02x",
                  T[i].name, T[i].slot[s], e->event, T[i].ev[s]);
            CHECK(e->umask == T[i].um[s], "%s.%s: umask 0x%02x, not 0x%02x",
                  T[i].name, T[i].slot[s], e->umask, T[i].um[s]);
            CHECK(e->umask_ext == T[i].ext[s],
                  "%s.%s: umask_ext 0x%llx, not 0x%llx", T[i].name,
                  T[i].slot[s], (unsigned long long)e->umask_ext,
                  (unsigned long long)T[i].ext[s]);
        }
        CHECK(!bw_pmon_sfb_pass(g), "%s claims an ldir_sf_busy pass", T[i].name);
        CHECK(bw_pmon_sfb_tid_role(g) == BW_PMON_TID_NONE,
              "%s carries a tid role", T[i].name);
        CHECK(!bw_pmon_sfb_is_census(g) && !bw_pmon_sfb_is_undoc(g)
                  && !bw_pmon_sfb_is_home_only(g),
              "%s mis-classified", T[i].name);
    }
    /* The macros must spell the guide's values (the other direction). */
    CHECK(TOR_XTRA_ISMQ_LLCVICTIM == 0xC18FFFULL, "TOR_XTRA_ISMQ_LLCVICTIM");
    CHECK(TOR_XTRA_ISMQ_VICTIM == 0xC0DFFFULL, "TOR_XTRA_ISMQ_VICTIM");
    CHECK(TOR_XTRA_IA_WBMTOI == 0xCC27FFULL, "TOR_XTRA_IA_WBMTOI");
    CHECK(LLC_XTRA_WR_ALL == 0x1FC2ULL && LLC_XTRA_ANY_ALL == 0x1FE0ULL
              && LLC_XTRA_DRD_ALL == 0x1FC1ULL && LLC_XTRA_RFO_ALL == 0x1FC8ULL
              && LLC_XTRA_FLUSH_ALL == 0x1FC4ULL
              && LLC_XTRA_CRD_ALL == 0x1FD0ULL,
          "an LLC_XTRA_*_ALL macro drifted from Table 2-89");
    CHECK(LLC_XTRA_WRITE_LOCAL == 0x842ULL && LLC_XTRA_WRITE_REMOTE == 0x17C2ULL,
          "the guide's WRITE_LOCAL / WRITE_REMOTE drifted");
    /* The two cross-checks are only cross-checks if the encodings are the
     * same bytes (ds s5.2 G4, s5.3 G4). */
    CHECK(!memcmp(&BW_PMON_GROUPS[BW_PMON_LLC_MISS_CLASS][3].event,
                  &BW_PMON_GROUPS[BW_PMON_LLC_WR_STATE][1].event, 1)
              && BW_PMON_GROUPS[BW_PMON_LLC_MISS_CLASS][3].umask
                     == BW_PMON_GROUPS[BW_PMON_LLC_WR_STATE][1].umask
              && BW_PMON_GROUPS[BW_PMON_LLC_MISS_CLASS][3].umask_ext
                     == BW_PMON_GROUPS[BW_PMON_LLC_WR_STATE][1].umask_ext,
          "llc_wr_miss2 is not llc_wr_miss's encoding");
    CHECK(BW_PMON_GROUPS[BW_PMON_TOR_VICTIM_OPC][2].umask
              == BW_PMON_GROUPS[BW_PMON_TOR_EVICT_AB][3].umask
              && BW_PMON_GROUPS[BW_PMON_TOR_VICTIM_OPC][2].umask_ext
                     == BW_PMON_GROUPS[BW_PMON_TOR_EVICT_AB][3].umask_ext,
          "tor_ins_llcvictim2 is not tor_ins_llcvictim's encoding");
    /* A named-column-empty group must still map VALID (test_map_defaults
     * checks that for every group; this names the twelve). */
    {
        double net[CHA_MON_MAX_SOCKETS][CHA_MON_MAX_EVENTS];
        bw_pmon_res_t r;
        memset(net, 0, sizeof net);
        for (int i = 0; i < n; i++) {
            bw_pmon_map(T[i].g, net, 2, &r);
            CHECK(r.valid && r.tor_inserts < 0.0 && r.sf_lookup < 0.0,
                  "%s must map valid and fill no named column", T[i].name);
        }
    }
}

int main(void)
{
    test_llc_lookup_fields();
    test_llc_victims_xtra();
    test_llc_smoke_groups();
    test_occupancy_slot_rule();
    test_selfload_groups();
    test_qchain_groups();
    test_store_vcore_set();
    test_names();
    test_rsf_groups();
    test_sfb_passes();
    test_map_defaults();
    printf("bw_pmon_group_test: %s (%d failures)\n",
           fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
