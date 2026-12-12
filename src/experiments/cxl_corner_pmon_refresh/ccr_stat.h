/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_stat.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md section 5.3.
 *
 *   SIGNED BACKGROUND SUBTRACTION, and the rules around it that exist because
 *   the OLD reader broke them. cacheline_latency's pmon_phase() clamps a
 *   WORK-IDLE difference at 0. That is fine for a strong signal and fatal for
 *   the question this experiment asks: "is there any extra memory read on an
 *   E/S corner" needs a confidence interval, and a per-sample max(W-I,0) makes
 *   every interval start above zero no matter what the machine did. So:
 *
 *     idle_rate  = 0.5 * (before/before_ns + after/after_ns)
 *     net_signed = work - idle_rate * work_ns          <- MAY BE NEGATIVE
 *     ratio      = sum(net_signed) / sum(n_completed)  <- per BLOCK
 *
 *   and the block, not the pair, is the independent unit: the mean and the
 *   two-sided 95% t interval are taken over blocks, so five blocks use FOUR
 *   degrees of freedom. Pooling the 30 pairs of a block as 30 samples would
 *   shrink the interval by ~5x and claim a precision the construction does not
 *   have -- every pair inside a block shares one state construction.
 *
 *   THE THREE VERDICTS are not "significant / not significant". ds section 5.3
 *   pre-registers epsilon = 0.10 count/op and three outcomes:
 *     DETECTED   ci_lo > 0. Report the net; small is still not zero.
 *     BOUNDED    the interval contains 0 AND lies inside [-eps, +eps]. Write
 *                "no extra read detected, 95% upper bound X/op" -- never "0".
 *     UNRESOLVED anything else, including a half-width wider than epsilon.
 *                Triggers the extension to 10 blocks; the extended interval is
 *                EXPLORATORY and a detection found there needs its own
 *                confirmation batch.
 *   A fourth outcome, INVALID, is an interval lying significantly BELOW zero:
 *   that is a broken background model or a leaking window, and it must never
 *   be reported as negative memory traffic.
 *
 *   PURE: no hardware, no I/O, no allocation. tests/unit drives it directly.
 */

#ifndef CCR_STAT_H
#define CCR_STAT_H

#include <stdint.h>

/* ds section 5.3, pre-registered before any number was taken. */
#define CCR_EPSILON_DEFAULT 0.10

#define CCR_BLOCKS_BASE   5
#define CCR_BLOCKS_EXT   10
#define CCR_PAIRS_PER_BLOCK 30

/* One WORK arm and its two matched IDLE arms, for ONE (box, event). Counts
 * are the raw per-arm hardware increments; window lengths are that arm's own
 * wall time. An arm whose counter was unavailable must NOT reach here -- the
 * caller drops the pair and records it, because a 0 and an unavailable are
 * different facts (ds section 5.2). */
typedef struct {
    int64_t  work;
    int64_t  idle_before;
    int64_t  idle_after;
    uint64_t work_ns;
    uint64_t idle_before_ns;
    uint64_t idle_after_ns;
    uint64_t n_completed;   /* target ops that actually completed in WORK */
} ccr_pair_t;

/* The background rate implied by the two IDLE arms, in counts per nanosecond.
 * An arm with zero length contributes nothing and the other one carries the
 * estimate alone; both zero gives 0.0. PURE. */
double ccr_idle_rate(const ccr_pair_t *p);

/* work - idle_rate * work_ns. SIGNED, and deliberately not clamped. PURE. */
double ccr_net_signed(const ccr_pair_t *p);

/* One block's ratio: sum(net_signed) over @n pairs divided by
 * sum(n_completed). Returns 0 on success and writes @out; -1 when @n <= 0,
 * @pairs is NULL, or the completion total is 0 -- a zero denominator is a
 * FAILED block, not a zero rate. */
int ccr_block_ratio(const ccr_pair_t *pairs, int n, double *out);

typedef enum {
    CCR_V_DETECTED = 0,
    CCR_V_BOUNDED,
    CCR_V_UNRESOLVED,
    CCR_V_INVALID
} ccr_verdict_t;

const char *ccr_verdict_name(ccr_verdict_t v);

typedef struct {
    int           n_blocks;
    double        mean;
    double        sd;
    double        ci_lo, ci_hi;    /* two-sided 95%, n-1 dof            */
    double        half_width;
    double        epsilon;
    ccr_verdict_t verdict;
    int           needs_more;      /* 1 = extend to CCR_BLOCKS_EXT       */
} ccr_summary_t;

/* Two-sided 95% t critical value for @df degrees of freedom, from a table for
 * df 1..30 and the normal 1.96 above it. Returns 0.0 for df < 1 -- a single
 * block HAS no interval, and inventing one is how a 1-block pilot gets quoted
 * as a result. PURE. */
double ccr_t95(int df);

/* Mean, sd, interval and verdict over @n block ratios. Returns 0, or -1 on a
 * bad argument. With @n == 1 the mean is written, the interval is [nan, nan]
 * and the verdict is UNRESOLVED. PURE. */
int ccr_summarise(const double *block_ratio, int n, double epsilon,
                  ccr_summary_t *out);

/* The null window's own check: 1 when @s is an acceptable null -- interval
 * contains 0 and lies inside [-eps, +eps]. ds section 5.4 G_WINDOW_NULL. PURE. */
int ccr_null_ok(const ccr_summary_t *s);

/* G_WINDOW_NULL's other half: the two IDLE arms must each be within @tol
 * (0.05 = 5%) of the WORK arm's length. PURE. */
int ccr_arms_matched(const ccr_pair_t *p, double tol);

#endif /* CCR_STAT_H */
