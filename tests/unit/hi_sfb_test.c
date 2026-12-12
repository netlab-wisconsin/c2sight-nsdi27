/**
 * File: tests/unit/hi_sfb_test.c
 * Author: Peichen Guo
 * Description:
 *   The ldir_sf_busy rows' pure half (hi_sfb.c): the vocabulary, the matrix's
 *   pruning rules, the cell order, the gate predicates and the frozen schema-4
 *   and schema-5 headers.
 *   Spec: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §2, §4, §5.3, §7.
 *
 *   THE ONE THAT MATTERS MOST is the cell ORDER.  `same` minus `diff` on
 *   TOR_OCCUPANCY is one of this experiment's two primary signals, its unit is
 *   uncore cycles, and collecting all the `same` cells before all the `diff`
 *   cells puts minutes of drift inside that subtraction -- measured at +1196
 *   vs +700 cycles for one quantity on an unpinned uncore.  So cha_rel must be
 *   the INNERMOST loop, and that is an assertion here rather than a comment in
 *   the planner.
 */
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/home_interference/hi_plan.h"
#include "../../src/experiments/home_interference/hi_sfb.h"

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

static void test_names(void)
{
    /* The CLI, the CSV and the figure legend all read these, so a rename is a
     * schema change and must be a deliberate one. */
    CHECK(!strcmp(HI_SFB_SF_NAMES[HI_SFB_SF_FWD], "fwd"), "fwd");
    CHECK(!strcmp(HI_SFB_SF_NAMES[HI_SFB_SF_ALLOC], "alloc"), "alloc");
    CHECK(!strcmp(HI_SFB_OWN_NAMES[HI_SFB_OWN_HOST], "host"), "host");
    CHECK(!strcmp(HI_SFB_OWN_NAMES[HI_SFB_OWN_DEV], "dev"), "dev");
    CHECK(!strcmp(HI_SFB_OWN_NAMES[HI_SFB_OWN_MIX], "mix"), "mix");
    CHECK(HI_SFB_NOWN == 3,
          "the owner axis has three values: a core of this socket, the device, "
          "or BOTH generators at once (ds §2 + mixture-line ds §2)");
    CHECK(!strcmp(HI_SFB_SITE_NAMES[HI_SFB_SITE_HOME], "home"), "home");
    CHECK(!strcmp(HI_SFB_SITE_NAMES[HI_SFB_SITE_XSOCK], "xsock"), "xsock");
    CHECK(!strcmp(HI_SFB_HINT_NAMES[HI_SFB_HINT_RDOWN], "RdOwn"), "RdOwn");
    CHECK(!strcmp(HI_SFB_HINT_NAMES[HI_SFB_HINT_RDSHARED], "RdShared"),
          "RdShared");
    CHECK(!strcmp(HI_SFB_REL_NAMES[HI_SFB_REL_SAME_SET], "same_set"), "same_set");
    CHECK(!strcmp(HI_SFB_RELEASE_NAMES[HI_SFB_REL_BY_CLEANEVICT], "cleanevict"),
          "cleanevict");
    CHECK(!strcmp(HI_SFB_RELEASE_NAMES[HI_SFB_REL_BY_ASSOC], "assoc"),
          "assoc (dcoh_set_assoc ds §2)");

    for (int i = 0; i < HI_SFB_NSF; i++)
        CHECK(hi_sfb_sf_parse(HI_SFB_SF_NAMES[i]) == i, "sf round trip %d", i);
    for (int i = 0; i < HI_SFB_NOWN; i++)
        CHECK(hi_sfb_own_parse(HI_SFB_OWN_NAMES[i]) == i, "own round trip %d", i);
    for (int i = 0; i < HI_SFB_NSITE; i++)
        CHECK(hi_sfb_site_parse(HI_SFB_SITE_NAMES[i]) == i, "site round trip %d", i);
    for (int i = 0; i < HI_SFB_NHINT; i++)
        CHECK(hi_sfb_hint_parse(HI_SFB_HINT_NAMES[i]) == i, "hint round trip %d", i);
    for (int i = 0; i < HI_SFB_NREL; i++)
        CHECK(hi_sfb_rel_parse(HI_SFB_REL_NAMES[i]) == i, "rel round trip %d", i);
    for (int i = 0; i < HI_SFB_NRELEASE; i++)
        CHECK(hi_sfb_release_parse(HI_SFB_RELEASE_NAMES[i]) == i,
              "release round trip %d", i);

    CHECK(hi_sfb_sf_parse("nc") == -1,
          "`nc` was retired as a press_sf value (ds §11 item 10)");
    CHECK(hi_sfb_sf_parse(NULL) == -1 && hi_sfb_own_parse("") == -1,
          "garbage refused");
    CHECK(hi_sfb_own_parse("home") == -1 && hi_sfb_own_parse("xsock") == -1,
          "v1's owner words are NOT v2 owner values -- taking them silently "
          "would map `xsock` onto `host` and lose the site");
}

/* THE DEPRECATED --press-owner SPELLING.  Three inputs, three (owner, site)
 * pairs, and extract_sfb.py's schema-4 mapping (ds §7) must say the same three
 * things -- a run recorded under v1 and a run recorded under v2 with the alias
 * have to land in the SAME group of the summary or the reuse table in ds §4.4
 * silently splits every reused line in two. */
static void test_owner_v1(void)
{
    hi_sfb_own_t own; hi_sfb_site_t site;

    CHECK(hi_sfb_owner_v1_parse("home", &own, &site) == 0
          && own == HI_SFB_OWN_HOST && site == HI_SFB_SITE_HOME, "home");
    CHECK(hi_sfb_owner_v1_parse("xsock", &own, &site) == 0
          && own == HI_SFB_OWN_HOST && site == HI_SFB_SITE_XSOCK, "xsock");
    CHECK(hi_sfb_owner_v1_parse("dev", &own, &site) == 0
          && own == HI_SFB_OWN_DEV && site == HI_SFB_SITE_HOME, "dev");
    CHECK(hi_sfb_owner_v1_parse("host", &own, &site) == -1,
          "v2's own spelling is not a v1 alias -- one word, one meaning");
    CHECK(hi_sfb_owner_v1_parse(NULL, &own, &site) == -1, "NULL refused");
}

static void test_matrix(void)
{
    const char *why;

    /* THE PRUNING TABLE (ds §4.0 and §3.4's four rules), walked case by case.
     * `ls` is 1 when the probe's line is homed on the device's socket. */
    static const struct {
        hi_sfb_sf_t   sf;
        hi_sfb_own_t  own;
        hi_sfb_site_t site;
        hi_sfb_rel_t  rel;
        int           ls;
        int           want;
        const char   *label;
    } T[] = {
      /* the four axis cells, on an LS home: all four exist                   */
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 1, 1, "fwd.host"            },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 1, 1, "alloc.host"          },
      { HI_SFB_SF_FWD,   HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 1, 1, "fwd.dev (v2 admits)" },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 1, 1, "alloc.dev"           },
      /* the same four on the `diff` control                                  */
      { HI_SFB_SF_FWD,   HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_REL_DIFF, 1, 1, "fwd.dev x diff"      },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_REL_DIFF, 1, 1, "alloc.dev x diff"    },
      /* ds §3.4 rule 2: on an RS home the device is remote, so its two cells
       * would be the xsock path control twice                                */
      { HI_SFB_SF_FWD,   HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 0, 0, "fwd.dev on RS"       },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 0, 0, "alloc.dev on RS"     },
      /* the host cells survive both homes                                    */
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 0, 1, "fwd.host on RS"      },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_REL_SAME, 0, 1, "alloc.host on RS"    },
      /* the xsock PATH control: a host requester only                        */
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_REL_SAME, 1, 1, "fwd x xsock"         },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_REL_SAME, 1, 1, "alloc x xsock"       },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,  HI_SFB_SITE_XSOCK, HI_SFB_REL_SAME, 1, 0, "the device cannot move socket" },
      /* ds §12: a remote requester has no entry in CHA X's SF, so "the
       * probe's own sets" names nothing for it                               */
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_REL_SAME_SET, 1, 0, "alloc x xsock x same_set" },
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_REL_SAME_SET, 1, 1, "fwd x xsock x same_set"   },
    };

    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        why = NULL;
        int got = hi_sfb_combo_ok(T[i].sf, T[i].own, T[i].site, T[i].rel,
                                  T[i].ls, &why);
        CHECK(got == T[i].want, "%s: combo_ok = %d, expected %d (%s)",
              T[i].label, got, T[i].want, why ? why : "no reason given");
        /* Every pruned cell must SAY WHY -- a user who asked for it gets the
         * rule that removed it, not an empty sweep. */
        if (!T[i].want)
            CHECK(why != NULL, "%s was pruned without a reason", T[i].label);
    }

    /* The RS-home refusal must name the mechanism, not just say "no". */
    why = NULL;
    (void)hi_sfb_combo_ok(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_SITE_HOME,
                          HI_SFB_REL_SAME, 0, &why);
    CHECK(why && strstr(why, "directory"), "the reason names the mechanism: %s",
          why ? why : "(none)");

    CHECK(hi_sfb_combo_ok(-1, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,
                          HI_SFB_REL_SAME, 1, &why) == 0,
          "out-of-range refused");
}

static void test_release(void)
{
    /* ds §12 constraint 3: inside the probe's own sets, `alloc` must be
     * bounded.  Everywhere else the capacity victim is safe, because the set
     * halves are disjoint. */
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_REL_SAME,
                             -1) == HI_SFB_REL_BY_VICTIM, "same -> victim");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_REL_DIFF,
                             -1) == HI_SFB_REL_BY_VICTIM, "diff -> victim");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST,
                             HI_SFB_REL_SAME_SET, -1) == HI_SFB_REL_BY_FLUSH,
          "same_set -> flush");
    /* THE v2 FLIP (ds §3.4).  v1's device pressure always left by CleanEvict
     * because its arena was 8 lines per set; v2's default arena is 64 per set
     * inside a K = 32 band, so the snoop filter victimises on every insert and
     * the entry it takes is the device's own.  `cleanevict` is now the CONTROL
     * and must be asked for by name. */
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_REL_SAME,
                             -1) == HI_SFB_REL_BY_VICTIM,
          "the device's default release is the capacity victim");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_CLEANEVICT)
              == HI_SFB_REL_BY_CLEANEVICT,
          "the CleanEvict control is reachable by asking for it");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,
                             HI_SFB_REL_SAME_SET, -1)
              == HI_SFB_REL_BY_CLEANEVICT,
          "the device's bounded footprint is CleanEvict -- it cannot CLFLUSH");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_FLUSH) == HI_SFB_REL_BY_VICTIM,
          "a flush the device cannot perform falls back to the default here; "
          "the CLI is the layer that refuses it by name");
    /* `assoc` (dcoh_set_assoc ds §2): BY NAME ONLY, on a device `alloc`.
     * Nothing may default into it, because it is the one release word that
     * turns G14 off, and a cell that fell into it by accident would be an
     * ldir_sf_busy cell with its self-witness silently removed. */
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_ASSOC) == HI_SFB_REL_BY_ASSOC,
          "assoc is reachable by asking for it");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_REL_DIFF,
                             HI_SFB_REL_BY_ASSOC) == HI_SFB_REL_BY_ASSOC,
          "assoc holds on the diff CHA too (ds §4 addendum 2)");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_REL_SAME,
                             -1) != HI_SFB_REL_BY_ASSOC,
          "nothing DEFAULTS into assoc");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_ASSOC) != HI_SFB_REL_BY_ASSOC,
          "assoc is a DEVICE arena's word; a host pool cannot take it");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,
                             HI_SFB_REL_SAME_SET, HI_SFB_REL_BY_ASSOC)
              == HI_SFB_REL_BY_CLEANEVICT,
          "inside the probe's own sets the bounded-footprint rule still wins, "
          "so the CLI refuses `assoc` there by name");
    /* A `fwd` cell allocates nothing, so its release column stays EMPTY. */
    CHECK(hi_sfb_release_for(HI_SFB_SF_FWD, HI_SFB_OWN_HOST, HI_SFB_REL_SAME,
                             -1) == -1, "fwd has no release");
    CHECK(hi_sfb_release_for(HI_SFB_SF_FWD, HI_SFB_OWN_DEV, HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_VICTIM) == -1,
          "fwd.dev has no release either, whatever was requested");
}

static void test_plan(void)
{
    static const double     rungs[] = { 0, 2, 5, 10, -1 };
    static const hi_sfb_rel_t rels[] = { HI_SFB_REL_SAME, HI_SFB_REL_DIFF };
    static const int        passes[] = { 1, 2, 3, 4 };
    hi_sfb_cell_t cells[4096];
    hi_sfb_plan_cfg_t cfg = {
        .rungs = rungs, .nrungs = 5, .rels = rels, .nrels = 2,
        .passes = passes, .npasses = 4, .reps = 3, .pass34_ends_only = 0,
    };
    int n = hi_sfb_plan(&cfg, cells, 4096);
    CHECK(n == 3 * 5 * 4 * 2, "plan is %d cells, expected %d", n, 3 * 5 * 4 * 2);

    /* THE ORDER: cha_rel innermost, so every `same` cell has its `diff` twin
     * as its immediate neighbour -- same rep, same rung, same pass. */
    for (int i = 0; i + 1 < n; i += 2) {
        CHECK(cells[i].rel == HI_SFB_REL_SAME
              && cells[i + 1].rel == HI_SFB_REL_DIFF,
              "cells %d/%d are not a same/diff pair", i, i + 1);
        CHECK(cells[i].rep == cells[i + 1].rep
              && cells[i].rung_gib_s == cells[i + 1].rung_gib_s
              && cells[i].pmon_pass == cells[i + 1].pmon_pass,
              "the pair at %d does not share (rep, rung, pass)", i);
    }
    /* pass is the next loop out, then rung, then rep. */
    CHECK(cells[0].pmon_pass == 1 && cells[2].pmon_pass == 2,
          "pass is not the loop just outside cha_rel");
    CHECK(cells[8].rung_gib_s == 2.0, "rung is not the loop outside pass");
    CHECK(cells[40].rep == 1, "rep is not the outermost loop");
    /* cell_seq numbers the expansion. */
    for (int i = 0; i < n; i++) CHECK(cells[i].cell_seq == i, "cell_seq %d", i);

    /* `ends only` drops passes 3 and 4 at every rung but the first, middle and
     * last -- 5 rungs keep 3 of them. */
    cfg.pass34_ends_only = 1;
    int n2 = hi_sfb_plan(&cfg, cells, 4096);
    CHECK(n2 == 3 * 2 * (5 * 2 + 3 * 2), "ends-only plan is %d cells", n2);
    CHECK(hi_sfb_pass34_here(0, 5) && hi_sfb_pass34_here(2, 5)
          && hi_sfb_pass34_here(4, 5), "first/middle/last kept");
    CHECK(!hi_sfb_pass34_here(1, 5) && !hi_sfb_pass34_here(3, 5), "rest dropped");

    /* A plan that does not fit is REFUSED, never truncated: a truncated plan
     * looks complete to a caller that does not separately know the count. */
    CHECK(hi_sfb_plan(&cfg, cells, 4) == -1, "a short buffer is refused");
    cfg.nrels = 0;
    CHECK(hi_sfb_plan(&cfg, cells, 4096) == -1, "no cha_rel is refused");
}

static void test_gates(void)
{
    /* G10 is IN-CELL: most of the pressure at X, almost none at Y.  Both are
     * measured in one window, so the probe's own slowdown -- which shrinks its
     * share of CHA X, and IS the effect under study -- cancels.  The real
     * numbers below are from log/ldir_sf_busy/host_20260822_2329. */
    CHECK(hi_sfb_gate_conc(52.8e6, 0.06e6, 43.5e6),
          "the alloc.home cell the OLD gate failed must PASS: X carries the "
          "whole pressure and Y is idle");
    CHECK(hi_sfb_gate_conc(402.0e6, 0.18e6, 194.7e6),
          "the fwd.home cell passes too -- 2.06 CHA requests per line is the "
          "generator's shape, not a fault");
    CHECK(hi_sfb_gate_conc(7.0e6, 0.0, 10.0e6) == 0,   /* 8.0e6 is the bound */
          "a pressure that did not reach X must FAIL -- the failure this gate "
          "exists for");
    CHECK(hi_sfb_gate_conc(20.0e6, 9.0e6, 10.0e6) == 0,
          "pressure at X AND at Y is not aiming: the control slice must stay "
          "quiet");
    CHECK(!hi_sfb_gate_conc(1.0e6, 0.0, 0.0), "no pressure, nothing to judge");

    /* G8: the control must leave CHA X alone AND must land on Y. */
    CHECK(hi_sfb_gate_diff(8.9e6, 44.7e6, 29.9e6, 44.3e6),
          "the real diff cell: X at its baseline, Y carrying the pressure");
    CHECK(!hi_sfb_gate_diff(60.0e6, 44.7e6, 29.9e6, 44.3e6),
          "a diff cell that moved CHA X is not a control");
    CHECK(!hi_sfb_gate_diff(8.9e6, 1.0e6, 29.9e6, 44.3e6),
          "a diff cell whose pressure reached NEITHER slice is not a control "
          "either -- without this term a dead generator would pass");
    CHECK(!hi_sfb_gate_diff(1.0e6, 44.7e6, 0.0, 44.3e6), "no baseline fails");

    /* The X half alone, which the raw log uses to name the failing term.  The
     * numbers are the two alloc.home ladders of 2026-08-23: the CONTAMINATED
     * one (X rises to 1.65x while the pressure is at CHA Y) and the clean
     * re-run of the same command (X falls, which is probe + holder slowing
     * down).  hi_sfb.h's G8 note has the story and the separator. */
    CHECK(hi_sfb_gate_diff_xquiet(8.9e6, 29.9e6),
          "a fwd diff cell: X sits at its rung-0 baseline");
    CHECK(hi_sfb_gate_diff_xquiet(16.7e6, 30.0e6),
          "the CLEAN alloc rung 2.5: X FELL to 0.56x, the model's prediction");
    CHECK(hi_sfb_gate_diff_xquiet(35.1e6, 30.2e6),
          "1.16x is inside the band -- the gate does not fire on noise");
    CHECK(!hi_sfb_gate_diff_xquiet(44.9e6, 30.2e6),
          "the contaminated rung 1.5, 1.49x: the gate MUST fire");
    CHECK(!hi_sfb_gate_diff_xquiet(49.9e6, 30.2e6), "and rung 2.5, 1.65x");
    CHECK(hi_sfb_gate_diff_xquiet(99.0e6, 0.0),
          "no rung-0 baseline -> NOT JUDGED, and a skipped judgement must not "
          "read as a failed one");

    /* --strict forgives ONE bit.  Widening this mask is how a gate stops
     * mattering, so the mask is pinned here. */
    CHECK(HI_SFB_GATE_FORGIVEN == HI_GATE_SATURATED, "exactly one bit");
    CHECK(!(HI_SFB_GATE_FORGIVEN & HI_SFB_GATE_DIFF), "G8 is NOT forgiven");
    CHECK(!(HI_SFB_GATE_FORGIVEN & HI_SFB_GATE_CONC), "G10 is NOT forgiven");
    CHECK(!(HI_SFB_GATE_FORGIVEN & HI_SFB_GATE_PURITY), "G7 is NOT forgiven");

    /* G9: each pressure proves itself with the counter its mechanism moves. */
    /* `fwd` is witnessed by the SF HIT, not by SNOOPS_SENT: that event does
     * not see an intra-socket forward on this part (bw_pmon.c's
     * BW_PMON_SFB_SF_STATE carries the measurement). */
    CHECK(hi_sfb_gate_self(HI_SFB_SF_FWD, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,
                           0.0, 0.95, 0.0),
          "fwd whose lookups hit the SF passes");
    CHECK(!hi_sfb_gate_self(HI_SFB_SF_FWD, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,
                            0.0, 0.10, 0.0),
          "fwd whose lookups miss fails");
    CHECK(hi_sfb_gate_self(HI_SFB_SF_FWD, HI_SFB_OWN_DEV, HI_SFB_SITE_HOME,
                           0.0, 0.95, 0.0),
          "fwd.dev is witnessed by the same SF hit -- the requester changed, "
          "not what the snoop filter does");
    CHECK(hi_sfb_gate_self(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,
                           1.0e5, 0.0, 0.0),
          "alloc.host with SF evictions passes");
    CHECK(!hi_sfb_gate_self(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,
                            0.0, 0.0, 0.0),
          "alloc.host with no SF eviction fails");
    /* ---- v2.6 F1: `flush` as the victim CONTROL on same / diff ---------
     * The ablation ds (2026-08-26 §2.1) puts a CLFLUSH-releasing pool on the
     * `same` and `diff` relations, where v2 only ever used it inside the
     * probe's own sets.  Two rules, and the second is the one that matters:
     * it is reachable BY NAME, and it is still not the DEFAULT.  A pool that
     * silently stopped taking capacity victims would turn every alloc line
     * into a different experiment with the same CSV. */
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_FLUSH) == HI_SFB_REL_BY_FLUSH,
          "F1: host alloc on `same` must accept flush when it is named");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_REL_DIFF,
                             HI_SFB_REL_BY_FLUSH) == HI_SFB_REL_BY_FLUSH,
          "F1: host alloc on `diff` must accept flush when it is named");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_REL_SAME,
                             -1) == HI_SFB_REL_BY_VICTIM,
          "F1: the DEFAULT on `same` is still the capacity victim");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_REL_DIFF,
                             -1) == HI_SFB_REL_BY_VICTIM,
          "F1: the DEFAULT on `diff` is still the capacity victim");
    /* G-F1a: on a flush line SF_EVICTION is the thing that must NOT move, so
     * G9's host form is inverted rather than skipped -- a flush pool that
     * evicts has not flushed, and the old gate would have PASSED it. */
    CHECK(hi_sfb_gate_self_rel(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST,
                               HI_SFB_SITE_HOME, HI_SFB_REL_BY_FLUSH,
                               1.0e2, 0.0, 0.0, 1.0e2),
          "G-F1a: a flush line whose evictions stay at ambient passes");
    CHECK(!hi_sfb_gate_self_rel(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST,
                                HI_SFB_SITE_HOME, HI_SFB_REL_BY_FLUSH,
                                4.2e7, 0.0, 0.0, 1.0e2),
          "G-F1a: a flush line evicting 4.2e7/s has not flushed");
    CHECK(hi_sfb_gate_self_rel(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST,
                               HI_SFB_SITE_HOME, HI_SFB_REL_BY_VICTIM,
                               4.2e7, 0.0, 0.0, 1.0e2),
          "a victim line is judged the old way: evictions MUST move");

    CHECK(hi_sfb_gate_self(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK,
                           0.0, 0.0, 0.5),
          "the xsock control is witnessed by the directory write");
    CHECK(!hi_sfb_gate_self(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK,
                            1.0e5, 0.0, 0.0),
          "the xsock control with no dir update fails");
    /* v1 returned an unconditional 1 for a device `alloc`, which is how a
     * device line could reach a figure with nothing proving the snoop filter
     * did anything.  v2 REFUSES here: the verdict lives in G14, and a caller
     * that has not wired it must fail rather than pass. */
    CHECK(!hi_sfb_gate_self(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_SITE_HOME,
                            1.0e5, 0.0, 0.0),
          "a device alloc is not G9's to judge -- it must fail here, not pass");
}

/* ---- G14, the DEVICE pressure's self-witness (ds §5.3) ------------------- */

static void test_gate_dev(void)
{
    /* FIRST HALF, at calibration: every set the band's family TOUCHES must be
     * over-subscribed, because a set below 25 ways is a set the snoop filter
     * never victimises -- and those laps would be `cleanevict` cells wearing a
     * `victim` label with nothing downstream able to tell. */
    static const uint32_t good[]  = { 64, 64, 64, 64 };
    static const uint32_t hole[]  = { 64, 64,  8, 64 };   /* one starved set   */
    static const uint32_t sparse[]= { 64,  0,  0, 64 };   /* untouched is fine */
    static const uint32_t empty[] = {  0,  0,  0,  0 };
    CHECK(hi_sfb_gate_dev_hist(good, 4, HI_SFB_G14_SET_MIN), "a packed band passes");
    CHECK(!hi_sfb_gate_dev_hist(hole, 4, HI_SFB_G14_SET_MIN),
          "one set below the minimum fails the whole band");
    CHECK(hi_sfb_gate_dev_hist(sparse, 4, HI_SFB_G14_SET_MIN),
          "a set the family never reaches is not a failure -- the arena is "
          "just smaller than the band");
    CHECK(!hi_sfb_gate_dev_hist(empty, 4, HI_SFB_G14_SET_MIN),
          "an arena that touches nothing is not a band");
    CHECK(!hi_sfb_gate_dev_hist(NULL, 4, HI_SFB_G14_SET_MIN), "NULL refused");
    CHECK(HI_SFB_G14_SET_MIN > 25,
          "the minimum must exceed the measured 25 ways per SF set");

    /* SECOND HALF, per cell.  ONE PRQ insert per device op and no CleanEvict
     * is what `victim` looks like; two inserts per op and no eviction is what
     * `cleanevict` looks like.  Confusing them is ds §10 item 9's failure. */
    const int SOLO = 0, SHARED = 1;
    CHECK(hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SOLO,
                               100.0e6, 90.0e6, 100.0e6),
          "1.0 insert/op and 0.9 evict/op is a victim");
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SOLO,
                                200.0e6, 90.0e6, 100.0e6),
          "2.0 inserts/op means the DCOH is releasing lines itself -- the "
          "cell has no victim data (ds §10 item 9)");
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SOLO,
                                100.0e6, 10.0e6, 100.0e6),
          "0.1 evict/op is not 'every insert victimises'");
    /* The wider lower bound exists because a device PROBE row's PRQ also
     * carries port 1, so the numerator is a baseline subtraction. */
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SOLO,
                                80.0e6, 90.0e6, 100.0e6),
          "0.8 insert/op is below the tight bound on an intraC row");
    CHECK(hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SHARED,
                               80.0e6, 90.0e6, 100.0e6),
          "0.8 insert/op is inside the widened bound on a device probe row");
    /* Pass 4 is not run at every rung: an unknown eviction rate leaves the
     * insert half standing rather than voiding a cell for a counter that was
     * never programmed. */
    CHECK(hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SOLO,
                               100.0e6, HI_SFB_G14_EVICT_UNKNOWN, 100.0e6),
          "no pass 4 at this rung -> judge the insert ratio alone");
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SOLO,
                                200.0e6, HI_SFB_G14_EVICT_UNKNOWN, 100.0e6),
          "...but the insert ratio still has to pass");
    /* The control row, judged the other way round. */
    CHECK(hi_sfb_gate_dev_self(HI_SFB_REL_BY_CLEANEVICT, SOLO,
                               200.0e6, 0.0, 100.0e6),
          "2.0 inserts/op and no eviction is a cleanevict");
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_CLEANEVICT, SOLO,
                                200.0e6, 90.0e6, 100.0e6),
          "a cleanevict line that IS victimising is mislabelled");
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_CLEANEVICT, SOLO,
                                100.0e6, 0.0, 100.0e6),
          "1.0 insert/op is not RdShared + CleanEvict");
    /* No denominator, no verdict -- never a silent pass. */
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_VICTIM, SOLO, 100.0e6, 90.0e6, 0.0),
          "a zero device op rate cannot witness anything");
    CHECK(!hi_sfb_gate_dev_self(HI_SFB_REL_BY_FLUSH, SOLO,
                                100.0e6, 90.0e6, 100.0e6),
          "flush is not a device release");

    /* `assoc` NEVER FAILS G14, because it claims nothing for G14 to disprove
     * (dcoh_set_assoc ds §2, §5.3).  The three ratios below are the three
     * verdicts that experiment reports -- hit, thrash, and the no-denominator
     * case -- and not one of them may void the cell. */
    CHECK(hi_sfb_gate_dev_self(HI_SFB_REL_BY_ASSOC, SOLO,
                               100.0e6, 0.0, 100.0e6),
          "assoc: 1.0 insert/op is a RESULT, not a gate");
    CHECK(hi_sfb_gate_dev_self(HI_SFB_REL_BY_ASSOC, SOLO,
                               200.0e6, 0.0, 100.0e6),
          "assoc: 2.0 inserts/op is the thrash result, not a failure");
    CHECK(hi_sfb_gate_dev_self(HI_SFB_REL_BY_ASSOC, SOLO, 0.0, 0.0, 0.0),
          "assoc: even a missing denominator does not void the cell -- the "
          "analyze script drops a row with no dev_ops_per_s (ds §5.2)");

    /* G10's two halves, and why `assoc` keeps only one.  A held family makes
     * NO host request, so the lower bound on CHA X is the result, not a gate;
     * the elsewhere-is-quiet half still catches a mis-aimed arena. */
    CHECK(!hi_sfb_gate_conc(0.1e6, 0.0, 10.0e6),
          "full G10 FAILS a cell whose CHA X went quiet -- which under assoc "
          "is the hit result itself");
    CHECK(hi_sfb_gate_conc_quiet(0.1e6, 10.0e6),
          "...but the quiet-elsewhere half passes it");
    CHECK(!hi_sfb_gate_conc_quiet(9.0e6, 10.0e6),
          "an arena that landed on the CONTROL slice still fails");
    CHECK(!hi_sfb_gate_conc_quiet(0.0, 0.0),
          "no pool rate, no verdict -- never a silent pass");

    /* ---- G-B, which REPLACES G14's first half on an `assoc` arena -------- */
    const uint32_t one_set[4]   = { 0, 16, 0, 0 };
    const uint32_t two_sets[4]  = { 0,  8, 8, 0 };
    const uint32_t short_set[4] = { 0, 15, 0, 0 };
    CHECK(hi_sfb_gate_dev_hist_one(one_set, 4, 16),
          "one set holding exactly the arena is what G-B wants");
    CHECK(!hi_sfb_gate_dev_hist_one(two_sets, 4, 16),
          "a family split over two sets would report two DCOH sets' capacity "
          "under one set's name");
    CHECK(!hi_sfb_gate_dev_hist_one(short_set, 4, 16),
          "15 of the 16 lines in the set means one line went somewhere the "
          "histogram cannot see");
    CHECK(!hi_sfb_gate_dev_hist_one(one_set, 4, 8),
          "the count must equal the arena the run asked for");
    CHECK(!hi_sfb_gate_dev_hist_one(NULL, 4, 16), "NULL refused");
    CHECK(!hi_sfb_gate_dev_hist_one(one_set, 4, 0), "a zero arena is not a family");
    /* G-B and G14's first half disagree ON PURPOSE and must never be swapped:
     * a k = 0 assoc arena is ONE line in one set, which G14 would refuse. */
    CHECK(!hi_sfb_gate_dev_hist(one_set, 4, HI_SFB_G14_SET_MIN),
          "G14's first half refuses the very arenas G-B exists to accept");
}

/* ---- G15's bit, and what it does to the cell-void set (ds §5.3) ---------- */

static void test_gate_bits(void)
{
    /* Two bits void a cell without stopping the run, and they are the two
     * that are judged per BLOCK over millions of boundaries. */
    CHECK((HI_SFB_GATE_CELL_VOID & HI_GATE_HOLDER_LATE) != 0, "G2 voids a cell");
    CHECK((HI_SFB_GATE_CELL_VOID & HI_SFB_GATE_PRESS_HOLDER) != 0,
          "G15 voids a cell");
    /* And nothing that is SYSTEMATIC joined them: a `diff` control that moved
     * or a pressure that did not concentrate must stop the run. */
    CHECK((HI_SFB_GATE_CELL_VOID
           & (HI_SFB_GATE_DIFF | HI_SFB_GATE_CONC | HI_SFB_GATE_PRESS_SELF
              | HI_SFB_GATE_PURITY | HI_SFB_GATE_WALK)) == 0,
          "a systematic failure must not be downgraded to a void cell");
    /* --strict still forgives exactly one bit. */
    CHECK(HI_SFB_GATE_FORGIVEN == (uint32_t)HI_GATE_SATURATED,
          "the ladder hitting its ceiling is where it was aimed");
    /* Every sfb bit is distinct and none collides with hi_plan.h's. */
    static const unsigned bits[] = {
        HI_SFB_GATE_PURITY, HI_SFB_GATE_MAP, HI_SFB_GATE_DIFF,
        HI_SFB_GATE_PRESS_SELF, HI_SFB_GATE_CONC, HI_SFB_GATE_WALK,
        HI_SFB_GATE_SAMPLES, HI_SFB_GATE_PRESS_HOLDER,
    };
    unsigned seen = 0;
    for (size_t i = 0; i < sizeof bits / sizeof bits[0]; i++) {
        CHECK((seen & bits[i]) == 0, "gate bit 0x%x is used twice", bits[i]);
        CHECK((bits[i] & (bits[i] - 1)) == 0, "0x%x is not a single bit", bits[i]);
        seen |= bits[i];
    }
    CHECK((seen & (unsigned)HI_GATE_PRESS_DUP) == 0,
          "an sfb bit collides with hi_plan.h's highest");
}

static void test_schema(void)
{
    /* The header must end in a newline and have no trailing comma, or every
     * reader's last column is a phantom. */
    const char *h = HI_CSV4_HEADER;
    size_t len = strlen(h);
    CHECK(len > 0 && h[len - 1] == '\n', "the header ends in a newline");
    CHECK(len > 1 && h[len - 2] != ',', "no trailing comma");
    CHECK(strstr(h, "schema_version,") == h, "schema_version is column 0");
    /* Schema 4 IS schema 3 plus columns, in order: a reader that indexes the
     * first 57 by number keeps working, which is the whole reason for the
     * append rather than a re-order. */
    CHECK(strstr(h, "press_late_blocks,press_dup_lines,") != NULL,
          "schema 3's last two columns are still adjacent and in place");
    /* Every counter column the ds §7 list names must be present, spelled the
     * way the extractor and the figure spell it. */
    static const char *want[] = {
        "press_sf", "press_owner", "cha_rel", "cha_x", "cha_x_req", "cha_y",
        "set_half_probe", "set_half_press", "ring_lines", "ring_block",
        "list_purity_min", "list_calib_s", "chaX_ins_per_s",
        "chaX_rej_per_ins", "chaX_occ_per_ins", "chaXreq_ins_per_s",
        "chaY_ins_per_s", "rej_sf_victim_per_ins", "rej_way_per_ins",
        "rej_pa_match_per_ins", "rej_any0_per_ins", "rej_ad_req_per_ins",
        "rej_ak_per_ins", "rej_iv_per_ins", "rd_no_credit_per_ins",
        "sf_evict_per_s", "sf_hit_per_ins", "dir_lookup_per_ins",
        "dir_update_per_ins", "pmon_pass", "walk_p1_base", "walk_shadow_ok",
        "walk_acc_ok", "press_release", "same_set_k",
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK(strstr(h, want[i]) != NULL, "schema 4 is missing %s", want[i]);
    CHECK(hi_sfb_csv4_columns() == 97, "schema 4 has %d columns, expected 97",
          hi_sfb_csv4_columns());

    /* THE PREFIX IDENTITY, checked column by column rather than asserted in a
     * comment: schema 4's first 57 columns must BE schema 3's, in order and
     * spelled identically.  That is what lets one extractor read both, and it
     * is the property a careless edit to either header silently breaks. */
    char c3[sizeof HI_CSV3_HEADER], c4[sizeof HI_CSV4_HEADER];
    memcpy(c3, HI_CSV3_HEADER, sizeof c3);
    memcpy(c4, HI_CSV4_HEADER, sizeof c4);
    int n3 = 0, n4 = 0;
    char *t3[128], *t4[256];
    for (char *t = strtok(c3, ",\n"); t && n3 < 128; t = strtok(NULL, ",\n"))
        t3[n3++] = t;
    for (char *t = strtok(c4, ",\n"); t && n4 < 256; t = strtok(NULL, ",\n"))
        t4[n4++] = t;
    CHECK(n3 == 57, "schema 3 has %d columns", n3);
    CHECK(n4 == 97, "schema 4 tokenises to %d columns", n4);
    for (int i = 0; i < n3 && i < n4; i++)
        CHECK(!strcmp(t3[i], t4[i]),
              "column %d: schema 3 says %s, schema 4 says %s", i, t3[i], t4[i]);
    /* And the sfb columns start exactly where schema 3 ends. */
    CHECK(n4 > n3 && !strcmp(t4[n3], "press_sf"),
          "the sfb columns do not begin at %d", n3);
}

/* SCHEMA 5 (ds §7).  Two changes and no more, and both are checked against
 * schema 4 column by column rather than asserted -- extract_sfb.py holds both
 * shapes at once, and a third difference nobody noticed would silently split
 * every reused v1 line out of its v2 group. */
static void test_schema5(void)
{
    const char *h = HI_CSV5_HEADER;
    size_t len = strlen(h);
    CHECK(len > 0 && h[len - 1] == '\n', "the header ends in a newline");
    CHECK(len > 1 && h[len - 2] != ',', "no trailing comma");
    CHECK(strstr(h, "schema_version,") == h, "schema_version is column 0");
    CHECK(HI_SCHEMA5_VERSION == 5 && HI_SCHEMA4_VERSION == 4,
          "the version numbers are what the CSV's column 0 carries");

    CHECK(hi_sfb_csv5_columns() == hi_sfb_csv4_columns() + 6,
          "schema 5 has %d columns, expected schema 4's %d + 6",
          hi_sfb_csv5_columns(), hi_sfb_csv4_columns());
    CHECK(hi_sfb_csv5_columns() == 103, "schema 5 has %d columns, expected 103",
          hi_sfb_csv5_columns());

    CHECK(strstr(h, ",press_owner,") == NULL,
          "press_owner was RENAMED, not kept alongside");
    CHECK(strstr(h, "press_sf,victim_owner,cha_rel,") != NULL,
          "victim_owner sits exactly where press_owner did");

    char c4[sizeof HI_CSV4_HEADER], c5[sizeof HI_CSV5_HEADER];
    memcpy(c4, HI_CSV4_HEADER, sizeof c4);
    memcpy(c5, HI_CSV5_HEADER, sizeof c5);
    int n4 = 0, n5 = 0;
    char *t4[256], *t5[256];
    for (char *t = strtok(c4, ",\n"); t && n4 < 256; t = strtok(NULL, ",\n"))
        t4[n4++] = t;
    for (char *t = strtok(c5, ",\n"); t && n5 < 256; t = strtok(NULL, ",\n"))
        t5[n5++] = t;
    CHECK(n5 == n4 + 6, "schema 5 tokenises to %d, schema 4 to %d", n5, n4);
    for (int i = 0; i < n4 && i < n5; i++) {
        if (!strcmp(t4[i], "press_owner")) {
            CHECK(!strcmp(t5[i], "victim_owner"),
                  "column %d: schema 5 says %s, expected victim_owner", i, t5[i]);
            continue;
        }
        CHECK(!strcmp(t4[i], t5[i]),
              "column %d: schema 4 says %s, schema 5 says %s", i, t4[i], t5[i]);
    }
    /* The six new columns, in order, appended after same_set_k. */
    static const char *add[] = {
        "press_site", "press_hint", "arena_lines", "arena_band_k",
        "press_holder_late_blocks", "dev_ops_per_s",
    };
    CHECK(n4 > 0 && !strcmp(t4[n4 - 1], "same_set_k"),
          "schema 4's last column moved");
    for (int i = 0; i < 6; i++)
        CHECK(n5 > n4 + i && !strcmp(t5[n4 + i], add[i]),
              "appended column %d is %s, expected %s", i,
              n5 > n4 + i ? t5[n4 + i] : "(missing)", add[i]);

    /* The unproven-release literal the G14 failure path writes.  The question
     * mark is load-bearing: extract_sfb.py carries it through verbatim, so a
     * reader can see that the label was ASKED FOR and not PROVEN. */
    CHECK(!strcmp(HI_SFB_RELEASE_UNPROVEN, "victim?"),
          "the unproven marker is %s", HI_SFB_RELEASE_UNPROVEN);
    CHECK(hi_sfb_release_parse(HI_SFB_RELEASE_UNPROVEN) == -1,
          "`victim?` must NOT parse back as a release -- it is a report, not "
          "an input");
}

/* THE WITNESS QUEUE (gate_witness_queue.md), and the table below is the
 * document's table, line for line.  This is the check that would have caught
 * the three blind lines before a 23-minute campaign did: it is pure
 * arithmetic over the two facts the probe already knows.
 *
 * CHA X is on the HOME socket, so `home` means IRQ and `xsock` means RRQ
 * whichever socket the probe runs on; the probe's own queue is IRQ on
 * `sfb_intraC` (probe and home on one socket) and RRQ on `sfb_interC`. */
static void test_witness_q(void)
{
    struct { hi_sfb_sf_t sf; hi_sfb_own_t own; hi_sfb_site_t site;
             hi_sfb_q_t probe; int want; const char *line; } T[] = {
      /* sfb_intraC -- the probe arrives on IRQ */
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_Q_IRQ, -1, "intraC fwd.host"   },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_Q_IRQ, -1, "intraC alloc.host" },
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_Q_IRQ, -1, "intraC fwd x xsock" },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_Q_IRQ,
        HI_SFB_Q_RRQ, "intraC alloc x xsock" },
      /* v2: on this row EVERY device pressure needs pass 5 (ds §5.2) */
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_Q_IRQ,
        HI_SFB_Q_PRQ, "intraC alloc.dev" },
      { HI_SFB_SF_FWD,   HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_Q_IRQ,
        HI_SFB_Q_PRQ, "intraC fwd.dev -- a pressure HOLDER is not a requester "
        "(ds §3.3), so the pressure is port 0 on PRQ and needs pass 5" },
      { HI_SFB_SF_FWD,   HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_Q_PRQ,
        -1, "interD fwd.dev -- the probe is already on PRQ" },
      /* sfb_interC -- the probe crosses UPI and arrives on RRQ */
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_Q_RRQ,
        HI_SFB_Q_IRQ, "interC fwd.host"   },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_Q_RRQ,
        HI_SFB_Q_IRQ, "interC alloc.host" },
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_Q_RRQ, -1, "interC fwd x xsock"  },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_Q_RRQ, -1, "interC alloc x xsock"},
      /* a DEVICE row: the probe arrives on PRQ, so every HOST pressure needs a
       * witness pass and the device's own pressure does not. */
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV,  HI_SFB_SITE_HOME,  HI_SFB_Q_PRQ, -1, "interD alloc.dev"  },
      { HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,  HI_SFB_Q_PRQ,
        HI_SFB_Q_IRQ, "interD alloc.host" },
      { HI_SFB_SF_FWD,   HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK, HI_SFB_Q_PRQ,
        HI_SFB_Q_IRQ, "interD fwd x xsock"  },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        int got = hi_sfb_witness_q(T[i].sf, T[i].own, T[i].site, T[i].probe);
        CHECK(got == T[i].want, "%s: witness_q = %d, expected %d",
              T[i].line, got, T[i].want);
    }

    /* `fwd` straddles two queues when the pair does, `alloc` never does. */
    CHECK(hi_sfb_press_qmask(HI_SFB_SF_FWD, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK)
          == (HI_SFB_QBIT(HI_SFB_Q_IRQ) | HI_SFB_QBIT(HI_SFB_Q_RRQ)),
          "a fwd whose holder crossed UPI must be witnessable from both queues");
    CHECK(hi_sfb_press_qmask(HI_SFB_SF_ALLOC, HI_SFB_OWN_HOST, HI_SFB_SITE_XSOCK)
          == HI_SFB_QBIT(HI_SFB_Q_RRQ), "an xsock alloc is RRQ only");
    CHECK(hi_sfb_press_qmask(HI_SFB_SF_FWD, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME)
          == HI_SFB_QBIT(HI_SFB_Q_IRQ), "fwd.host is IRQ only");
    /* v2: the device's two pressures. `alloc.dev` is PRQ alone; `fwd.dev`
     * straddles because its pressure HOLDER is a home-socket core. */
    CHECK(hi_sfb_press_qmask(HI_SFB_SF_ALLOC, HI_SFB_OWN_DEV, HI_SFB_SITE_HOME)
          == HI_SFB_QBIT(HI_SFB_Q_PRQ), "alloc.dev is PRQ only");
    CHECK(hi_sfb_press_qmask(HI_SFB_SF_FWD, HI_SFB_OWN_DEV, HI_SFB_SITE_HOME)
          == HI_SFB_QBIT(HI_SFB_Q_PRQ),
          "fwd.dev is PRQ only -- its pressure holder is a HOLDER, not a "
          "second requester, so it does not put the pressure on IRQ");

    /* Out-of-range inputs answer "no witness pass", never a queue. */
    CHECK(hi_sfb_witness_q(HI_SFB_SF_FWD, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME,
                           (hi_sfb_q_t)7) == -1,
          "an unknown probe queue must not name a pass-5 queue");
    CHECK(hi_sfb_press_qmask((hi_sfb_sf_t)9, HI_SFB_OWN_HOST, HI_SFB_SITE_HOME) == 0,
          "an unknown press_sf must have an empty mask");
    CHECK(hi_sfb_press_qmask(HI_SFB_SF_FWD, HI_SFB_OWN_HOST, (hi_sfb_site_t)5) == 0,
          "an unknown press_site must have an empty mask");

    /* hi_sfb_q_t and home_interf_probe.c's sfb_q_t are cast into each other. */
    CHECK(HI_SFB_Q_IRQ == 0 && HI_SFB_Q_PRQ == 1 && HI_SFB_Q_RRQ == 2
          && HI_SFB_NQ == 3, "the queue enum order is load-bearing");
}

/* ---- v2.1's PIN CONSTRUCTION (ds §14): three gates and the parameter table -
 *
 * The construction is arithmetic over four numbers -- P, N_dev, K and the 25
 * ways of a set -- and every one of them is known before a line is allocated.
 * That is exactly why they are gated HERE: a set that got P-1 pin lines, or a
 * family that put 5 lines in one set instead of 4, produces a perfectly clean
 * CSV answering a different question, and no counter downstream can tell.  So
 * both histogram gates are EXACT on both sides, and hi_sfb_pin_check() refuses
 * at parse time rather than at run time. */
static void test_pin(void)
{
    /* --- G14's first half, the PIN form: exactly K sets, exactly N_dev each */
    uint32_t h[64];
    for (int i = 0; i < 64; i++) h[i] = 0;
    for (int i = 0; i < 32; i++) h[i] = 4;
    CHECK(hi_sfb_gate_dev_hist_exact(h, 64, 32, 4) == 1,
          "32 sets holding exactly 4 lines each is the v2.1 family");
    h[31] = 0;
    CHECK(hi_sfb_gate_dev_hist_exact(h, 64, 32, 4) == 0,
          "31 sets is not 32 -- a set the family never reaches is a set whose "
          "pin lines have nothing to evict");
    h[31] = 4; h[7] = 5;
    CHECK(hi_sfb_gate_dev_hist_exact(h, 64, 32, 4) == 0,
          "5 lines in one set is over N* -- the DCOH would release lines "
          "itself and f_dev would stop meaning what its name says");
    h[7] = 3;
    CHECK(hi_sfb_gate_dev_hist_exact(h, 64, 32, 4) == 0,
          "3 lines in one set breaks P + N_dev >= 26 in that set");
    h[7] = 4;
    CHECK(hi_sfb_gate_dev_hist_exact(NULL, 64, 32, 4) == 0, "NULL is refused");
    CHECK(hi_sfb_gate_dev_hist_exact(h, 64, 32, 0) == 0, "N_dev 0 is refused");

    /* THE TWO HISTOGRAM GATES DISAGREE ON THE SAME FAMILY, ON PURPOSE.  v2
     * needed 32+ lines per set so the filter would overflow by itself; v2.1
     * needs exactly 4, because the HOST supplies the ways.  A 4-per-set family
     * must therefore PASS the new gate and FAIL the old one -- if it ever
     * passed both, one of them has stopped saying what it says. */
    CHECK(hi_sfb_gate_dev_hist(h, 64, HI_SFB_G14_SET_MIN) == 0,
          "the v2 gate must REJECT a 4-per-set family");

    /* --- G-P, the pin list: exactly K sets, exactly P each ---------------- */
    uint32_t pin[64];
    for (int i = 0; i < 64; i++) pin[i] = 0;
    for (int i = 0; i < 32; i++) pin[i] = 22;
    CHECK(hi_sfb_gate_pin_hist(pin, 64, 32, 22) == 1, "22 ways in each of 32 sets");
    pin[5] = 21;
    CHECK(hi_sfb_gate_pin_hist(pin, 64, 32, 22) == 0,
          "one short set is a set that never overflows -- a `pinfit` set "
          "hiding inside a `victim` line");
    pin[5] = 23;
    CHECK(hi_sfb_gate_pin_hist(pin, 64, 32, 22) == 0, "one long set is refused too");
    pin[5] = 22; pin[9] = 0;
    CHECK(hi_sfb_gate_pin_hist(pin, 64, 32, 22) == 0, "31 sets is not K");
    CHECK(hi_sfb_gate_pin_hist(NULL, 64, 32, 22) == 0, "NULL is refused");

    /* --- G16, the twin control is quiet ----------------------------------- */
    CHECK(hi_sfb_gate_pinfit(0.005, 0) == 1, "a quiet pinfit line passes");
    CHECK(hi_sfb_gate_pinfit(0.03, 0) == 0,
          "0.03 inserts/op on a host row is the pin pool NOT holding its ways");
    CHECK(hi_sfb_gate_pinfit(0.03, 1) == 1,
          "the device-probe row's bound is wider: port 1 rides the same PRQ");
    CHECK(hi_sfb_gate_pinfit(0.9, 1) == 0, "one insert per op is not `fits`");
    CHECK(hi_sfb_gate_pinfit(-1.0, 0) == 0,
          "an unmeasured ratio is not a pass -- G16 is the gate ON the "
          "construction, so it must fail closed");

    /* --- the parameter table (ds §14.6) ----------------------------------- */
    char why[256];
    /* 22 + 4 = 26 > 25: the filter must choose.  That is the victim line. */
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_VICTIM, 22, 128, 32, why, sizeof why) == 0,
          "22 ways + 4 device lines is the victim line");
    /* 21 + 4 = 25: everything fits.  That is the twin, and it is NOT a victim. */
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_VICTIM, 21, 128, 32, why, sizeof why) == -1,
          "21 + 4 fits in 25 ways, so it cannot be a `victim` line");
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_PINFIT, 21, 128, 32, why, sizeof why) == 0,
          "21 + 4 IS the pinfit twin");
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_PINFIT, 22, 128, 32, why, sizeof why) == -1,
          "22 + 4 overflows, so it is the victim line and not its control");
    /* N_dev must divide out whole and stay under the measured N*. */
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_VICTIM, 22, 256, 32, why, sizeof why) == -1,
          "8 lines per set is over N* in [4,8) -- the DCOH releases its own");
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_VICTIM, 22, 100, 32, why, sizeof why) == -1,
          "100 / 32 is not a whole N_dev");
    /* A pin pool under any other label is an unaccounted host stream on CHA X. */
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_CLEANEVICT, 22, 128, 32, why, sizeof why) == -1,
          "cleanevict + a pin pool is refused");
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_ASSOC, 22, 16, 1, why, sizeof why) == -1,
          "assoc + a pin pool is refused");
    /* No pin pool: legal everywhere EXCEPT under the twin's own label, which
     * without a pin pool is just a device alloc wearing a control's name. */
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_CLEANEVICT, 0, 8192, 0, why, sizeof why) == 0,
          "no pin pool is the ordinary case");
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_PINFIT, 0, 128, 32, why, sizeof why) == -1,
          "pinfit without a pin pool is not a control");
    /* Every refusal must SAY something -- the CLI prints @why back verbatim. */
    why[0] = '\0';
    (void)hi_sfb_pin_check(HI_SFB_REL_BY_VICTIM, 21, 128, 32, why, sizeof why);
    CHECK(why[0] != '\0', "a refusal must fill @why");
    CHECK(hi_sfb_pin_check(HI_SFB_REL_BY_VICTIM, 21, 128, 32, NULL, 0) == -1,
          "a NULL @why is allowed and does not change the verdict");

    /* The constants the arithmetic above is written against. */
    CHECK(HI_SFB_WAYS == 25, "a host SF set holds 25 ways (field guide 4.1.5)");
    CHECK(HI_SFB_N_DEV_MAX == 4, "N* in [4,8) -- 4 is the power of two under it");
}

/* SCHEMA 6 = schema 5 plus five columns, and schema 5's 103 unchanged in place
 * (ds §14.8).  Same shape of check as test_schema5(): tokenise both and walk
 * them, so that a column INSERTED in the middle cannot pass as an append. */
static void test_schema6(void)
{
    const char *h = HI_CSV6_HEADER;
    size_t len = strlen(h);
    CHECK(len > 0 && h[len - 1] == '\n', "the header ends in a newline");
    CHECK(len > 1 && h[len - 2] != ',', "no trailing comma");
    CHECK(strstr(h, "schema_version,") == h, "schema_version is still column 0");
    CHECK(HI_SCHEMA6_VERSION == 6, "the version the CSV's column 0 carries");
    CHECK(hi_sfb_csv6_columns() == 108, "schema 6 has %d columns, expected 108",
          hi_sfb_csv6_columns());
    CHECK(hi_sfb_csv6_columns() == hi_sfb_csv5_columns() + 5,
          "schema 6 is schema 5 + 5");

    char c5[sizeof HI_CSV5_HEADER], c6[sizeof HI_CSV6_HEADER];
    memcpy(c5, HI_CSV5_HEADER, sizeof c5);
    memcpy(c6, HI_CSV6_HEADER, sizeof c6);
    int n5 = 0, n6 = 0;
    char *t5[256], *t6[256];
    for (char *t = strtok(c5, ",\n"); t && n5 < 256; t = strtok(NULL, ",\n"))
        t5[n5++] = t;
    for (char *t = strtok(c6, ",\n"); t && n6 < 256; t = strtok(NULL, ",\n"))
        t6[n6++] = t;
    CHECK(n6 == n5 + 5, "schema 6 tokenises to %d, schema 5 to %d", n6, n5);
    for (int i = 0; i < n5 && i < n6; i++)
        CHECK(!strcmp(t5[i], t6[i]),
              "column %d: schema 5 says %s, schema 6 says %s", i, t5[i], t6[i]);
    static const char *add[] = {
        "pin_ways", "pin_lines", "pin_gib_s", "pin_rfo_per_s", "f_dev",
    };
    for (int i = 0; i < 5; i++)
        CHECK(n6 > n5 + i && !strcmp(t6[n5 + i], add[i]),
              "appended column %d is %s, expected %s", i,
              n6 > n5 + i ? t6[n5 + i] : "(missing)", add[i]);

    CHECK(!strcmp(HI_SFB_PINFIT_UNPROVEN, "pinfit?"),
          "the unproven marker for the twin is %s", HI_SFB_PINFIT_UNPROVEN);
    CHECK(hi_sfb_release_parse(HI_SFB_PINFIT_UNPROVEN) == -1,
          "`pinfit?` must NOT parse back as a release -- it is a report");
    CHECK(hi_sfb_release_parse("pinfit") == HI_SFB_REL_BY_PINFIT,
          "`pinfit` IS an input, and it names the twin control");
}

/* SCHEMA 7 = schema 6 plus the CLST witness's three, and schema 6's 108
 * unchanged in place.  The reason it is a schema and not a side file: the
 * back-invalidation count only means anything NEXT TO the host-side counters
 * from the same window, and joining two files on (rep, rung, pass) after the
 * fact is how two windows get compared as one. */
static void test_schema7(void)
{
    const char *h = HI_CSV7_HEADER;
    size_t len = strlen(h);
    CHECK(len > 0 && h[len - 1] == '\n', "the header ends in a newline");
    CHECK(len > 1 && h[len - 2] != ',', "no trailing comma");
    CHECK(strstr(h, "schema_version,") == h, "schema_version is still column 0");
    CHECK(HI_SCHEMA7_VERSION == 7, "the version the CSV's column 0 carries");
    CHECK(hi_sfb_csv7_columns() == 111, "schema 7 has %d columns, expected 111",
          hi_sfb_csv7_columns());
    CHECK(hi_sfb_csv7_columns() == hi_sfb_csv6_columns() + 3,
          "schema 7 is schema 6 + 3");

    char c6[sizeof HI_CSV6_HEADER], c7[sizeof HI_CSV7_HEADER];
    memcpy(c6, HI_CSV6_HEADER, sizeof c6);
    memcpy(c7, HI_CSV7_HEADER, sizeof c7);
    int n6 = 0, n7 = 0;
    char *t6[256], *t7[256];
    for (char *t = strtok(c6, ",\n"); t && n6 < 256; t = strtok(NULL, ",\n"))
        t6[n6++] = t;
    for (char *t = strtok(c7, ",\n"); t && n7 < 256; t = strtok(NULL, ",\n"))
        t7[n7++] = t;
    CHECK(n7 == n6 + 3, "schema 7 tokenises to %d, schema 6 to %d", n7, n6);
    for (int i = 0; i < n6 && i < n7; i++)
        CHECK(!strcmp(t6[i], t7[i]),
              "column %d: schema 6 says %s, schema 7 says %s", i, t6[i], t7[i]);
    static const char *add[] = {
        "dev_snpinv_per_s", "clst_h2d_per_s", "clst_ok",
    };
    for (int i = 0; i < 3; i++)
        CHECK(n7 > n6 + i && !strcmp(t7[n6 + i], add[i]),
              "appended column %d is %s, expected %s", i,
              n7 > n6 + i ? t7[n6 + i] : "(missing)", add[i]);
    /* The BODY macro must carry no separator of its own -- whoever appends
     * owns it.  A trailing comma here would give schema 6 an empty 109th
     * column and nothing downstream would say so. */
    CHECK(strstr(HI_CSV6_HEADER_BODY, "f_dev") != NULL, "the body ends at f_dev");
    size_t bl = strlen(HI_CSV6_HEADER_BODY);
    CHECK(bl > 0 && HI_CSV6_HEADER_BODY[bl - 1] != ',',
          "HI_CSV6_HEADER_BODY must not end in a comma");
    CHECK(bl > 0 && HI_CSV6_HEADER_BODY[bl - 1] != '\n',
          "HI_CSV6_HEADER_BODY must not end in a newline");
}

/* ---- mixture_pressure (ds 2026-08-26): G22 and G23 -----------------------
 *
 * THE ONE THING THE PIN GATES ABOVE CANNOT SEE.  Every gate in test_pin()
 * counts HOST snoop-filter sets, and all of them passed on 2026-08-25 while
 * the device was thrashing: a DCOH bucket is PA[6] + PA[8..16] and PA[7] is a
 * kernel bit, so two SF sets that differ only in PA[7] are ONE bucket.  These
 * tests are that collapse written as arithmetic -- the 32-adjacent-set band
 * that read as "4 lines in each of 32 sets" from the host side and as "8 lines
 * in each of 16 buckets, against W = 4" from the device's.
 *
 * HI_LISTS_ALLOW_DCOH is spelled 0x7fd here rather than included: this file
 * tests hi_sfb, and the constant belongs to hi_lists.  If the two ever
 * disagree the probe is what breaks, and the probe passes the real one. */
#define ALLOW_DCOH 0x7fdu

static void test_mixture(void)
{
    uint32_t per_set[64], fold[64];
    int  nb = -1;
    long mx = -1;

    /* --- G23: the band that collapsed (device_cached_not_tracked §12) ----- */
    memset(per_set, 0, sizeof per_set);
    for (int s = 0; s < 32; s++) per_set[s] = 4;      /* 32 ADJACENT sets */
    CHECK(hi_sfb_gate_dev_hist_exact(per_set, 64, 32, 4) == 1,
          "the collapsed band passes every HOST-side gate -- that is why G23 "
          "has to exist");
    CHECK(hi_sfb_bucket_fold(per_set, 64, ALLOW_DCOH, fold, &nb, &mx) == 0,
          "the fold runs");
    CHECK(nb == 16, "32 adjacent sets are 16 DCOH buckets, got %d", nb);
    CHECK(mx == 8, "each of them holds 8 lines, got %ld", mx);
    CHECK(hi_sfb_gate_bucket(nb, mx, 32, HI_SFB_N_DEV_MAX) == 0,
          "8 lines against 4 ways is the family the device cannot hold");

    /* --- G23: the band --arena-band-bits 2045 builds --------------------- */
    memset(per_set, 0, sizeof per_set);
    for (int i = 0; i < 32; i++)                      /* free bits 0,2,3,4,5 */
        per_set[(i & 1) | ((i >> 1) << 2)] = 4;
    CHECK(hi_sfb_bucket_fold(per_set, 64, ALLOW_DCOH, fold, &nb, &mx) == 0,
          "the fold runs on the 1:1 band too");
    CHECK(nb == 32, "a 1:1 band is one bucket per set, got %d", nb);
    CHECK(mx == 4, "each bucket holds exactly N_dev, got %ld", mx);
    CHECK(hi_sfb_gate_bucket(nb, mx, 32, HI_SFB_N_DEV_MAX) == 1,
          "32 buckets of 4 is the mixture construction");

    /* THE TWO CONDITIONS CATCH DIFFERENT FAILURES, so both are tested alone. */
    CHECK(hi_sfb_gate_bucket(31, 4, 32, HI_SFB_N_DEV_MAX) == 0,
          "31 buckets is a band whose sets are not 1:1 with buckets");
    CHECK(hi_sfb_gate_bucket(32, 5, 32, HI_SFB_N_DEV_MAX) == 0,
          "5 lines in one bucket is over W even with the count right");
    CHECK(hi_sfb_gate_bucket(32, 0, 32, HI_SFB_N_DEV_MAX) == 0,
          "an empty family is not a pass");
    CHECK(hi_sfb_bucket_fold(NULL, 64, ALLOW_DCOH, fold, &nb, &mx) == -1,
          "NULL is refused");
    CHECK(hi_sfb_bucket_fold(per_set, 0, ALLOW_DCOH, fold, &nb, &mx) == -1,
          "an empty set space is refused");

    /* allow == every bit is the identity: buckets are sets. */
    CHECK(hi_sfb_bucket_fold(per_set, 64, 0xffffffffu, fold, &nb, &mx) == 0
          && nb == 32 && mx == 4,
          "with every bit allowed a bucket IS a set");

    /* --- G22: the device's own answer, as a latency --------------------- */
    CHECK(hi_sfb_gate_resident(1e9 / 120.0) == 1,
          "120 ns/op is dcoh_geometry's measured hit");
    CHECK(hi_sfb_gate_resident(1e9 / 176.0) == 1,
          "176 ns/op is a hit with this construction's interference on it");
    CHECK(hi_sfb_gate_resident(1e9 / 300.0) == 1, "the bound itself passes");
    CHECK(hi_sfb_gate_resident(1e9 / 301.0) == 0, "one ns over does not");
    CHECK(hi_sfb_gate_resident(1e9 / 517.0) == 0, "t_cold is not residency");
    CHECK(hi_sfb_gate_resident(1e9 / 769.0) == 0,
          "769 ns/op is t_thrash -- the §12 arena, which every host-side gate "
          "called perfect");
    CHECK(hi_sfb_gate_resident(0.0) == 0,
          "not measured is not a pass -- G22 fails closed, like G16");
    CHECK(hi_sfb_gate_resident(-1.0) == 0, "and so does an empty column");

    /* The two bits are distinct and above every bit already spent. */
    CHECK((HI_SFB_GATE_RESIDENT & HI_SFB_GATE_BUCKET) == 0,
          "G22 and G23 must not share a bit");
    CHECK((HI_SFB_GATE_RESIDENT & (HI_SFB_GATE_PRESS_HOLDER
                                   | HI_SFB_GATE_WALK
                                   | HI_SFB_GATE_SAMPLES)) == 0,
          "G22's bit is unused elsewhere");
    CHECK((HI_SFB_GATE_RESIDENT & HI_SFB_GATE_FORGIVEN) == 0
          && (HI_SFB_GATE_BUCKET & HI_SFB_GATE_FORGIVEN) == 0,
          "neither is forgiven by --strict: a non-resident family voids the "
          "cell's whole reading");
    CHECK((HI_SFB_GATE_RESIDENT & HI_SFB_GATE_CELL_VOID) == 0,
          "G22 is SYSTEMATIC -- it stops the run, it does not void one cell");
}

/* ---- THE MIXTURE LINE (mixture-line ds §2, §4.1, §5.2, §7) -------------- */
static void test_mix(void)
{
    const char *why;

    /* --- the matrix.  One cell per cha_rel on an LS-home row, nothing else. */
    CHECK(hi_sfb_combo_ok(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX, HI_SFB_SITE_HOME,
                          HI_SFB_REL_SAME, 1, &why) == 1, "alloc.mix x same");
    CHECK(hi_sfb_combo_ok(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX, HI_SFB_SITE_HOME,
                          HI_SFB_REL_DIFF, 1, &why) == 1, "alloc.mix x diff");
    CHECK(hi_sfb_combo_ok(HI_SFB_SF_FWD, HI_SFB_OWN_MIX, HI_SFB_SITE_HOME,
                          HI_SFB_REL_SAME, 1, &why) == 0 && why,
          "fwd.mix is additive by construction and is not a cell");
    CHECK(hi_sfb_combo_ok(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX, HI_SFB_SITE_HOME,
                          HI_SFB_REL_SAME, 0, &why) == 0 && why,
          "an RS-home row does not track the device in its snoop filter");
    CHECK(hi_sfb_combo_ok(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX, HI_SFB_SITE_XSOCK,
                          HI_SFB_REL_SAME, 1, &why) == 0 && why,
          "press_site names half of this pressure only");
    CHECK(hi_sfb_combo_ok(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX, HI_SFB_SITE_HOME,
                          HI_SFB_REL_SAME_SET, 1, &why) == 0 && why,
          "same_set is unsettled for the host rows too");

    /* --- the release column is the HOST half's, and only that. */
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX,
                             HI_SFB_REL_SAME, -1) == HI_SFB_REL_BY_VICTIM,
          "mix defaults to the host half's capacity victim");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX,
                             HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_VICTIM) == HI_SFB_REL_BY_VICTIM,
          "asking for it by name is the same cell");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX,
                             HI_SFB_REL_SAME,
                             HI_SFB_REL_BY_CLEANEVICT) == -1,
          "a 16-core cold-read pool cannot send CleanEvict");
    CHECK(hi_sfb_release_for(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX,
                             HI_SFB_REL_SAME, HI_SFB_REL_BY_PINFIT) == -1,
          "pinfit belongs to v2.1's pin construction");

    /* --- the queues.  BOTH, and the witness is always the other one. */
    unsigned m = hi_sfb_press_qmask(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX,
                                    HI_SFB_SITE_HOME);
    CHECK(m == (HI_SFB_QBIT(HI_SFB_Q_IRQ) | HI_SFB_QBIT(HI_SFB_Q_PRQ)),
          "the cold-read pool is on IRQ and port 0 on PRQ, both at once");
    CHECK(hi_sfb_witness_q(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX, HI_SFB_SITE_HOME,
                           HI_SFB_Q_IRQ) == HI_SFB_Q_PRQ,
          "a host probe (IRQ) still needs a fifth pass for the device half -- "
          "pass 1 is blind to every device op, and G-M4 is read from it");
    CHECK(hi_sfb_witness_q(HI_SFB_SF_ALLOC, HI_SFB_OWN_MIX, HI_SFB_SITE_HOME,
                           HI_SFB_Q_PRQ) == HI_SFB_Q_IRQ,
          "and a device probe would need the host half's queue instead");

    /* --- the ladder's arithmetic (mixture-line ds §4.1, as implemented). */
    double mops = -1.0;
    CHECK(hi_sfb_mix_dev_mops(0.0, 0.5, &mops) == 0 && mops == 0.0,
          "the parked rung parks both halves");
    CHECK(hi_sfb_mix_dev_mops(1.0, 0.5, &mops) == 0
          && mops > 16.777 && mops < 16.778,
          "1 GiB/s host at r = 0.5 is 16.777 Mop/s of 64 B device reads, "
          "got %.6f", mops);
    CHECK(hi_sfb_mix_dev_mops(2.5, 0.5, &mops) == 0
          && mops > 41.94 && mops < 41.95,
          "the top rung: 2.5 GiB/s host, %.4f Mop/s device", mops);
    /* r is the DEVICE's share, so r = 0.25 gives the device a THIRD of the
     * host's bytes, not a quarter of them. */
    CHECK(hi_sfb_mix_dev_mops(1.0, 0.25, &mops) == 0
          && mops > 5.592 && mops < 5.593,
          "r = 0.25 -> dev/host = 1/3, got %.6f Mop/s", mops);
    CHECK(hi_sfb_mix_dev_mops(1.0, 0.0, &mops) == -1
          && hi_sfb_mix_dev_mops(1.0, 1.0, &mops) == -1,
          "r = 0 and r = 1 are the two PURE lines, not mixtures");
    CHECK(hi_sfb_mix_dev_mops(1.0, 0.5, NULL) == -1, "NULL out refused");

    /* --- G-M1, each half against its own command. */
    CHECK(hi_sfb_gate_mix_rate(1.00, 1.00) == 1, "exact");
    CHECK(hi_sfb_gate_mix_rate(1.04, 1.00) == 1, "plus 4 percent passes");
    CHECK(hi_sfb_gate_mix_rate(0.96, 1.00) == 1, "minus 4 percent passes");
    CHECK(hi_sfb_gate_mix_rate(1.06, 1.00) == 0, "plus 6 percent does not");
    CHECK(hi_sfb_gate_mix_rate(0.94, 1.00) == 0, "minus 6 percent does not");
    CHECK(hi_sfb_gate_mix_rate(0.0, 0.0) == 1, "the parked rung is not judged");
    CHECK(hi_sfb_gate_mix_rate(-1.0, 1.0) == 0, "not measured is not a pass");

    /* --- G-M2, the achieved mixture. */
    double r = -1.0;
    CHECK(hi_sfb_gate_mix_ratio(1.0e9, 1.0e9, 0.5, &r) == 1
          && r > 0.4999 && r < 0.5001, "half and half is r = %.4f", r);
    CHECK(hi_sfb_gate_mix_ratio(1.074e9, 1.0e9, 0.5, &r) == 1
          && r > 0.482 && r < 0.483,
          "ds §4.1's own GiB/s-vs-GB/s table lands at r = %.4f, inside the "
          "band -- which is why the tolerance is 0.05 and not 0.01", r);
    CHECK(hi_sfb_gate_mix_ratio(1.0e9, 1.5e9, 0.5, &r) == 0 && r > 0.59,
          "60/40 is not the mixture that was commanded (r = %.4f)", r);
    CHECK(hi_sfb_gate_mix_ratio(0.0, 0.0, 0.5, &r) == 0,
          "no pressure at all is not a mixture, whatever the rung says");
    CHECK(hi_sfb_gate_mix_ratio(1.0e9, 0.0, 0.5, &r) == 0 && r == 0.0,
          "a dead device half is exactly the failure this gate is for");

    /* --- G-M3, the two arenas share their sets. */
    {
        uint32_t dev[8]  = { 0, 4, 4, 0, 4, 0, 0, 0 };
        uint32_t host[8] = { 64, 64, 64, 64, 64, 64, 0, 0 };
        int un = -1;
        CHECK(hi_sfb_gate_mix_sets(dev, host, 8, &un) == 1 && un == 0,
              "every set the family touches holds host lines too");
        /* The host side may reach sets the device does not -- 65536 lines
         * over 1024 sets against 8192 -- and that is not a failure. */
        uint32_t dev2[8] = { 0, 4, 4, 0, 4, 0, 4, 0 };
        CHECK(hi_sfb_gate_mix_sets(dev2, host, 8, &un) == 0 && un == 1,
              "set 6 is the device's alone: two pure lines side by side, "
              "which would read as `additive` for the wrong reason");
        uint32_t none[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
        CHECK(hi_sfb_gate_mix_sets(none, host, 8, &un) == 0,
              "a family that touches nothing is not a pass");
        CHECK(hi_sfb_gate_mix_sets(NULL, host, 8, &un) == 0
              && hi_sfb_gate_mix_sets(dev, host, 0, &un) == 0,
              "bad arguments fail closed");
    }

    /* --- the gate bit. */
    CHECK((HI_SFB_GATE_MIX_RATE & (HI_SFB_GATE_RESIDENT | HI_SFB_GATE_BUCKET
                                   | HI_SFB_GATE_CLST | HI_SFB_GATE_WALK
                                   | HI_SFB_GATE_PRESS_HOLDER)) == 0,
          "G-M1/G-M2's bit is unused elsewhere");
    CHECK((HI_SFB_GATE_MIX_RATE & HI_SFB_GATE_FORGIVEN) == 0,
          "--strict does not forgive a cell whose x is not the x it claims");
    CHECK((HI_SFB_GATE_MIX_RATE & HI_SFB_GATE_CELL_VOID) == 0,
          "one generator throttling the other is SYSTEMATIC: it stops the "
          "run, it does not void one cell");
}

/* SCHEMA 8 = schema 7 + the five mixture columns (mixture-line ds §7). */
static void test_schema8(void)
{
    const char *h = HI_CSV8_HEADER;
    size_t len = strlen(h);
    CHECK(len > 0 && h[len - 1] == '\n', "the header ends in a newline");
    CHECK(len > 1 && h[len - 2] != ',', "no trailing comma");
    CHECK(strstr(h, "schema_version,") == h, "schema_version is still column 0");
    CHECK(HI_SCHEMA8_VERSION == 8,
          "the ds calls it 7; 7 was taken by --clst the same day");
    CHECK(hi_sfb_csv8_columns() == hi_sfb_csv7_columns() + 5,
          "schema 8 is schema 7 + 5 (got %d vs %d)", hi_sfb_csv8_columns(),
          hi_sfb_csv7_columns());

    char c7[sizeof HI_CSV7_HEADER], c8[sizeof HI_CSV8_HEADER];
    memcpy(c7, HI_CSV7_HEADER, sizeof c7);
    memcpy(c8, HI_CSV8_HEADER, sizeof c8);
    int n7 = 0, n8 = 0;
    char *t7[256], *t8[256];
    for (char *t = strtok(c7, ",\n"); t && n7 < 256; t = strtok(NULL, ",\n"))
        t7[n7++] = t;
    for (char *t = strtok(c8, ",\n"); t && n8 < 256; t = strtok(NULL, ",\n"))
        t8[n8++] = t;
    CHECK(n8 == n7 + 5, "schema 8 tokenises to %d, schema 7 to %d", n8, n7);
    for (int i = 0; i < n7 && i < n8; i++)
        CHECK(!strcmp(t7[i], t8[i]),
              "column %d: schema 7 says %s, schema 8 says %s", i, t7[i], t8[i]);
    static const char *add[] = {
        "mix_ratio", "mix_host_gib_s", "mix_dev_mops",
        "press_bytes_per_s_host", "press_bytes_per_s_dev",
    };
    for (int i = 0; i < 5; i++)
        CHECK(n8 > n7 + i && !strcmp(t8[n7 + i], add[i]),
              "appended column %d is %s, expected %s", i,
              n8 > n7 + i ? t8[n7 + i] : "(missing)", add[i]);
}

/* ---- THE MIXTURE-RESIDENT LINE (ds 2026-08-26-sfb-mixture-resident) ------ */

/* The arm ladder expands INSIDE the rung, and an absent ladder changes
 * nothing.  Both halves matter: the interleaving is what keeps machine drift
 * out of an arm-minus-arm difference, and the no-arms path is every other
 * line in the repo. */
static void test_mixres_plan(void)
{
    static const double       rungs[]  = { 0, 1, 2.5 };
    static const hi_sfb_rel_t rels[]   = { HI_SFB_REL_SAME, HI_SFB_REL_DIFF };
    static const int          passes[] = { 1, 4, 5 };
    static const hi_sfb_mix_arm_t arms[] = { HI_SFB_ARM_HOST_ONLY,
                                             HI_SFB_ARM_RESIDENT,
                                             HI_SFB_ARM_NONRES };
    hi_sfb_cell_t cells[4096];
    hi_sfb_plan_cfg_t cfg = {
        .rungs = rungs, .nrungs = 3, .rels = rels, .nrels = 2,
        .passes = passes, .npasses = 3, .reps = 2, .pass34_ends_only = 0,
        .arms = arms, .narms = 3,
    };
    int n = hi_sfb_plan(&cfg, cells, 4096);
    CHECK(n == 2 * 3 * 3 * 3 * 2, "plan is %d cells, expected %d",
          n, 2 * 3 * 3 * 3 * 2);

    /* THE ARM IS INSIDE THE RUNG: every arm of one rung is collected before
     * the rung changes, so the three arms of a difference are minutes apart
     * at worst instead of a campaign apart. */
    for (int i = 0; i < n; i++) {
        int per_arm = 3 /* passes */ * 2 /* rels */;
        int per_rung = per_arm * 3 /* arms */;
        int within = i % per_rung;
        CHECK(cells[i].arm == arms[within / per_arm],
              "cell %d: arm %d, expected %d", i, (int)cells[i].arm,
              (int)arms[within / per_arm]);
    }
    /* ... and the rung really does hold still across the three arms. */
    for (int i = 0; i + 17 < n; i += 18)
        for (int j = 1; j < 18; j++)
            CHECK(cells[i].rung_gib_s == cells[i + j].rung_gib_s
                  && cells[i].rep == cells[i + j].rep,
                  "cells %d..%d are not one (rep, rung) block", i, i + j);

    /* NO ARMS = one implicit arm, and nothing else moves. */
    hi_sfb_plan_cfg_t old = cfg;
    old.arms = NULL; old.narms = 0;
    int m = hi_sfb_plan(&old, cells, 4096);
    CHECK(m == 2 * 3 * 3 * 2, "arm-less plan is %d cells, expected %d",
          m, 2 * 3 * 3 * 2);
    for (int i = 0; i < m; i++)
        CHECK(cells[i].arm == HI_SFB_ARM_HOST_ONLY,
              "cell %d of an arm-less plan carries arm %d", i,
              (int)cells[i].arm);

    CHECK(hi_sfb_mix_arm_parse("resident") == HI_SFB_ARM_RESIDENT
          && hi_sfb_mix_arm_parse("nonres") == HI_SFB_ARM_NONRES
          && hi_sfb_mix_arm_parse("host_only") == HI_SFB_ARM_HOST_ONLY
          && hi_sfb_mix_arm_parse("hostonly") < 0,
          "arm names round-trip and a near-miss is refused");
}

/* The four arithmetic results (ds §5.4), and the two places each of them is
 * allowed to say NOTHING rather than zero. */
static void test_mixres_math(void)
{
    double m = -1.0;
    CHECK(hi_sfb_miss_frac(120.0, 120.0, 517.5, &m) == 0 && m == 0.0,
          "t_op at t_hit is a zero miss fraction (got %.4f)", m);
    CHECK(hi_sfb_miss_frac(517.5, 120.0, 517.5, &m) == 0 && m == 1.0,
          "t_op at t_cold is every op missing (got %.4f)", m);
    CHECK(hi_sfb_miss_frac(318.75, 120.0, 517.5, &m) == 0
          && m > 0.499 && m < 0.501,
          "halfway is half the ops (got %.4f)", m);
    /* THE CLAMP IS THE POINT.  A hit warmer than the calibration reads a few
     * ns under t_hit, and a negative miss fraction would propagate into
     * dev_miss_per_s as a negative rate. */
    CHECK(hi_sfb_miss_frac(110.0, 120.0, 517.5, &m) == 0 && m == 0.0,
          "a t_op under t_hit clamps to 0, not negative (got %.4f)", m);
    CHECK(hi_sfb_miss_frac(900.0, 120.0, 517.5, &m) == 0 && m == 1.0,
          "a thrashing t_op clamps to 1 (got %.4f)", m);
    CHECK(hi_sfb_miss_frac(300.0, 517.5, 120.0, &m) != 0,
          "unordered reference times are refused");

    double f = -1.0;
    CHECK(hi_sfb_f_dev_lb(1.0e6, 3.0e6, &f) == 0 && f > 0.249 && f < 0.251,
          "1 M device victims against 3 M host is a quarter (got %.4f)", f);
    /* NOTHING EVICTED ANYTHING IS NOT A ZERO SHARE: the column must go out
     * empty, so the helper refuses rather than answering 0. */
    CHECK(hi_sfb_f_dev_lb(0.0, 0.0, &f) != 0,
          "no victims at all has no share to report");
    CHECK(hi_sfb_f_dev_lb(0.0, 5.0e6, &f) == 0 && f == 0.0,
          "a device that missed nothing while the host evicted IS a zero share");

    double c = -1.0;
    /* 3 extra uncore-cycles per insert x 100 M inserts/s over 1 M victims/s
     * = 300 per victim, which is what sf_evict_ack measured in ns. */
    CHECK(hi_sfb_c_dev(184.0, 181.0, 1.0e8, 1.0e6, &c) == 0
          && c > 299.9 && c < 300.1,
          "c_dev is (occ delta) x inserts / victims (got %.3f)", c);
    CHECK(hi_sfb_c_dev(184.0, 181.0, 1.0e8, 0.0, &c) != 0,
          "no device victims means no per-victim price");

    CHECK(hi_sfb_gate_mixres_host(2.00e9, 2.02e9) == 1,
          "1 %% apart is the same host rate");
    CHECK(hi_sfb_gate_mixres_host(1.80e9, 2.00e9) == 0,
          "10 %% apart is the device throttling the pool");
    CHECK(hi_sfb_gate_mixres_host(2.00e9, 0.0) == 1,
          "no reference yet is not this cell's failure");
}

/* SCHEMA 9 = schema 8 + six, and schema 8 is unmoved under it. */
static void test_schema9(void)
{
    const char *h = HI_CSV9_HEADER;
    size_t len = strlen(h);
    CHECK(len > 0 && h[len - 1] == '\n', "the header ends in a newline");
    CHECK(len > 1 && h[len - 2] != ',', "no trailing comma");
    CHECK(strstr(h, "schema_version,") == h, "schema_version is still column 0");
    CHECK(HI_SCHEMA9_VERSION == 9, "schema 9 is 9");
    CHECK(hi_sfb_csv9_columns() == hi_sfb_csv8_columns() + 6,
          "schema 9 is schema 8 + 6 (got %d vs %d)", hi_sfb_csv9_columns(),
          hi_sfb_csv8_columns());

    char c8[sizeof HI_CSV8_HEADER], c9[sizeof HI_CSV9_HEADER];
    memcpy(c8, HI_CSV8_HEADER, sizeof c8);
    memcpy(c9, HI_CSV9_HEADER, sizeof c9);
    int n8 = 0, n9 = 0;
    char *t8[256], *t9[256];
    for (char *t = strtok(c8, ",\n"); t && n8 < 256; t = strtok(NULL, ",\n"))
        t8[n8++] = t;
    for (char *t = strtok(c9, ",\n"); t && n9 < 256; t = strtok(NULL, ",\n"))
        t9[n9++] = t;
    CHECK(n9 == n8 + 6, "schema 9 tokenises to %d, schema 8 to %d", n9, n8);
    for (int i = 0; i < n8 && i < n9; i++)
        CHECK(!strcmp(t8[i], t9[i]),
              "column %d: schema 8 says %s, schema 9 says %s", i, t8[i], t9[i]);
    static const char *add9[] = {
        "mix_arm", "arena_band_bits", "dev_t_op_ns",
        "dev_miss_frac", "dev_miss_per_s", "f_dev_lb",
    };
    for (int i = 0; i < 6; i++)
        CHECK(n9 > n8 + i && !strcmp(t9[n8 + i], add9[i]),
              "appended column %d is %s, expected %s", i,
              n9 > n8 + i ? t9[n8 + i] : "(missing)", add9[i]);
}

int main(void)
{
    test_names();
    test_owner_v1();
    test_matrix();
    test_release();
    test_plan();
    test_gates();
    test_gate_dev();
    test_gate_bits();
    test_schema();
    test_schema5();
    test_witness_q();
    test_pin();
    test_mixture();
    test_schema6();
    test_schema7();
    test_mix();
    test_schema8();
    test_mixres_plan();
    test_mixres_math();
    test_schema9();
    printf("hi_sfb_test: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
