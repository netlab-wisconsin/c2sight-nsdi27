/**
 * File: src/platform/plat_stats.c
 * Author: Peichen Guo
 * Description: Implementation of platform/plat_stats.h.
 *
 *   Two implementation choices worth recording, because both were made to
 *   avoid a dependency rather than for speed:
 *
 *   - No <math.h>. The nearest-rank index needs floor(), but its argument
 *     q*(n-1)+0.5 is provably non-negative here (q is clamped to [0,1] first),
 *     and for a non-negative value C's truncating conversion to an integer IS
 *     floor(). So a plain (size_t) cast does the job and this object never
 *     needs -lm at link time. That matters: the module.mk wiring is written by
 *     someone else, and a hidden -lm requirement in an L0 object would break
 *     every program that links it.
 *
 *   - A small stack buffer for the sort copy. Probes call these summarisers
 *     once per corner over a handful of reps, so the common n is tiny; the
 *     stack path keeps that case allocation-free and, more usefully, keeps it
 *     immune to the malloc-failure branch. Large n still mallocs.
 */

#include <stdlib.h>
#include <string.h>

#include "platform/plat_samples.h"
#include "platform/plat_stats.h"

/* Sample counts at or below this are sorted in a stack buffer. 128 * 8 B =
 * 1 KiB per call frame, which is safe even in the deeply-nested sweep code. */
#define PLAT_STATS_STACK_N 128u

static void dist_zero(plat_dist_t *out)
{
    if (out)
        memset(out, 0, sizeof(*out));
}

/* Ordering comparators. Never subtract: (int)(x - y) on uint64_t wraps, and
 * on doubles it loses the sign for tiny differences. */
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    if (x < y) return -1;
    if (x > y) return  1;
    return 0;   /* NaN lands here; its final position is unspecified. */
}

/* The one definition of "percentile" in this repo: nearest rank.
 * Requires n >= 1. `!(q >= 0.0)` rather than `q < 0.0` so that a NaN q — every
 * comparison against which is false — is clamped to 0 instead of propagating
 * NaN into an out-of-range array index. */
static size_t rank_of(size_t n, double q)
{
    double pos;
    size_t idx;

    if (!(q >= 0.0)) q = 0.0;
    else if (q > 1.0) q = 1.0;

    pos = q * (double)(n - 1) + 0.5;
    idx = (size_t)pos;              /* pos >= 0, so truncation == floor */
    if (idx >= n)                   /* defensive: unreachable for q in [0,1] */
        idx = n - 1;
    return idx;
}

double plat_pctile_sorted_dbl(const double *sorted, size_t n, double q)
{
    if (!sorted || n == 0)
        return 0.0;
    return sorted[rank_of(n, q)];
}

void plat_dist_u64(const uint64_t *v, size_t n, plat_dist_t *out)
{
    uint64_t stack[PLAT_STATS_STACK_N];
    uint64_t *c;
    double sum = 0.0;
    size_t i;

    dist_zero(out);
    if (!out || !v || n == 0)
        return;
    if (n > SIZE_MAX / sizeof(uint64_t))     /* absurd n: refuse, don't wrap */
        return;

    c = (n <= PLAT_STATS_STACK_N) ? stack : (uint64_t *)malloc(n * sizeof(*c));
    if (!c)
        return;                              /* out stays zeroed */

    memcpy(c, v, n * sizeof(*c));            /* sort the COPY, never the input */
    qsort(c, n, sizeof(*c), cmp_u64);

    /* KEEP THE DISTRIBUTION, NOT JUST THE SUMMARY. The sorted copy is right
     * here, so the sample sink gets it for free -- no second sort, and every
     * caller in the repo is covered without touching one of them. Costs
     * nothing when no sink is armed. See platform/plat_samples.h. */
    plat_samples_capture_u64(c, n, "dist_u64");

    /* Sum the sorted copy, not the input: for the non-negative samples this
     * module sees, ascending order is the least-rounding order for a naive
     * double accumulator. Worst-case relative error is ~n*DBL_EPSILON, which
     * at n = 1e6 is still ~2e-10 — far below any figure we publish. */
    for (i = 0; i < n; i++)
        sum += (double)c[i];

    out->n    = n;
    out->min  = (double)c[0];
    out->max  = (double)c[n - 1];
    out->p25  = (double)c[rank_of(n, 0.25)];
    out->p50  = (double)c[rank_of(n, 0.50)];
    out->p75  = (double)c[rank_of(n, 0.75)];
    out->mean = sum / (double)n;

    if (c != stack)
        free(c);
}

void plat_dist_q_u64(const uint64_t *v, size_t n, const double *q,
                     double *out, size_t nq)
{
    uint64_t stack[PLAT_STATS_STACK_N];
    uint64_t *c;
    size_t i;

    if (!out || nq == 0)
        return;
    for (i = 0; i < nq; i++)                 /* zero FIRST: every early return
                                              * below must leave *out defined */
        out[i] = 0.0;
    if (!v || !q || n == 0)
        return;
    if (n > SIZE_MAX / sizeof(uint64_t))
        return;

    c = (n <= PLAT_STATS_STACK_N) ? stack : (uint64_t *)malloc(n * sizeof(*c));
    if (!c)
        return;

    memcpy(c, v, n * sizeof(*c));            /* sort the COPY, never the input */
    qsort(c, n, sizeof(*c), cmp_u64);

    plat_samples_capture_u64(c, n, "dist_q_u64");   /* see plat_dist_u64 */

    for (i = 0; i < nq; i++)
        out[i] = (double)c[rank_of(n, q[i])];

    if (c != stack)
        free(c);
}

void plat_dist_dbl(const double *v, size_t n, plat_dist_t *out)
{
    double stack[PLAT_STATS_STACK_N];
    double *c;
    double sum = 0.0;
    size_t i;

    dist_zero(out);
    if (!out || !v || n == 0)
        return;
    if (n > SIZE_MAX / sizeof(double))
        return;

    c = (n <= PLAT_STATS_STACK_N) ? stack : (double *)malloc(n * sizeof(*c));
    if (!c)
        return;

    memcpy(c, v, n * sizeof(*c));
    qsort(c, n, sizeof(*c), cmp_dbl);

    plat_samples_capture_dbl(c, n, "dist_dbl");     /* see plat_dist_u64 */

    for (i = 0; i < n; i++)
        sum += c[i];

    out->n    = n;
    out->min  = c[0];
    out->max  = c[n - 1];
    out->p25  = plat_pctile_sorted_dbl(c, n, 0.25);
    out->p50  = plat_pctile_sorted_dbl(c, n, 0.50);
    out->p75  = plat_pctile_sorted_dbl(c, n, 0.75);
    out->mean = sum / (double)n;

    if (c != stack)
        free(c);
}
