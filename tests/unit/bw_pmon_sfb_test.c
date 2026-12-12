/**
 * File: tests/unit/bw_pmon_sfb_test.c
 * Author: Peichen Guo
 * Description:
 *   The v2.3 QUEUE CENSUS group table's structural rules (ds
 *   doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md §8).
 *
 *   Its sibling tests/unit/bw_pmon_group_test.c pins the rules that hold for
 *   every group in bw_pmon.c. This file pins the ones that are specific to the
 *   thirty-one groups the census added, and each of them guards a failure that
 *   is SILENT on hardware:
 *
 *   1. THE CMS SLOT POLICY.  The uncore guide leaves the "Ctrs" column blank
 *      for every CMS event, so unlike TOR_OCCUPANCY we do not KNOW that a mesh
 *      occupancy event is counter-0-only. The policy adopted (plat_msr.h) is
 *      to behave as if it were, because the cost of being wrong in that
 *      direction is one wasted slot and the cost of being wrong in the other
 *      is a residency of exactly zero in a column labelled cycles. The one
 *      group exempt is `sfb_cms_slot_ab`, which exists to TEST the policy.
 *
 *   2. THE Q-D DENOMINATOR.  Counter 3 of the three opcode passes must be the
 *      UNFILTERED TOR_INSERTS.RRQ. A TOR opcode filter does not match a PRQ
 *      entry, and on counter 3 it manufactures a hit
 *      (project_tor_inserts_prq_non_iosf) -- so a filtered event parked there
 *      returns a number that is plausible and wrong. Keeping ctr3 unfiltered
 *      makes that trap unreachable and gives every filtered slot a same-window
 *      denominator.
 *
 *   3. ONE TID PER GROUP.  ds §5: "a pass is either all-tid or no-tid, and one
 *      tid value". Here that is a property of the API rather than the table --
 *      plat_cha_program_tid() takes ONE tid for the whole group -- so what
 *      this file pins is that exactly the three groups the ds names carry a
 *      tid role, and that a device-side group never does (the guide publishes
 *      no Core-ID encoding for a non-iA source; plat_msr.h).
 *
 *   4. THE PASS MAP.  Injective apart from pass 11's two queue flavours, and
 *      the census/home-only/undocumented predicates agree with it.
 *
 *   NO ROOT, NO FPGA, NO COUNTERS. Everything here reads the static table.
 */
#include <stdio.h>
#include <string.h>

#include "bandwidth/bw_pmon.h"
#include "platform/plat_msr.h"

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

/* The CHA occupancy events, whose counter-0-only restriction IS documented
 * (Table 2-76: RxC_OCCUPANCY 0x11 and TOR_OCCUPANCY 0x36 are the only two CHA
 * events with Ctrs = 0). */
static int is_cha_occupancy(uint8_t ev)
{
    return ev == CHA_EV_TOR_OCCUPANCY || ev == CHA_EV_RxC_OCCUPANCY;
}

/* The CMS occupancy-class events. Their restriction is NOT documented -- this
 * list is the policy, not a manual fact, and `sfb_cms_slot_ab` is the group
 * that tests it. */
static int is_cms_occupancy(uint8_t ev)
{
    switch (ev) {
    case CMS_EV_RxR_OCCUPANCY:
    case CMS_EV_TxR_HORZ_OCCUPANCY:
    case CMS_EV_TxR_VERT_OCCUPANCY0:
    case CMS_EV_TxR_VERT_OCCUPANCY1:
    case CMS_EV_AG0_AD_CRD_OCCUPANCY0:
    case CMS_EV_AG0_AD_CRD_OCCUPANCY1:
    case CMS_EV_AG0_BL_CRD_OCCUPANCY0:
    case CMS_EV_AG0_BL_CRD_OCCUPANCY1:
    case CMS_EV_AG1_AD_CRD_OCCUPANCY0:
    case CMS_EV_AG1_AD_CRD_OCCUPANCY1:
    case CMS_EV_AG1_BL_CRD_OCCUPANCY0:
    case CMS_EV_AG1_BL_CRD_OCCUPANCY1: return 1;
    default:                           return 0;
    }
}


/* Every group this file owns: pass 6 and up. */
static int is_v23(int g)
{
    const int p = bw_pmon_sfb_pass((bw_pmon_group_t)g);
    return p >= 6;
}

static void test_pass_map(void)
{
    /* The census covers passes 6..42 with no gap: a missing pass would make
     * --pmon-passes silently refuse a number the ds tells an operator to run.
     * 36 and 37 are the v2.4 egress patch (ds 2026-08-26 §3.1-3.2); 38 is its
     * patch two, the probe's own wait in CHA X's IRQ (egress ds §13.2); 39-42
     * are v2.5's attribution split (attribution ds §3.2). */
    for (int p = 6; p <= 42; p++) {
        int seen = 0;
        for (int g = 0; g < BW_PMON_NGROUPS; g++)
            if (bw_pmon_sfb_pass((bw_pmon_group_t)g) == p) seen++;
        if (p == 11)
            CHECK(seen == 2, "pass 11 must have both queue flavours, saw %d",
                  seen);
        else
            CHECK(seen == 1, "pass %d is carried by %d groups, want 1", p, seen);
    }
    /* Pass 5 still has no group: it reuses pass 1's, aimed at the other queue. */
    for (int g = 0; g < BW_PMON_NGROUPS; g++)
        CHECK(bw_pmon_sfb_pass((bw_pmon_group_t)g) != 5,
              "group %d claims pass 5, which has no group of its own", g);

    /* The predicates must agree with the pass numbers rather than drift. */
    CHECK(bw_pmon_sfb_is_census(BW_PMON_SFB_CMS_DISTRESS), "distress is census");
    CHECK(bw_pmon_sfb_is_census(BW_PMON_SFB_CMS_SLOT_AB), "the A/B is census");
    CHECK(!bw_pmon_sfb_is_census(BW_PMON_SFB_OWN_TOR), "a tid pass is not");
    CHECK(!bw_pmon_sfb_is_census(BW_PMON_SFB_HOME_GO), "a Q-D pass is not");
    /* v2.4: 37 is a CMS box and IS a census; 36 is CHA-internal and is not.
     * Getting either backwards costs a whole campaign -- a census pass read
     * as two CHAs throws away 30 rows per cell, and a CHA pass read as a
     * census writes 32 identical rows and hides that fact. */
    CHECK(bw_pmon_sfb_is_census(BW_PMON_SFB_CMS_TX_V_AG),
          "pass 37 is a CMS group, so it is a census");
    CHECK(!bw_pmon_sfb_is_census(BW_PMON_SFB_HOME_PATH),
          "pass 36 counts CHA internals, not a mesh stop");
    CHECK(!bw_pmon_sfb_is_home_only(BW_PMON_SFB_HOME_PATH),
          "pass 36 carries no opcode filter, so it is legal on either hop");
    CHECK(bw_pmon_sfb_is_home_only(BW_PMON_SFB_RRQ_OPC_CUR), "opc is home-only");
    CHECK(bw_pmon_sfb_is_home_only(BW_PMON_SFB_HOME_GO), "home_go is home-only");
    CHECK(!bw_pmon_sfb_is_home_only(BW_PMON_SFB_TORQ_REMOTE2),
          "pass 14 is NOT home-only -- it carries no opcode filter, so it is "
          "legal on either hop");
    CHECK(bw_pmon_sfb_is_undoc(BW_PMON_SFB_RXC_OCC_IRQ)
              && bw_pmon_sfb_is_undoc(BW_PMON_SFB_RXC_OCC_PRQ),
          "pass 11 is a quarantined one");
    /* Pass 38 is pass 11's slot 0 under pass 6's tid, so it inherits the
     * quarantine (egress ds §13.2).  The list stays CLOSED: any other group
     * that starts programming an undocumented primary reading must be added
     * here on purpose, not discovered in a campaign. */
    CHECK(bw_pmon_sfb_is_undoc(BW_PMON_SFB_OWN_IRQ_OCC),
          "pass 38 carries the same undocumented IRQ occupancy");
    /* And the host self-load ladder's irq_own, which programs pass 38's
     * occupancy umask under its own tid (ds 2026-09-03 host-selfload-threads
     * section 4.2).  Added ON PURPOSE, which is what "closed list" means. */
    CHECK(bw_pmon_sfb_is_undoc(BW_PMON_IRQ_OWN),
          "irq_own carries the same undocumented IRQ occupancy");
    for (int g = 0; g < BW_PMON_NGROUPS; g++)
        if (g != BW_PMON_SFB_RXC_OCC_IRQ && g != BW_PMON_SFB_RXC_OCC_PRQ
            && g != BW_PMON_SFB_OWN_IRQ_OCC && g != BW_PMON_IRQ_OWN)
            CHECK(!bw_pmon_sfb_is_undoc((bw_pmon_group_t)g),
                  "group %d (%s) must not be quarantined", g,
                  BW_PMON_GROUP_NAMES[g]);
}

static void test_slot_rules(void)
{
    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        if (!is_v23(g)) continue;
        int ncha = 0, ncms = 0;
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][slot];
            if (!e->name || !e->name[0]) continue;
            if (is_cha_occupancy(e->event)) {
                ncha++;
                CHECK(slot == 0,
                      "group %d (%s): %s is counter-0-only and sits in slot %d "
                      "-- it will read 0", g, BW_PMON_GROUP_NAMES[g], e->name,
                      slot);
            }
            if (is_cms_occupancy(e->event)) {
                ncms++;
                if (g != BW_PMON_SFB_CMS_SLOT_AB)
                    CHECK(slot == 0,
                          "group %d (%s): CMS occupancy %s is in slot %d; the "
                          "restriction is undocumented so the policy is slot 0 "
                          "(sfb_cms_slot_ab is the only group allowed to test "
                          "it)", g, BW_PMON_GROUP_NAMES[g], e->name, slot);
            }
        }
        if (g == BW_PMON_SFB_CMS_SLOT_AB) {
            /* The A/B must actually BE an A/B: two occupancies, neither in
             * slot 0, each with its own inserts twin so an aliased read cannot
             * masquerade as a passing test. */
            CHECK(ncms == 2, "the slot A/B carries %d CMS occupancies, want 2",
                  ncms);
            CHECK(!is_cms_occupancy(BW_PMON_GROUPS[g][0].event),
                  "slot 0 of the A/B must NOT be an occupancy, or the test "
                  "compares an occupancy against itself");
            CHECK(is_cms_occupancy(BW_PMON_GROUPS[g][1].event)
                      && is_cms_occupancy(BW_PMON_GROUPS[g][3].event),
                  "the A/B puts its two occupancies in slots 1 and 3");
            continue;
        }
        CHECK(ncha + ncms <= 1,
              "group %d (%s) carries %d occupancy events; all but slot 0 are "
              "at risk of reading 0", g, BW_PMON_GROUP_NAMES[g], ncha + ncms);
    }
}

/* THE VERTICAL-AGENT RULE (egress ds 2026-08-26 §3.1, gate G-AB).
 *
 * A CMS stop has two agents and nothing published says which one a core
 * injects on.  Two rules keep a vertical-egress reading from being silently
 * half-blind, and both are here because both failures read as a clean zero on
 * hardware:
 *   1. pass 21 must select BOTH agents on every slot.  Any slot programmed on
 *      one agent could read zero for a saturated tile.
 *   2. pass 37 must be a real split -- the same event on AG0 and on AG1 --
 *      or it cannot identify the agent it exists to identify. */
static void test_vert_agents(void)
{
    for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
        const cha_mon_evt_t *e = &BW_PMON_GROUPS[BW_PMON_SFB_CMS_TX_V][slot];
        if (!e->name || !e->name[0]) continue;
        CHECK((e->umask & UM_CMS_VERT_AD_AG0) && (e->umask & UM_CMS_VERT_AD_AG1),
              "sfb_cms_tx_v slot %d (%s) has umask 0x%02x: it must carry BOTH "
              "vertical AD agents (0x%02x), or a tile whose core injects on "
              "the other one reads a flat zero", slot, e->name,
              (unsigned)e->umask, (unsigned)UM_CMS_VERT_AD_ALL);
    }
    /* The DATA egress carries the same rule for the same reason: a BL_AG0-only
     * slot reads zero for a tile whose data returns on agent 1, and a zero on a
     * data-return counter reads as "the data leg is not the wait".  Only the
     * VERTICAL slots are checked -- the horizontal ones use the RxR/HORZ family
     * table, where 0x44 decomposes as BL_CRD | BL_UNCRD rather than by agent. */
    for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
        const cha_mon_evt_t *e = &BW_PMON_GROUPS[BW_PMON_SFB_CMS_TX_BL][slot];
        if (!e->name || !e->name[0]) continue;
        if (e->event != CMS_EV_TxR_VERT_INSERTS0
            && e->event != CMS_EV_TxR_VERT_CYCLES_FULL0
            && e->event != CMS_EV_TxR_VERT_OCCUPANCY0
            && e->event != CMS_EV_TxR_VERT_STARVED0) continue;
        CHECK((e->umask & UM_CMS_VERT_BL_AG0) && (e->umask & UM_CMS_VERT_BL_AG1),
              "sfb_cms_tx_bl slot %d (%s) has umask 0x%02x: a VERTICAL BL slot "
              "must carry both agents (0x%02x)", slot, e->name,
              (unsigned)e->umask, (unsigned)UM_CMS_VERT_BL_ALL);
    }
    int ag0 = 0, ag1 = 0;
    for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
        const cha_mon_evt_t *e = &BW_PMON_GROUPS[BW_PMON_SFB_CMS_TX_V_AG][slot];
        if (!e->name || !e->name[0]) continue;
        CHECK(e->umask == UM_CMS_VERT_AD_AG0 || e->umask == UM_CMS_VERT_AD_AG1,
              "sfb_cms_tx_v_ag slot %d (%s) has umask 0x%02x: every slot of "
              "the split must name exactly ONE agent", slot, e->name,
              (unsigned)e->umask);
        if (e->umask == UM_CMS_VERT_AD_AG0) ag0++;
        if (e->umask == UM_CMS_VERT_AD_AG1) ag1++;
    }
    CHECK(ag0 == 2 && ag1 == 2,
          "sfb_cms_tx_v_ag carries %d AG0 and %d AG1 slots, want 2 and 2 -- "
          "the split is two events measured on each agent", ag0, ag1);
    for (int slot = 0; slot + 1 < CHA_MON_MAX_EVENTS; slot += 2) {
        const cha_mon_evt_t *a = &BW_PMON_GROUPS[BW_PMON_SFB_CMS_TX_V_AG][slot];
        const cha_mon_evt_t *b = &BW_PMON_GROUPS[BW_PMON_SFB_CMS_TX_V_AG][slot + 1];
        CHECK(a->event == b->event,
              "sfb_cms_tx_v_ag slots %d/%d are events 0x%02x and 0x%02x: the "
              "pair must be ONE event on the two agents", slot, slot + 1,
              (unsigned)a->event, (unsigned)b->event);
    }
}

/* PASS 36's CLOSURE PAIRS (egress ds §3.2, §5 "pass 36 自检").  The group is
 * only readable because two of its slots close against counters measured in
 * the same cell: DIR_UPDATE.HA + .TOR must reconstruct pass 4's DIR_UPDATE.ANY,
 * and the data-less responses complete pass 15's data-carrying ones.  Both
 * checks are arithmetic on the rig; what is checkable here is that the umasks
 * are the disjoint halves they are read as. */
static void test_home_path_umasks(void)
{
    const cha_mon_evt_t *g = BW_PMON_GROUPS[BW_PMON_SFB_HOME_PATH];
    int ha = -1, tor = -1, rsp = -1;
    for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
        if (!g[slot].name || !g[slot].name[0]) continue;
        if (g[slot].event == CHA_EV_DIR_UPDATE) {
            if (g[slot].umask == UM_DIR_UPDATE_HA)  ha  = slot;
            if (g[slot].umask == UM_DIR_UPDATE_TOR) tor = slot;
        }
        if (g[slot].event == CHA_EV_SNOOP_RESP_LOCAL) rsp = slot;
    }
    CHECK(ha >= 0 && tor >= 0,
          "sfb_home_path must carry DIR_UPDATE on BOTH pipelines: the reading "
          "is which one wrote the directory, so one of them alone says nothing");
    if (ha >= 0 && tor >= 0)
        CHECK((g[ha].umask | g[tor].umask) == UM_DIR_UPDATE_ANY,
              "DIR_UPDATE.HA | .TOR = 0x%02x, want DIR_UPDATE.ANY (0x%02x) -- "
              "the two slots must close against pass 4's ANY in the same cell",
              (unsigned)(g[ha].umask | g[tor].umask), (unsigned)UM_DIR_UPDATE_ANY);
    CHECK(rsp >= 0 && g[rsp].umask == (UM_SNOOP_RESP_RSPI | UM_SNOOP_RESP_RSPS),
          "sfb_home_path's snoop-response slot must be RSPI|RSPS -- the "
          "DATA-LESS half that pass 15 deliberately leaves out");
    if (rsp >= 0)
        CHECK((g[rsp].umask
               & BW_PMON_GROUPS[BW_PMON_SFB_SNOOP2][2].umask) == 0,
              "pass 36's response slot overlaps pass 15's: the two are read as "
              "disjoint halves of SNOOPS_SENT.LOCAL and double-counting would "
              "break that sum");
}

static void test_qd_denominator(void)
{
    const int OPC[] = { BW_PMON_SFB_RRQ_OPC_CUR, BW_PMON_SFB_RRQ_OPC_DATA,
                        BW_PMON_SFB_RRQ_OPC_MIG };
    const uint64_t nofilt = (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT;
    for (size_t i = 0; i < sizeof OPC / sizeof OPC[0]; i++) {
        const cha_mon_evt_t *gr = BW_PMON_GROUPS[OPC[i]];
        const char *nm = BW_PMON_GROUP_NAMES[OPC[i]];
        CHECK(gr[3].event == CHA_EV_TOR_INSERTS && gr[3].umask == TOR_UMASK_RRQ
                  && gr[3].umask_ext == nofilt,
              "%s slot 3 must be the UNFILTERED TOR_INSERTS.RRQ denominator "
              "(an opcode filter on counter 3 fakes a hit)", nm);
        /* Slot 0 is the residency being explained, and it is the same event in
         * all six Q-D groups so the wait and the discriminator share a window. */
        CHECK(gr[0].event == CHA_EV_TOR_OCCUPANCY
                  && gr[0].umask == TOR_UMASK_RRQ,
              "%s slot 0 must be TOR_OCCUPANCY.RRQ", nm);
        /* Slots 0-2 must all carry a real opcode, or the pass discriminates
         * nothing. */
        for (int slot = 0; slot < 3; slot++)
            CHECK(gr[slot].umask_ext != nofilt,
                  "%s slot %d is unfiltered -- it discriminates no opcode", nm,
                  slot);
    }
    /* The other three Q-D groups also lead with the residency. */
    const int H[] = { BW_PMON_SFB_HOME_SERVE, BW_PMON_SFB_HOME_WB,
                      BW_PMON_SFB_HOME_GO };
    for (size_t i = 0; i < sizeof H / sizeof H[0]; i++)
        CHECK(BW_PMON_GROUPS[H[i]][0].event == CHA_EV_TOR_OCCUPANCY
                  && BW_PMON_GROUPS[H[i]][0].umask == TOR_UMASK_RRQ
                  && BW_PMON_GROUPS[H[i]][0].umask_ext == nofilt,
              "%s slot 0 must be the unfiltered TOR_OCCUPANCY.RRQ",
              BW_PMON_GROUP_NAMES[H[i]]);
}

static void test_tid_roles(void)
{
    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        bw_pmon_tid_role_t r = bw_pmon_sfb_tid_role((bw_pmon_group_t)g);
        /* The last two are NOT ldir_sf_busy passes -- they are the host
         * self-load thread ladder's own-window pair (ds 2026-09-03
         * host-selfload-threads section 4.2).  They share this map because
         * they ask the same question of the same hardware field, and a
         * second table keyed on group id would be the tenth copy of the CHA
         * block the root CLAUDE.md warns about. */
        int want_probe = (g == BW_PMON_SFB_OWN_TOR || g == BW_PMON_SFB_OWN_REJ
                          || g == BW_PMON_SFB_OWN_IRQ_OCC
                          || g == BW_PMON_TOR_OWN || g == BW_PMON_IRQ_OWN);
        int want_press = (g == BW_PMON_SFB_OWN_PRESS);
        CHECK(r == (want_probe ? BW_PMON_TID_PROBE
                   : want_press ? BW_PMON_TID_PRESS
                                : BW_PMON_TID_NONE),
              "group %d (%s) tid role %d is not what ds §5 gives it", g,
              BW_PMON_GROUP_NAMES[g], (int)r);
        /* A tid is a CORE filter. The guide publishes no Core-ID for a non-iA
         * source, so a tid'd group must count an iA-side queue and never the
         * device's PRQ or the remote RRQ. */
        if (r == BW_PMON_TID_NONE) continue;
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][slot];
            if (!e->name || !e->name[0]) continue;
            if (e->event == CHA_EV_RxC_INSERTS)
                CHECK(e->umask == UM_RXC_INS_IRQ || e->umask == UM_RXC_INS_IRQ_REJ,
                      "%s slot %d filters a core tid onto a non-IRQ queue",
                      BW_PMON_GROUP_NAMES[g], slot);
            CHECK(e->umask != TOR_UMASK_RRQ || e->event != CHA_EV_TOR_INSERTS,
                  "%s slot %d filters a core tid onto the RRQ",
                  BW_PMON_GROUP_NAMES[g], slot);
        }
    }
}

static void test_undoc_encodings(void)
{
    /* The three encodings ds §4.7 quarantines must appear ONLY in pass 11, so
     * a run that does not ask for pass 11 cannot pick one up by accident. */
    for (int g = 0; g < BW_PMON_NGROUPS; g++)
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++)
            CHECK(BW_PMON_GROUPS[g][slot].event != CHA_EV_RxC_EXT_STARVED_UNDOC,
                  "group %d (%s) slot %d programs event 0x12, which reads "
                  "CLOCKTICKS on this part (measured 2026-08-25)", g,
                  BW_PMON_GROUP_NAMES[g], slot);
    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        if (bw_pmon_sfb_is_undoc((bw_pmon_group_t)g)) continue;
        for (int slot = 0; slot < CHA_MON_MAX_EVENTS; slot++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][slot];
            /* 0x12 is not merely undocumented, it is MEASURED to return the
             * uncore clock (plat_msr.h, 2026-08-25). No group may program it
             * -- including pass 11, which is where the A/B lived. */
            CHECK(e->event != CHA_EV_RxC_EXT_STARVED_UNDOC,
                  "group %d (%s) slot %d programs event 0x12, which reads "
                  "CLOCKTICKS on this part", g, BW_PMON_GROUP_NAMES[g], slot);
            /* The IRQ occupancy umask is undocumented but MEASURED alive,
             * and BW_PMON_INGRESS has used it since the bw-lat decomposition
             * (plat_msr.h carries the reading).  It is exempt BY NAME so that
             * a NEW group cannot pick it up silently: the PRQ twin and the
             * 0x12 event code have no such measurement behind them. */
            /* v2.5 adds two MORE earned exemptions, and they are by name for
             * the same reason: the IRQ umask has been measured alive since the
             * bw-lat decomposition, and the PRQ umask was measured alive on
             * 2026-08-26 from census block B4's own cells (qcensus plan Task
             * 0: occ/ins 13.3 and 41.7 cycles at two rungs, rising with the
             * rung, and exactly 0 wherever no device traffic reaches the CHA).
             * Both readings are written into plat_msr.h beside the macro. */
            if (e->event == CHA_EV_RxC_OCCUPANCY && g != BW_PMON_INGRESS
                && g != BW_PMON_SFB_Q_IRQ && g != BW_PMON_SFB_Q_PRQ)
                CHECK(e->umask == UM_RXC_OCC_IPQ || e->umask == UM_RXC_OCC_RRQ
                          || e->umask == UM_RXC_OCC_WBQ,
                      "group %d (%s) slot %d uses an undocumented "
                      "RxC_OCCUPANCY umask 0x%02x outside pass 11",
                      g, BW_PMON_GROUP_NAMES[g], slot, e->umask);
        }
    }
    CHECK(BW_PMON_GROUPS[BW_PMON_INGRESS][0].event == CHA_EV_RxC_OCCUPANCY
              && BW_PMON_GROUPS[BW_PMON_INGRESS][0].umask == UM_RXC_OCC_IRQ_UNDOC,
          "the BW_PMON_INGRESS exemption must stay EARNED -- if that group "
          "stops programming the IRQ occupancy umask, drop the exemption too");

    /* And pass 11's two flavours must aim at DIFFERENT queues, or the device
     * rows would re-run the host A/B and call it a device result. */
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_RXC_OCC_IRQ][0].umask
              == UM_RXC_OCC_IRQ_UNDOC,
          "the irq flavour tries the IRQ umask");
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_RXC_OCC_PRQ][0].umask
              == UM_RXC_OCC_PRQ_UNDOC,
          "the prq flavour tries the PRQ umask");
    CHECK(BW_PMON_GROUPS[BW_PMON_SFB_RXC_OCC_IRQ][1].umask == UM_RXC_INS_IRQ
              && BW_PMON_GROUPS[BW_PMON_SFB_RXC_OCC_PRQ][1].umask
                     == UM_RXC_INS_PRQ,
          "each flavour carries the DOCUMENTED insert count for its own queue "
          "-- that denominator is what makes the A/B decidable");

    /* Pass 38 carries the same undocumented IRQ-occupancy umask as pass 11,
     * so it is quarantined the same way (egress ds §13.2). */
    CHECK(bw_pmon_sfb_is_undoc(BW_PMON_SFB_OWN_IRQ_OCC),
          "pass 38's primary reading is UM_RXC_OCC_IRQ_UNDOC; it must be undoc");
    CHECK(!bw_pmon_sfb_is_census(BW_PMON_SFB_OWN_IRQ_OCC),
          "pass 38 is a tid pass, not a census");
}

/* THE 0x5D PARTITION (attribution ds §3.2).  Four of SNOOP_RESP_LOCAL's eight
 * umasks now have a counter of their own, and together with the two composite
 * readings that already existed -- FWD_ANY (0x0C, pass 15) and WB_ANY (0x30,
 * pass 32) -- every bit of the response set is covered exactly once.  Getting
 * this wrong is silent: a bit covered twice double-counts a response class in
 * a per-op sum, and a bit covered nowhere makes an absent response look like
 * "it did not happen" when it was simply never programmed. */
static void test_snoop_resp_partition(void)
{
    const int dedicated[4] = {
        BW_PMON_GROUPS[BW_PMON_SFB_RESP_A][1].umask,   /* RSPFWD   0x80 */
        BW_PMON_GROUPS[BW_PMON_SFB_RESP_A][2].umask,   /* RSPCNFLCT 0x40 */
        BW_PMON_GROUPS[BW_PMON_SFB_RESP_A][3].umask,   /* RSPI     0x01 */
        BW_PMON_GROUPS[BW_PMON_SFB_RESP_B][1].umask,   /* RSPS     0x02 */
    };
    int seen = 0;
    for (int i = 0; i < 4; i++) {
        CHECK(dedicated[i] != 0, "dedicated umask %d is empty", i);
        CHECK((dedicated[i] & (dedicated[i] - 1)) == 0,
              "dedicated umask %d (0x%02x) is not a single bit", i,
              dedicated[i]);
        CHECK((seen & dedicated[i]) == 0,
              "umask 0x%02x is programmed twice among the new dedicated slots",
              dedicated[i]);
        seen |= dedicated[i];
    }
    CHECK(seen == 0xC3, "the four new dedicated umasks are 0x%02x, want 0xC3 "
          "(RSPFWD|RSPCNFLCT|RSPI|RSPS)", seen);
    /* The remaining four bits are the two composites that were already there. */
    CHECK((seen | UM_SNOOP_RESP_FWD_ANY | UM_SNOOP_RESP_WB_ANY) == 0xFF,
          "0x5D's eight bits are not covered: 0x%02x",
          seen | UM_SNOOP_RESP_FWD_ANY | UM_SNOOP_RESP_WB_ANY);
    CHECK((seen & (UM_SNOOP_RESP_FWD_ANY | UM_SNOOP_RESP_WB_ANY)) == 0,
          "a new dedicated umask overlaps pass 15's FWD_ANY or pass 32's "
          "WB_ANY");
    /* Every 0x5D slot in passes 39/40 must actually BE a 0x5D slot. */
    const bw_pmon_group_t R[2] = { BW_PMON_SFB_RESP_A, BW_PMON_SFB_RESP_B };
    for (int i = 0; i < 2; i++)
        for (int sl = 1; sl <= 3; sl++)
            CHECK(BW_PMON_GROUPS[R[i]][sl].event == CHA_EV_SNOOP_RESP_LOCAL
                      || BW_PMON_GROUPS[R[i]][sl].event == CHA_EV_SNOOPS_SENT,
                  "%s slot %d is neither a response nor a snoop-sent count",
                  BW_PMON_GROUP_NAMES[R[i]], sl);

    /* Pass 41's three OSB umasks must not overlap either -- LOCAL and REMOTE
     * are the request-origin split and RFO_HITS_SNP_BCAST is its own bit. */
    const int osb[3] = { BW_PMON_GROUPS[BW_PMON_SFB_OSB][1].umask,
                         BW_PMON_GROUPS[BW_PMON_SFB_OSB][2].umask,
                         BW_PMON_GROUPS[BW_PMON_SFB_OSB][3].umask };
    CHECK((osb[0] & osb[1]) == 0 && (osb[0] & osb[2]) == 0
              && (osb[1] & osb[2]) == 0,
          "pass 41's OSB umasks overlap: 0x%02x 0x%02x 0x%02x",
          osb[0], osb[1], osb[2]);
    CHECK(osb[0] == UM_OSB_LOCAL && osb[1] == UM_OSB_REMOTE
              && osb[2] == UM_OSB_RFO_HITS_SNP_BCAST,
          "pass 41's OSB umasks are not the ds §3.2 triple");

    /* Pass 42 must not program HITME_MISS: it is a dead counter on this part
     * (project_hitme_step0_construction), and a dead counter reads 0, which
     * is indistinguishable from "the device never missed". */
    for (int sl = 0; sl < CHA_MON_MAX_EVENTS; sl++)
        CHECK(BW_PMON_GROUPS[BW_PMON_SFB_HITME][sl].event != CHA_EV_HITME_MISS,
              "pass 42 slot %d programs HITME_MISS, a dead counter here", sl);

    /* All four attribution passes lead with the SAME residency (ds §3.2): the
     * count and the residency it must explain have to be in one window. */
    const bw_pmon_group_t A[4] = { BW_PMON_SFB_RESP_A, BW_PMON_SFB_RESP_B,
                                   BW_PMON_SFB_OSB,    BW_PMON_SFB_HITME };
    for (int i = 0; i < 4; i++)
        CHECK(BW_PMON_GROUPS[A[i]][0].event == CHA_EV_TOR_OCCUPANCY
                  && BW_PMON_GROUPS[A[i]][0].umask == TOR_UMASK_RRQ,
              "%s slot 0 must be TOR_OCCUPANCY.RRQ",
              BW_PMON_GROUP_NAMES[A[i]]);
}

/* v2.5 QUEUE CENSUS (qcensus plan §4).  Passes 43..87 are contiguous except
 * 50, which is deliberately unused: pass 14 IS the RRQ TOR group and building
 * a second one would have been a second name for the same four slots.
 *
 * The plan was written for 40..84; the attribution ds took 39..42 first, so
 * every Q pass is the plan's number PLUS THREE.  One offset, applied once. */
static void test_q_passes(void)
{
    for (int p = 43; p <= 87; p++) {
        if (p == 50) continue;
        int seen = 0, g_seen = -1;
        for (int g = 0; g < BW_PMON_NGROUPS; g++)
            if (bw_pmon_sfb_pass((bw_pmon_group_t)g) == p) { seen++; g_seen = g; }
        CHECK(seen == 1, "pass %d is carried by %d groups, want 1", p, seen);
        if (seen != 1) continue;
        CHECK(bw_pmon_sfb_is_census((bw_pmon_group_t)g_seen),
              "pass %d must write all 32 tiles", p);
        CHECK(!bw_pmon_sfb_is_home_only((bw_pmon_group_t)g_seen),
              "pass %d carries no opcode filter, so it is legal on either hop", p);
        CHECK(bw_pmon_sfb_tid_role((bw_pmon_group_t)g_seen) == BW_PMON_TID_NONE,
              "pass %d is a class average, not a tid pass", p);
        CHECK(strncmp(BW_PMON_GROUP_NAMES[g_seen], "sfb_q_", 6) == 0,
              "pass %d is named %s, want an sfb_q_ name", p,
              BW_PMON_GROUP_NAMES[g_seen]);
    }
    /* Nothing may claim pass 50. */
    for (int g = 0; g < BW_PMON_NGROUPS; g++)
        CHECK(bw_pmon_sfb_pass((bw_pmon_group_t)g) != 50,
              "group %d claims pass 50, which pass 14 already answers", g);

    /* Every tier-1 queue group pairs an occupancy with ITS OWN insert twin:
     * occ/ins is the reading, and a slot 1 belonging to another queue would
     * produce a plausible number for the wrong queue. */
    const bw_pmon_group_t occ_pairs[] = {
        BW_PMON_SFB_Q_IRQ, BW_PMON_SFB_Q_PRQ, BW_PMON_SFB_Q_IPQ,
        BW_PMON_SFB_Q_RRQ, BW_PMON_SFB_Q_WBQ };
    for (size_t i = 0; i < sizeof occ_pairs / sizeof occ_pairs[0]; i++) {
        const cha_mon_evt_t *e = BW_PMON_GROUPS[occ_pairs[i]];
        CHECK(e[0].event == CHA_EV_RxC_OCCUPANCY,
              "%s slot 0 must be the queue's occupancy",
              BW_PMON_GROUP_NAMES[occ_pairs[i]]);
        CHECK(e[1].event == CHA_EV_RxC_INSERTS && e[1].umask == e[0].umask,
              "%s: slot 1 must be the insert twin of slot 0 (0x%02x vs 0x%02x)",
              BW_PMON_GROUP_NAMES[occ_pairs[i]], e[1].umask, e[0].umask);
    }

    /* The reason-bit groups: `a` carries bits 0-3 and `b` bits 4-7, one bit
     * per slot, all four on one event.  The group NAME says which half it is,
     * so this does not depend on the pass number's parity -- the plan's own
     * parity rule flips at pass 76 and is a trap. */
    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        const char *n = BW_PMON_GROUP_NAMES[g];
        if (!n || strncmp(n, "sfb_q_", 6) != 0) continue;
        size_t len = strlen(n);
        char half = n[len - 1];
        if (half != 'a' && half != 'b') continue;      /* tier 1, or the set1 pair */
        const cha_mon_evt_t *e = BW_PMON_GROUPS[g];
        int lo = (half == 'a') ? 0 : 4;
        for (int s = 0; s < 4; s++) {
            CHECK(e[s].umask == (1u << (lo + s)),
                  "%s slot %d: umask 0x%02x, want 0x%02x", n, s, e[s].umask,
                  1u << (lo + s));
            CHECK(e[s].event == e[0].event,
                  "%s slot %d is on a different event from slot 0", n, s);
        }
    }

    /* The ISMQ's set 1 has only two bits, so its group is the one sfb_q_ name
     * that is neither an `a` nor a `b` half and still carries reason bits. */
    const cha_mon_evt_t *im = BW_PMON_GROUPS[BW_PMON_SFB_Q_ISMQ_SET1];
    CHECK(im[0].umask == UM_RXC_REJ1_ANY0 && im[1].umask == UM_RXC_REJ1_HA
              && im[2].umask == UM_RXC_REJ1_ANY0 && im[3].umask == UM_RXC_REJ1_HA,
          "pass %d must be ANY0/HA on the reject then on the retry",
          bw_pmon_sfb_pass(BW_PMON_SFB_Q_ISMQ_SET1));
    CHECK(im[0].event == CHA_EV_RxC_ISMQ1_REJECT
              && im[2].event == CHA_EV_RxC_ISMQ1_RETRY,
          "pass %d mixes up the reject and retry events",
          bw_pmon_sfb_pass(BW_PMON_SFB_Q_ISMQ_SET1));

    /* EVERY TOR SLOT IN A Q GROUP MUST OPEN THE TOR FILTER.  A
     * TOR_INSERTS / TOR_OCCUPANCY slot whose umask_ext is 0 reads a flat
     * ZERO, and in a census table that is indistinguishable from "this queue
     * takes no TOR entries" -- which is exactly how the 2026-08-26 Q-A/Q-B
     * campaign came back with 0 PRQ TOR inserts while the PRQ INGRESS was
     * carrying 2.47 M inserts/s in the same cell.  Every group in this file
     * that reads a TOR queue successfully carries BW_TOR_EXT(...); this makes
     * that a rule for the Q groups rather than a habit. */
    for (int g = 0; g < BW_PMON_NGROUPS; g++) {
        if (bw_pmon_sfb_pass((bw_pmon_group_t)g) < 43) continue;
        for (int s = 0; s < CHA_MON_MAX_EVENTS; s++) {
            const cha_mon_evt_t *e = &BW_PMON_GROUPS[g][s];
            if (e->event != CHA_EV_TOR_INSERTS
                && e->event != CHA_EV_TOR_OCCUPANCY) continue;
            CHECK(e->umask_ext != 0,
                  "%s slot %d is a TOR event with a zero umask_ext -- it will "
                  "read 0 whatever the machine does",
                  BW_PMON_GROUP_NAMES[g], s);
        }
    }

    /* Exactly one Q group may program CLOCKTICKS -- it is the window
     * self-check (G-Q2), and a second copy would waste a counter. */
    int ticks = 0;
    for (int g = 0; g < BW_PMON_NGROUPS; g++)
        if (bw_pmon_sfb_pass((bw_pmon_group_t)g) >= 43)
            for (int s = 0; s < CHA_MON_MAX_EVENTS; s++)
                if (BW_PMON_GROUPS[g][s].event == CHA_EV_CLOCKTICKS) ticks++;
    CHECK(ticks == 1, "%d Q slots program CLOCKTICKS, want exactly 1", ticks);
}

static void test_manual_corrections(void)
{
    /* The five encodings the 2026-08-25 verification pass found the ds had
     * wrong. Each is asserted here because the symptom of getting it back to
     * front is a plausible number under the wrong label, not a failure. */

    /* 1. TxR_HORZ_STARVED (0xA5) re-uses the low bits: AD_ALL is 0x01 there. */
    const cha_mon_evt_t *tx = BW_PMON_GROUPS[BW_PMON_SFB_CMS_TX_H];
    CHECK(tx[3].event == CMS_EV_TxR_HORZ_STARVED
              && tx[3].umask == UM_CMS_STARVED_AD_ALL,
          "TxR_HORZ_STARVED takes umask 0x01 for AD_ALL (Table 2-50), not the "
          "family's 0x11");
    CHECK(tx[0].umask == UM_CMS_AD_ALL,
          "the other TxR_HORZ events DO take the family's 0x11");

    /* 2. The 0xD0-0xD7 stall block interleaves STALL0/STALL1 in the low bit,
     *    so BL_AG0's STALL0 event is 0xD4 and not 0xD2. */
    const cha_mon_evt_t *cr = BW_PMON_GROUPS[BW_PMON_SFB_CMS_CRD];
    CHECK(cr[2].event == 0xD0, "STALL0 AD_AG0 is 0xD0");
    CHECK(cr[3].event == 0xD4,
          "STALL0 BL_AG0 is 0xD4, not 0xD2 -- 0xD2 is STALL0 AD_AG1");
    /* 3. The credit block interleaves by message class first: AG0_AD occupancy
     *    is 0x82 and AG0_BL's is 0x8A, not 0x86. */
    CHECK(cr[0].event == 0x82 && cr[1].event == 0x80,
          "AG0_AD_CRD_{OCCUPANCY,ACQUIRED}0 are 0x82 / 0x80");
    CHECK(CMS_EV_AG1_AD_CRD_ACQUIRED0 == 0x84
              && CMS_EV_AG0_BL_CRD_ACQUIRED0 == 0x88,
          "the 0x80-0x8F block is AG0_AD, AG1_AD, AG0_BL, AG1_BL");

    /* 4. ISMQ's set-1 events carry only ANY0|HA; its set-0 events carry the
     *    full eight. Asking an ISMQ set-1 event for SF_VICTIM counts nothing. */
    const cha_mon_evt_t *is = BW_PMON_GROUPS[BW_PMON_SFB_ISMQ];
    CHECK(is[0].event == CHA_EV_RxC_ISMQ0_REJECT && is[0].umask == UM_RXC_RETRY0_ANY,
          "ISMQ0_REJECT is a SET-0 event and takes the full credit set");
    CHECK(is[1].event == CHA_EV_RxC_ISMQ1_REJECT && is[1].umask == UM_RXC_ISMQ1_ANY,
          "ISMQ1_REJECT takes ANY0|HA and nothing else");
    CHECK(UM_RXC_ISMQ1_ANY == 0x03, "the ISMQ set-1 mask is exactly ANY0|HA");

    /* 5. The IV ring is ONE ring, so its "all" mask is 0x05 and not 0x0F. */
    const cha_mon_evt_t *iv = BW_PMON_GROUPS[BW_PMON_SFB_CMS_INUSE_IVAK];
    CHECK(iv[0].umask == UM_CMS_RING_IV_ALL && UM_CMS_RING_IV_ALL == 0x05,
          "the IV ring takes 0x05; 0x0F counts the single ring twice");
    CHECK(iv[2].umask == UM_CMS_RING_ALL,
          "the AK ring does have four directions, so it takes 0x0F");

    /* LLC_VICTIMS.ALL is 0x0F *with* a zero extended umask -- a stale nonzero
     * xtra silently makes it LOCAL_ALL or REMOTE_ALL. */
    const cha_mon_evt_t *ev = BW_PMON_GROUPS[BW_PMON_SFB_TOR_EVICT];
    CHECK(ev[3].event == CHA_EV_LLC_VICTIMS && ev[3].umask == UM_LLC_VICTIMS_ALL
              && ev[3].umask_ext == 0,
          "LLC_VICTIMS.ALL needs umask 0x0F AND xtra 0");
    /* TOR_UMASK_EVICT is the queue-class bit, so it too takes no xtra. */
    CHECK(ev[0].umask == TOR_UMASK_EVICT && ev[0].umask_ext == 0
              && ev[1].umask == TOR_UMASK_EVICT && ev[1].umask_ext == 0,
          "the EVICT pair is a pure queue-class filter: umask 0x02, xtra 0");
}

int main(void)
{
    test_pass_map();
    test_slot_rules();
    test_qd_denominator();
    test_vert_agents();
    test_home_path_umasks();
    test_tid_roles();
    test_undoc_encodings();
    test_snoop_resp_partition();
    test_q_passes();
    test_manual_corrections();
    printf("bw_pmon_sfb_test: %s (%d failures)\n", fails ? "FAIL" : "PASS",
           fails);
    return fails ? 1 : 0;
}
