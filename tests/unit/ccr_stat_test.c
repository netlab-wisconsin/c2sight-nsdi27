/**
 * File: tests/unit/ccr_stat_test.c
 * Pins the estimator of
 * doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md section 5.3.
 *
 * What each check is protecting, because every one of these has a plausible
 * wrong answer that would still produce a publishable-looking number:
 *   - the WORK-IDLE difference stays SIGNED. The old reader
 *     (cacheline_latency's pmon_phase) clamps it at 0, which makes every
 *     interval start above zero no matter what the machine did;
 *   - the two IDLE arms are averaged as RATES, not as counts, so unequal arm
 *     lengths do not bias the background;
 *   - the block, not the pair, is the independent unit: five blocks use FOUR
 *     degrees of freedom, and pooling 150 pairs would shrink the interval by
 *     about 5x and claim a precision the construction does not have;
 *   - a zero completion total is a FAILED block, not a zero rate;
 *   - one block has NO interval at all, rather than a zero-width one;
 *   - the three pre-registered verdicts, in the ds's order, including the
 *     INVALID case: an interval entirely below -epsilon is a broken background
 *     model and must never be reported as negative memory traffic.
 * Pure: no hardware, no root, no counters.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/cxl_corner_pmon_refresh/ccr_stat.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); \
                    printf(__VA_ARGS__); printf("\n"); }                \
    } while (0)

#define NEAR(a, b, tol) (fabs((a) - (b)) <= (tol))

int main(void)
{
    /* ---- the background rate is a rate ---------------------------------- */
    ccr_pair_t p = {
        .work = 100, .idle_before = 10, .idle_after = 40,
        .work_ns = 1000, .idle_before_ns = 1000, .idle_after_ns = 2000,
        .n_completed = 16,
    };
    /* 0.5 * (10/1000 + 40/2000) = 0.5 * (0.010 + 0.020) = 0.015 /ns.
     * Averaging the COUNTS instead would give 25/1500 = 0.0167 and a
     * different answer for every unequally-long pair. */
    CHECK(NEAR(ccr_idle_rate(&p), 0.015, 1e-12), "idle_rate = %g",
          ccr_idle_rate(&p));
    CHECK(NEAR(ccr_net_signed(&p), 100.0 - 15.0, 1e-9), "net = %g",
          ccr_net_signed(&p));

    /* ---- and it stays signed -------------------------------------------- */
    ccr_pair_t q = p;
    q.work = 5;                       /* quieter than its own background */
    CHECK(ccr_net_signed(&q) < 0.0,
          "a below-background WORK arm was clamped: %g", ccr_net_signed(&q));

    /* An arm with zero length contributes nothing; the other carries it. */
    ccr_pair_t z = p;
    z.idle_before_ns = 0;
    CHECK(NEAR(ccr_idle_rate(&z), 0.020, 1e-12), "one-armed rate = %g",
          ccr_idle_rate(&z));

    /* ---- block ratio ----------------------------------------------------- */
    double r = -1.0;
    ccr_pair_t two[2] = { p, p };
    CHECK(ccr_block_ratio(two, 2, &r) == 0, "block_ratio failed");
    CHECK(NEAR(r, (85.0 + 85.0) / 32.0, 1e-9), "block ratio = %g", r);

    ccr_pair_t none = p;
    none.n_completed = 0;
    CHECK(ccr_block_ratio(&none, 1, &r) == -1,
          "a block with zero completions was reported as a rate");

    /* ---- the interval uses BLOCKS ---------------------------------------- */
    CHECK(NEAR(ccr_t95(4), 2.776, 1e-9), "t95(4) = %g", ccr_t95(4));
    CHECK(NEAR(ccr_t95(9), 2.262, 1e-9), "t95(9) = %g", ccr_t95(9));
    CHECK(ccr_t95(0) == 0.0, "t95(0) invented an interval");

    ccr_summary_t s;
    double one[1] = { 0.37 };
    CHECK(ccr_summarise(one, 1, 0.10, &s) == 0, "summarise(1) failed");
    CHECK(NEAR(s.mean, 0.37, 1e-12), "mean = %g", s.mean);
    CHECK(isnan(s.ci_lo) && isnan(s.ci_hi),
          "one block produced an interval [%g, %g]", s.ci_lo, s.ci_hi);
    CHECK(s.verdict == CCR_V_UNRESOLVED && s.needs_more,
          "one block verdict = %s", ccr_verdict_name(s.verdict));

    /* Five blocks, clearly above zero -> DETECTED. */
    double det[5] = { 0.94, 1.02, 0.97, 1.05, 1.01 };
    CHECK(ccr_summarise(det, 5, 0.10, &s) == 0, "summarise(det) failed");
    CHECK(s.n_blocks == 5, "n_blocks = %d", s.n_blocks);
    CHECK(s.verdict == CCR_V_DETECTED, "det verdict = %s",
          ccr_verdict_name(s.verdict));
    CHECK(s.ci_lo > 0.0, "det ci_lo = %g", s.ci_lo);
    /* The interval must use df = 4. With sd/sqrt(5) and t = 2.776 the half
     * width is ~0.0538; pooling as 150 samples would give ~0.0069. */
    CHECK(NEAR(s.half_width, ccr_t95(4) * s.sd / sqrt(5.0), 1e-12),
          "half width %g not t95(4)*se", s.half_width);

    /* Tight around zero -> BOUNDED, and it is NOT "no memory traffic". */
    double bnd[5] = { 0.01, -0.01, 0.00, 0.02, -0.02 };
    CHECK(ccr_summarise(bnd, 5, 0.10, &s) == 0, "summarise(bnd) failed");
    CHECK(s.verdict == CCR_V_BOUNDED, "bnd verdict = %s (ci [%g, %g])",
          ccr_verdict_name(s.verdict), s.ci_lo, s.ci_hi);
    CHECK(!s.needs_more, "a bounded cell asked for more blocks");

    /* Wide and straddling zero -> UNRESOLVED, and it asks for 10 blocks. */
    double unr[5] = { -0.5, 0.6, -0.4, 0.7, 0.1 };
    CHECK(ccr_summarise(unr, 5, 0.10, &s) == 0, "summarise(unr) failed");
    CHECK(s.verdict == CCR_V_UNRESOLVED, "unr verdict = %s",
          ccr_verdict_name(s.verdict));
    CHECK(s.needs_more, "an unresolved 5-block cell did not ask for 10");

    /* Ten blocks already: no further extension is offered. */
    double unr10[10] = { -0.5, 0.6, -0.4, 0.7, 0.1, -0.6, 0.5, -0.3, 0.4, 0.0 };
    CHECK(ccr_summarise(unr10, 10, 0.10, &s) == 0, "summarise(unr10) failed");
    CHECK(!s.needs_more, "a 10-block cell asked for more");

    /* Entirely below -epsilon -> INVALID, never "negative memory traffic". */
    double neg[5] = { -1.02, -0.97, -1.05, -0.99, -1.01 };
    CHECK(ccr_summarise(neg, 5, 0.10, &s) == 0, "summarise(neg) failed");
    CHECK(s.verdict == CCR_V_INVALID, "neg verdict = %s",
          ccr_verdict_name(s.verdict));

    /* ---- the null and the arm match -------------------------------------- */
    CHECK(ccr_summarise(bnd, 5, 0.10, &s) == 0, "resummarise failed");
    CHECK(ccr_null_ok(&s), "a tight null was rejected");
    CHECK(ccr_summarise(det, 5, 0.10, &s) == 0, "resummarise failed");
    CHECK(!ccr_null_ok(&s), "a null sitting at 1.0/op was accepted");

    ccr_pair_t m = { .work_ns = 20000, .idle_before_ns = 20500,
                     .idle_after_ns = 19600 };
    CHECK(ccr_arms_matched(&m, 0.05), "matched arms rejected");
    m.idle_after_ns = 15000;
    CHECK(!ccr_arms_matched(&m, 0.05), "a 25%% short idle arm accepted");

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
