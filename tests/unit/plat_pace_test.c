/**
 * File: tests/unit/plat_pace_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The L0 issue pacer: the one rounding step, the refusals, the unpaced
 *   sentinel, the go-drop escape, and that a long run of tokens does not
 *   accumulate drift.
 *
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md §3.3.
 *   No root, no PMU, no FPGA. Verdict is the exit code.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "platform/plat_pace.h"
#include "platform/plat_timer.h"

static int fails;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fails++;                                                         \
            printf("  FAIL %s:%d  ", __func__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

/* ---- the one rounding step --------------------------------------------- */

static void test_token_math(void)
{
    /* A hand-computable case. 64 GB/s over 16 workers is 4 GB/s each; at
     * 2 TSC ticks per ns a 64 B line takes 2 * 1e9 * 64 / 4e9 = 32 ticks, and
     * a token of 8 lines is 256 ticks = 256 << 16 in q16. */
    uint64_t q = plat_pace_token_q16(64e9, 16, 64, 8, 2.0);
    CHECK(q == (uint64_t)256 << PLAT_PACE_QBITS, "token q16 is %llu, want %llu",
          (unsigned long long)q, (unsigned long long)((uint64_t)256 << PLAT_PACE_QBITS));

    /* Halving the pool rate doubles the token. */
    CHECK(plat_pace_token_q16(32e9, 16, 64, 8, 2.0) == 2 * q, "halved rate");
    /* Doubling the workers doubles each worker's token (each gets half). */
    CHECK(plat_pace_token_q16(64e9, 32, 64, 8, 2.0) == 2 * q, "doubled workers");
    /* Halving the token size halves the token period. */
    CHECK(plat_pace_token_q16(64e9, 16, 64, 4, 2.0) == q / 2, "halved group");

    /* Monotone in the target: a faster pool means a shorter token. */
    uint64_t prev = UINT64_MAX;
    for (double gbps = 1.0; gbps <= 40.0; gbps += 1.0) {
        uint64_t t = plat_pace_token_q16(gbps * 1e9, 16, 64, 8, 2.0);
        CHECK(t < prev, "token did not shrink at %.0f GB/s", gbps);
        prev = t;
    }
}

/* ---- the refusals and the two sentinels --------------------------------- */

static void test_refusals(void)
{
    /* UNPACED. A negative target is the caller saying "full throttle". */
    CHECK(plat_pace_token_q16(-1.0, 16, 64, 8, 2.0) == 0, "negative target not unpaced");

    /* ZERO IS NOT A RATE. It returns 0 (= unpaced) here, and the CALLER is
     * required to refuse it by name in any traffic mode -- a window with no
     * traffic and no busy core is an idle-neighbour turbo artifact, not a
     * measurement. rw_press_arm() is the place that refusal lives. */
    CHECK(plat_pace_token_q16(0.0, 16, 64, 8, 2.0) == 0, "zero target");

    CHECK(plat_pace_token_q16(NAN, 16, 64, 8, 2.0) == 0, "NaN target");
    CHECK(plat_pace_token_q16(INFINITY, 16, 64, 8, 2.0) == 0, "infinite target");

    CHECK(plat_pace_token_q16(64e9, 0, 64, 8, 2.0) == 0, "zero workers");
    CHECK(plat_pace_token_q16(64e9, -1, 64, 8, 2.0) == 0, "negative workers");
    CHECK(plat_pace_token_q16(64e9, 16, 0, 8, 2.0) == 0, "zero bytes per op");
    CHECK(plat_pace_token_q16(64e9, 16, 64, 0, 2.0) == 0, "zero ops per token");

    /* NO CALIBRATION, NO PACING. Pacing against an uncalibrated clock would
     * scale every rung's x by an unknown factor with nothing reporting it. */
    CHECK(plat_pace_token_q16(64e9, 16, 64, 8, 0.0) == 0, "uncalibrated clock paced");
    CHECK(plat_pace_token_q16(64e9, 16, 64, 8, -2.0) == 0, "negative tsc_per_ns paced");
    CHECK(plat_pace_token_q16(64e9, 16, 64, 8, NAN) == 0, "NaN tsc_per_ns paced");
}

/* ---- the clamps --------------------------------------------------------- */

static void test_clamps(void)
{
    /* A rate so high the token rounds to zero ticks. Zero would read as
     * UNPACED in plat_pace_wait(), turning the fastest rung into no rung at
     * all, so it clamps UP to 1. */
    uint64_t q = plat_pace_token_q16(1e18, 16, 64, 1, 2.0);
    CHECK(q >= 1, "sub-LSB rate produced token 0 (reads as unpaced)");

    /* A rate so low the token would overflow the accumulator. */
    q = plat_pace_token_q16(1e-30, 1, 64, 8, 2.0);
    CHECK(q == PLAT_PACE_TOK_Q_MAX, "absurdly slow rate did not clamp: %llu",
          (unsigned long long)q);
    CHECK(PLAT_PACE_TOK_Q_MAX < UINT64_MAX >> 4, "the clamp leaves no headroom");
}

/* ---- the go-drop escape and the unpaced fast path ----------------------- */

static void test_wait_control(void)
{
    plat_pace_t p;
    volatile uint64_t go = 1;

    /* UNPACED: no deadline, returns immediately, never consults @go. */
    plat_pace_init(&p, 0);
    for (int i = 0; i < 1000; i++)
        CHECK(plat_pace_wait(&p, &go) == 0, "unpaced wait returned nonzero");

    /* A token of ~1 second. With @go already down the spin must leave at
     * once -- this is the one place a worker can sit for a whole token
     * period, and a pool teardown only waits a few seconds for the join. */
    double tpn = host_timer_tsc_per_ns();
    if (!(tpn > 0.0)) tpn = 2.0;
    uint64_t big = (uint64_t)(tpn * 1e9) << PLAT_PACE_QBITS;
    plat_pace_init(&p, big);
    go = 0;
    uint64_t t0 = host_tsc_begin();
    int r = plat_pace_wait(&p, &go);
    uint64_t el = host_tsc_end(t0);
    CHECK(r == 1, "wait did not report the go drop");
    CHECK((double)el / tpn < 1e8, "the go drop took %.1f ms to escape",
          (double)el / tpn / 1e6);
}

/* ---- drift over a long window ------------------------------------------- */

static void test_no_drift(void)
{
    double tpn = host_timer_tsc_per_ns();
    if (!(tpn > 0.0)) { printf("  (no TSC calibration; drift test skipped)\n"); return; }

    /* One worker, 64 B per op, 1 op per token, 200 MB/s -> 320 ns per token.
     * 20000 tokens is ~6.4 ms of wall time. */
    const long ntok = 20000;
    const double bps = 200e6;
    uint64_t tok = plat_pace_token_q16(bps, 1, 64, 1, tpn);
    CHECK(tok > 0, "the drift test's own token is unpaced");
    if (!tok) return;

    plat_pace_t p;
    volatile uint64_t go = 1;
    plat_pace_init(&p, tok);
    uint64_t t0 = host_tsc_begin();
    for (long i = 0; i < ntok; i++)
        if (plat_pace_wait(&p, &go)) break;
    uint64_t el = host_tsc_end(t0);

    double got_ns  = (double)el / tpn;
    double want_ns = (double)ntok * 64.0 / bps * 1e9;
    double rel = fabs(got_ns - want_ns) / want_ns;

    /* The accumulator is exact integer math after one rounding, so the error
     * should be well inside the rate gate's own [0.90, 1.10] band. A generous
     * bound here still catches a bucket that banks debt or double-counts. */
    CHECK(rel < 0.10, "paced %ld tokens in %.0f ns, wanted %.0f ns (%.1f%% off)",
          ntok, got_ns, want_ns, rel * 100.0);
    printf("  drift: %ld tokens, want %.0f ns, got %.0f ns (%.2f%%)\n",
           ntok, want_ns, got_ns, rel * 100.0);
}

int main(void)
{
    printf("plat_pace_test\n");
    host_timer_calibrate();
    test_token_math();
    test_refusals();
    test_clamps();
    test_wait_control();
    test_no_drift();
    if (fails) { printf("FAILED: %d check(s)\n", fails); return 1; }
    printf("  ok\n");
    return 0;
}
