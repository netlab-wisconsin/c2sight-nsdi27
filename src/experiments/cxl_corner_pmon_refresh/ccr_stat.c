/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_stat.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See ccr_stat.h. Pure logic; no hardware, no I/O.
 */

#include "ccr_stat.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

double ccr_idle_rate(const ccr_pair_t *p)
{
    if (!p) return 0.0;
    double r = 0.0;
    int n = 0;
    if (p->idle_before_ns > 0) {
        r += (double)p->idle_before / (double)p->idle_before_ns;
        n++;
    }
    if (p->idle_after_ns > 0) {
        r += (double)p->idle_after / (double)p->idle_after_ns;
        n++;
    }
    return n ? r / (double)n : 0.0;
}

double ccr_net_signed(const ccr_pair_t *p)
{
    if (!p) return 0.0;
    return (double)p->work - ccr_idle_rate(p) * (double)p->work_ns;
}

int ccr_block_ratio(const ccr_pair_t *pairs, int n, double *out)
{
    if (!pairs || n <= 0 || !out) return -1;
    double num = 0.0;
    double den = 0.0;
    for (int i = 0; i < n; i++) {
        num += ccr_net_signed(&pairs[i]);
        den += (double)pairs[i].n_completed;
    }
    if (den <= 0.0) return -1;   /* a zero denominator is a FAILED block */
    *out = num / den;
    return 0;
}

const char *ccr_verdict_name(ccr_verdict_t v)
{
    switch (v) {
    case CCR_V_DETECTED:   return "detected";
    case CCR_V_BOUNDED:    return "bounded";
    case CCR_V_UNRESOLVED: return "unresolved";
    case CCR_V_INVALID:    return "invalid";
    }
    return "?";
}

/* Two-sided 95% (alpha = 0.05) critical values, df 1..30. Standard table. */
static const double T95[31] = {
    0.0,
    12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
     2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101, 2.093, 2.086,
     2.080, 2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042
};

double ccr_t95(int df)
{
    if (df < 1) return 0.0;
    if (df <= 30) return T95[df];
    return 1.96;
}

int ccr_summarise(const double *block_ratio, int n, double epsilon,
                  ccr_summary_t *out)
{
    if (!block_ratio || n <= 0 || !out) return -1;
    if (!(epsilon > 0.0)) epsilon = CCR_EPSILON_DEFAULT;

    memset(out, 0, sizeof(*out));
    out->n_blocks = n;
    out->epsilon  = epsilon;

    double s = 0.0;
    for (int i = 0; i < n; i++) s += block_ratio[i];
    out->mean = s / (double)n;

    if (n == 1) {
        /* One block is not a sample. Refuse to publish an interval rather
         * than printing a zero-width one that reads like certainty. */
        out->sd = out->half_width = 0.0;
        out->ci_lo = out->ci_hi = NAN;
        out->verdict = CCR_V_UNRESOLVED;
        out->needs_more = 1;
        return 0;
    }

    double ss = 0.0;
    for (int i = 0; i < n; i++) {
        double d = block_ratio[i] - out->mean;
        ss += d * d;
    }
    out->sd = sqrt(ss / (double)(n - 1));

    double se = out->sd / sqrt((double)n);
    out->half_width = ccr_t95(n - 1) * se;
    out->ci_lo = out->mean - out->half_width;
    out->ci_hi = out->mean + out->half_width;

    /* Order matters. An interval entirely below zero is a BROKEN BACKGROUND
     * MODEL, not a negative measurement, and it must be caught before the
     * "contains 0" test can call it bounded. */
    if (out->ci_hi < 0.0 && out->ci_hi < -epsilon) {
        out->verdict = CCR_V_INVALID;
        out->needs_more = 0;
        return 0;
    }
    if (out->ci_lo > 0.0) {
        out->verdict = CCR_V_DETECTED;
        /* A detection whose interval is wider than epsilon is still a
         * detection -- the lower bound is above zero either way. */
        out->needs_more = 0;
        return 0;
    }
    if (out->ci_lo >= -epsilon && out->ci_hi <= epsilon) {
        out->verdict = CCR_V_BOUNDED;
        out->needs_more = 0;
        return 0;
    }
    out->verdict = CCR_V_UNRESOLVED;
    out->needs_more = (n < CCR_BLOCKS_EXT);
    return 0;
}

int ccr_null_ok(const ccr_summary_t *s)
{
    if (!s || s->n_blocks < 2) return 0;
    if (isnan(s->ci_lo) || isnan(s->ci_hi)) return 0;
    if (!(s->ci_lo <= 0.0 && s->ci_hi >= 0.0)) return 0;
    return s->ci_lo >= -s->epsilon && s->ci_hi <= s->epsilon;
}

int ccr_arms_matched(const ccr_pair_t *p, double tol)
{
    if (!p || p->work_ns == 0) return 0;
    if (!(tol > 0.0)) tol = 0.05;
    double w = (double)p->work_ns;
    double a = fabs((double)p->idle_before_ns - w) / w;
    double b = fabs((double)p->idle_after_ns  - w) / w;
    return a <= tol && b <= tol;
}
