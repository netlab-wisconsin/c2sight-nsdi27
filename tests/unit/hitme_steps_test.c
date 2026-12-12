/**
 * File: tests/unit/hitme_steps_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The long-term defence against the silently-dropped build step
 *   (doc/specs/2026-08-22-hitme-remote-m-oracle-ds.zh.md section 9.1).
 *
 *   WHAT WENT WRONG, AND WHY A TEST IS WORTH IT. sx_do_step() -- the two-core
 *   candidate builder inside hitme_warm_cold_probe.c -- ended in
 *   `default: break`. A build sequence naming a step it did not implement was
 *   therefore executed as a NO-OP: the K candidates were never built, the
 *   victim survived every K, and the run reported a flat ladder. A flat
 *   ladder is a publishable-looking negative result, so nothing downstream
 *   would have questioned it. The v2 remote-M construction's entire candidate
 *   build is ONE ST_STORE_REQ, which is precisely the case that fell through.
 *
 *   The fix has two halves that check each other: sx_do_step() now aborts on
 *   any step hb_step_twocore() rejects, and aborts again in its own `default:`
 *   if a step passes the predicate with no case behind it. This test pins the
 *   third side of the triangle -- that the ARM TABLES only ever hand the
 *   two-core builder steps it implements -- and it runs on a laptop, so it
 *   fails at `make check` time rather than mid-run on the rig.
 *
 *   No root, no FPGA, no MSR.
 */

#include <stdio.h>
#include <string.h>

#include "../../src/experiments/host_directory/hitme_build_steps.h"

static int fails;
#define CHECK(cond, ...) do {                                             \
        if (!(cond)) { fails++;                                           \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                 \
            printf(__VA_ARGS__); printf("\n"); }                          \
    } while (0)

/* Every candidate-build arm goes through sx_cand_build() -> sx_do_step(), so
 * every step in every one of them must be implemented. This is the assertion
 * that would have caught alloc_m_rem's ST_STORE_REQ before it ever ran. */
static void t_candidate_arms_are_buildable(void)
{
    for (int a = 0; a < HM_A_ALL_N; a++) {
        step_t bad = ST_END;
        int ok = hb_build_twocore_ok(HM_ARMS[a].build, &bad);
        CHECK(ok, "candidate arm %s uses step %s, which the two-core builder "
              "does not implement", HM_ARMS[a].name, hb_step_name(bad));
        CHECK(HM_ARMS[a].name != NULL && HM_ARMS[a].name[0],
              "candidate arm %d has no name", a);
    }
}

/* The v2 arms are the ones the new mode drives through the same builder. */
static void t_v2_arms_are_buildable(void)
{
    static const char *v2[] = { "warm_m_rem", "local_only" };
    for (unsigned i = 0; i < sizeof v2 / sizeof v2[0]; i++) {
        const arm_t *A = NULL;
        for (int a = 0; a < NUM_ARMS; a++)
            if (!strcmp(ARMS[a].name, v2[i])) A = &ARMS[a];
        CHECK(A != NULL, "arm %s is missing from ARMS[]", v2[i]);
        if (!A) continue;
        step_t bad = ST_END;
        CHECK(hb_build_twocore_ok(A->build, &bad),
              "arm %s uses step %s, which the two-core builder does not "
              "implement", v2[i], hb_step_name(bad));
        CHECK(A->timed_home == 1,
              "arm %s must time the HOME cpu's load: the whole point of v2 is "
              "that the prober is on the home socket", v2[i]);
    }
}

/* The exact build sequences, pinned step by step. A "harmless" edit here is
 * how a construction silently stops constructing: drop warm_m_rem's home
 * store and the remote RFO is served from memory, which allocates NOTHING
 * (measured) while every gate downstream still reports a tidy-looking run. */
static void t_v2_construction_is_one_step(void)
{
    static const step_t want_warm[]  = { ST_STORE_HOME, ST_STORE_REQ, ST_END };
    static const step_t want_local[] = { ST_STORE_HOME, ST_END };
    static const step_t want_nofwd[] = { ST_STORE_REQ, ST_END };
    struct { const char *arm; const step_t *want; } want[] = {
        { "warm_m_rem",       want_warm  },
        { "local_only",       want_local },
        { "warm_m_rem_nofwd", want_nofwd },
    };
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
        const arm_t *A = NULL;
        for (int a = 0; a < NUM_ARMS; a++)
            if (!strcmp(ARMS[a].name, want[i].arm)) A = &ARMS[a];
        if (!A) { CHECK(0, "arm %s missing", want[i].arm); continue; }
        for (int k = 0; k < MAX_STEPS; k++) {
            CHECK(A->build[k] == want[i].want[k],
                  "arm %s build[%d] = %s, want %s", want[i].arm, k,
                  hb_step_name(A->build[k]), hb_step_name(want[i].want[k]));
            if (want[i].want[k] == ST_END) break;
        }
    }
    /* The home store is the step that makes the remote RFO be served by a
     * FORWARD, and only a forward allocates a HitMe entry on this part
     * (measured, doc/opened_issues/hitme_remote_m_oracle/README.md section 3).
     * Dropping it turns the candidate build into a silent no-op that still
     * looks like a working run -- exactly the v2.0 failure. */
    CHECK(HM_ARMS[HM_A_ALLOC_M_REM].build[0] == ST_STORE_HOME
       && HM_ARMS[HM_A_ALLOC_M_REM].build[1] == ST_STORE_REQ
       && HM_ARMS[HM_A_ALLOC_M_REM].build[2] == ST_END,
          "candidate arm alloc_m_rem must be ST_STORE_HOME then ST_STORE_REQ "
          "-- a remote store alone allocates nothing");
    CHECK(!strcmp(HM_ARMS[HM_A_ALLOC_M_REM].name, "alloc_m_rem"),
          "HM_A_ALLOC_M_REM names %s", HM_ARMS[HM_A_ALLOC_M_REM].name);
    CHECK(!strcmp(HM_ARMS[HM_A_LOCAL_ONLY].name, "local_only"),
          "HM_A_LOCAL_ONLY names %s", HM_ARMS[HM_A_LOCAL_ONLY].name);
}

/* The legacy selectable set must stay exactly three, in order: --candidate-arm
 * all means these for --hitme-size / --hitme-ways, and the settled Stage A/C
 * results were taken with them. The v2 entries live above HM_A_N so that
 * adding them cannot change what those older modes sweep. */
static void t_legacy_candidate_set_is_frozen(void)
{
    static const char *legacy[HM_A_N] = { "alloc_fwd", "noalloc_dram",
                                          "home_touch_kill" };
    CHECK(HM_A_N == 3, "the legacy candidate set is %d arms, want 3", HM_A_N);
    for (int a = 0; a < HM_A_N && a < 3; a++)
        CHECK(!strcmp(HM_ARMS[a].name, legacy[a]),
              "legacy candidate arm %d is %s, want %s", a, HM_ARMS[a].name,
              legacy[a]);
    CHECK(HM_A_ALLOC_M_REM >= HM_A_N,
          "the v2 candidate arms must sit ABOVE the legacy selectable bound");
}

/* The two steps the two-core builder deliberately does NOT implement. They
 * belong to exec_step()'s per-step-pin path, and the arms that use them
 * (warm_e, cold_s_thrash) never reach sx_do_step(). The predicate must keep
 * saying so, because the new mode's entry validation is what turns that into
 * a friendly error instead of an abort(). */
static void t_unimplemented_steps_are_reported(void)
{
    CHECK(!hb_step_twocore(ST_PFW_REQ), "ST_PFW_REQ is not two-core buildable");
    CHECK(!hb_step_twocore(ST_THRASH_REQ),
          "ST_THRASH_REQ is not two-core buildable");
    CHECK(hb_step_twocore(ST_END), "ST_END must be accepted (it terminates)");
    CHECK(hb_step_twocore(ST_STORE_REQ),
          "ST_STORE_REQ MUST be two-core buildable -- it is the whole v2 "
          "candidate construction");

    step_t bad = ST_END;
    const step_t pfw[MAX_STEPS] = { ST_PFW_REQ, ST_LOAD_REQ, ST_END };
    CHECK(!hb_build_twocore_ok(pfw, &bad), "a pfw build must be rejected");
    CHECK(bad == ST_PFW_REQ, "the rejecting step must be reported, got %s",
          hb_step_name(bad));

    /* a sequence with no ST_END inside MAX_STEPS is a failure, not a run */
    const step_t noend[MAX_STEPS] = { ST_LOAD_REQ, ST_LOAD_REQ, ST_LOAD_REQ,
                                      ST_LOAD_REQ, ST_LOAD_REQ, ST_LOAD_REQ };
    CHECK(!hb_build_twocore_ok(noend, &bad),
          "an unterminated build sequence must be rejected");
    CHECK(!hb_build_twocore_ok(NULL, &bad), "NULL must be rejected");
}

/* Arms that use a step the two-core builder lacks must be findable, so the
 * new mode can refuse them by name rather than aborting inside a window. */
static void t_exec_step_arms_are_still_present(void)
{
    int saw_pfw = 0, saw_thrash = 0;
    for (int a = 0; a < NUM_ARMS; a++)
        for (int i = 0; i < MAX_STEPS && ARMS[a].build[i] != ST_END; i++) {
            saw_pfw    |= (ARMS[a].build[i] == ST_PFW_REQ);
            saw_thrash |= (ARMS[a].build[i] == ST_THRASH_REQ);
        }
    CHECK(saw_pfw, "no arm uses ST_PFW_REQ any more -- if that is deliberate, "
          "delete the step; a dead enum value makes this test vacuous");
    CHECK(saw_thrash, "no arm uses ST_THRASH_REQ any more");
    CHECK(NUM_ARMS <= HB_MAX_ARMS,
          "NUM_ARMS=%d exceeds HB_MAX_ARMS=%d -- the probe's run[] and "
          "rate_T[] are sized by that bound", NUM_ARMS, HB_MAX_ARMS);
}

static void t_step_names_are_unique(void)
{
    for (int a = 0; a < HB_STEP_N; a++) {
        CHECK(strcmp(hb_step_name((step_t)a), "?") != 0,
              "step %d has no name", a);
        for (int b = a + 1; b < HB_STEP_N; b++)
            CHECK(strcmp(hb_step_name((step_t)a), hb_step_name((step_t)b)) != 0,
                  "steps %d and %d share the name %s", a, b,
                  hb_step_name((step_t)a));
    }
    /* arm names are the CLI surface; a duplicate makes --arm ambiguous */
    for (int a = 0; a < NUM_ARMS; a++)
        for (int b = a + 1; b < NUM_ARMS; b++)
            CHECK(strcmp(ARMS[a].name, ARMS[b].name) != 0,
                  "arms %d and %d share the name %s", a, b, ARMS[a].name);
}

int main(void)
{
    printf("hitme_steps_test\n");
    t_candidate_arms_are_buildable();
    t_v2_arms_are_buildable();
    t_v2_construction_is_one_step();
    t_legacy_candidate_set_is_frozen();
    t_unimplemented_steps_are_reported();
    t_exec_step_arms_are_still_present();
    t_step_names_are_unique();
    printf(fails ? "  %d FAILURES\n" : "  all pass\n", fails);
    return fails ? 1 : 0;
}
