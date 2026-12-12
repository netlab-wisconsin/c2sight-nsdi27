/**
 * File: src/experiments/host_directory/hitme_build_steps.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The line-state BUILD VOCABULARY shared by every HitMe mode of
 *   hitme_warm_cold_probe.c: the step enum, the two arm tables (timed arms
 *   and candidate-build arms), and -- the reason this is its own file -- the
 *   predicate that says which steps the TWO-CORE builder (sx_do_step) can
 *   actually execute.
 *
 *   WHY THE PREDICATE IS THE POINT.
 *   sx_do_step() used to end in `default: break`, so a build sequence naming
 *   a step it did not implement was silently dropped -- and a candidate build
 *   that builds nothing produces a K ladder that never evicts, i.e. a
 *   PLAUSIBLE-LOOKING FLAT NEGATIVE RESULT. That is the single most dangerous
 *   failure mode of the v2 construction, whose whole build is one
 *   ST_STORE_REQ (design spec 2026-08-22-hitme-remote-m-oracle section 9.1).
 *   The builder now hard-fails instead, and hb_step_twocore() is the same
 *   contract in a form a unit test can check on a laptop:
 *   tests/unit/hitme_steps_test.c asserts that every step of every arm the
 *   two-core builder is ever handed is one it implements.
 *
 *   KEEP hb_step_twocore() AND sx_do_step()'s switch IN SYNC. They are two
 *   halves of one contract and each catches the other's drift: a step added
 *   to the predicate but not the switch trips the switch's `default: abort()`
 *   on the first trial, and a case added to the switch but not the predicate
 *   trips the guard at the top of sx_do_step(). Neither drift is silent.
 *
 *   No root, no FPGA, no MSR -- this file is pure tables and pure predicates.
 */

#ifndef __HITME_BUILD_STEPS_H__
#define __HITME_BUILD_STEPS_H__

/* One step of a line-state construction. The _REQ suffix means "runs on the
 * requester/holder core" (the socket that is NOT the line's home), _HOME
 * means "runs on the home socket's core". sx_step_is_req() in the probe
 * splits the two-core builder's work on exactly that distinction. */
typedef enum { ST_END = 0, ST_PFW_REQ, ST_LOAD_REQ, ST_STORE_REQ,
               ST_LOAD_HOME, ST_STORE_HOME, ST_EVICT_REQ, ST_EVICT_HOME,
               ST_THRASH_REQ, ST_FLUSH_HOME } step_t;
#define HB_STEP_N   (ST_FLUSH_HOME + 1)

#define MAX_STEPS   6
#define HB_MAX_ARMS 24

typedef struct {
    const char *name, *desc, *expect;
    step_t build[MAX_STEPS];
    int timed_is_store;        /* 0 = requester LOAD sweep, 1 = STORE sweep */
    int uses_thrash;
    int timed_home;            /* 1 = timed sweep runs on the HOME cpu (a
                                * LOCAL request at the home CHA) instead of
                                * the remote requester */
} arm_t;

extern const arm_t ARMS[];
extern const int   NUM_ARMS;

/* The candidate-build arms. [0, HM_A_N) is the LEGACY selectable set that
 * --candidate-arm offers to --hitme-size / --hitme-ways; the v2 entries sit
 * ABOVE that bound on purpose, so adding them cannot change what
 * `--candidate-arm all` means for the older modes. */
enum { HM_A_ALLOC = 0, HM_A_NOALLOC, HM_A_KILL, HM_A_N,
       HM_A_ALLOC_M_REM = HM_A_N, HM_A_LOCAL_ONLY, HM_A_ALL_N };

typedef struct { const char *name; step_t build[MAX_STEPS]; } hm_arm_t;
extern const hm_arm_t HM_ARMS[HM_A_ALL_N];

/* "load_req", "store_home", ... -- for diagnostics and test failure text. */
const char *hb_step_name(step_t st);

/* 1 iff sx_do_step() (the two-core, no-migration builder) implements @st.
 * ST_END is implemented trivially (it terminates a sequence). */
int hb_step_twocore(step_t st);

/* 1 iff every step of the ST_END-terminated sequence @build is one the
 * two-core builder implements. On failure returns 0 and, if @bad is non-NULL,
 * stores the first offending step there. A sequence longer than MAX_STEPS
 * without an ST_END is a failure too (@bad = ST_END). */
int hb_build_twocore_ok(const step_t *build, step_t *bad);

#endif /* __HITME_BUILD_STEPS_H__ */
