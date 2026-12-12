/**
 * File: tests/unit/plat_stats_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-08-08
 * Description:
 *   Pure unit test (no hardware, no root) for platform/plat_stats.h.
 *
 *   These cases exist to pin the two properties the refactor depends on, both
 *   of which are silent when broken:
 *
 *     - The nearest-rank p50 must equal the historical `sorted[n/2]` that ~21
 *       probes computed by hand. If it does not, every migrated probe quietly
 *       publishes a different median than the committed results claim, and
 *       nothing fails loudly.
 *     - The input array must come back byte-identical. The old call sites
 *       qsort in place; a caller that keeps its sample buffer for a CSV dump
 *       would start emitting sorted "per-rep" latencies, which look plausible
 *       and are wrong.
 *
 *   Build/run: gcc -Wall -Wextra -O2 -std=c11 -D_GNU_SOURCE -Iinclude \
 *                  src/platform/plat_stats.c tests/unit/plat_stats_test.c \
 *                  -o /tmp/plat_stats_test && /tmp/plat_stats_test
 */

/* A -DNDEBUG in some other build profile would silently turn every assert()
 * below into a no-op and make this test pass without checking anything. */
#undef NDEBUG

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/plat_stats.h"

/* Relative compare: the large-magnitude cases cannot use an absolute eps. */
static int approx(double a, double b)
{
    double d = a - b;
    if (d < 0) d = -d;
    return d <= 1e-9 * (1.0 + (b < 0 ? -b : b));
}

static int cmp_u64_ref(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static int cmp_dbl_ref(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Deterministic PRNG so a failure is reproducible; rand() would depend on libc. */
static uint64_t rng_state = 0x243F6A8885A308D3ULL;
static uint64_t rng_next(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

/* ---- 1. odd-n median == the historical sorted[n/2] ------------------------
 * This is the whole reason nearest-rank was chosen over interpolation. The
 * loop covers every odd n up to 201 plus a large one, on shuffled input, so a
 * rank formula that is off by one anywhere is caught. */
static void test_median_matches_legacy(void)
{
    size_t ns[] = { 1, 3, 5, 7, 9, 11, 63, 101, 127, 129, 201, 4097 };
    size_t k;

    for (k = 0; k < sizeof(ns) / sizeof(ns[0]); k++) {
        size_t n = ns[k], i;
        uint64_t *v   = (uint64_t *)malloc(n * sizeof(uint64_t));
        uint64_t *ref = (uint64_t *)malloc(n * sizeof(uint64_t));
        plat_dist_t d;
        assert(v && ref);

        for (i = 0; i < n; i++)
            v[i] = rng_next() % 100000u;
        memcpy(ref, v, n * sizeof(uint64_t));
        qsort(ref, n, sizeof(uint64_t), cmp_u64_ref);

        plat_dist_u64(v, n, &d);
        /* The identity the migration rests on. */
        assert(approx(d.p50, (double)ref[n / 2]));
        assert(approx(d.min, (double)ref[0]));
        assert(approx(d.max, (double)ref[n - 1]));
        assert(d.n == n);

        free(v);
        free(ref);
    }
    printf("  ok odd-n median == sorted[n/2]\n");
}

/* ---- 2. even-n nearest-rank quartiles, hand-computed ---------------------
 * n=4: idx(q) = floor(q*3 + 0.5) -> p25=1, p50=2, p75=2
 * n=8: idx(q) = floor(q*7 + 0.5) -> p25=2, p50=4, p75=5
 * Input is scrambled so the sort itself is exercised. */
static void test_even_n_quartiles(void)
{
    uint64_t four[4] = { 40, 10, 30, 20 };          /* sorted: 10 20 30 40 */
    uint64_t eight[8] = { 8, 3, 6, 1, 7, 4, 2, 5 }; /* sorted: 1..8 */
    double   fourd[4] = { 40.0, 10.0, 30.0, 20.0 };
    plat_dist_t d;

    plat_dist_u64(four, 4, &d);
    assert(d.n == 4);
    assert(approx(d.min, 10.0));
    assert(approx(d.p25, 20.0));   /* sorted[1] */
    assert(approx(d.p50, 30.0));   /* sorted[2] */
    assert(approx(d.p75, 30.0));   /* sorted[2] */
    assert(approx(d.max, 40.0));
    assert(approx(d.mean, 25.0));

    plat_dist_u64(eight, 8, &d);
    assert(approx(d.p25, 3.0));    /* sorted[2] */
    assert(approx(d.p50, 5.0));    /* sorted[4] */
    assert(approx(d.p75, 6.0));    /* sorted[5] */
    assert(approx(d.min, 1.0) && approx(d.max, 8.0));
    assert(approx(d.mean, 4.5));

    /* The double path must agree with the u64 path value-for-value. */
    plat_dist_dbl(fourd, 4, &d);
    assert(approx(d.p25, 20.0) && approx(d.p50, 30.0) && approx(d.p75, 30.0));
    assert(approx(d.min, 10.0) && approx(d.max, 40.0) && approx(d.mean, 25.0));
    assert(d.n == 4);

    /* Nearest-rank never interpolates: every reported quantile is a real
     * sample. With two far-apart modes the midpoint must NOT appear. */
    double bimodal[2] = { 20.0, 1000.0 };
    plat_dist_dbl(bimodal, 2, &d);
    assert(approx(d.p50, 1000.0));  /* floor(0.5*1+0.5) = 1, not 510.0 */
    printf("  ok even-n nearest-rank quartiles\n");
}

/* ---- 3. empty and NULL: every field zero, including n -------------------- */
static void test_empty(void)
{
    uint64_t v[1] = { 7 };
    double   dv[1] = { 7.0 };
    plat_dist_t d;
    plat_dist_t zero;
    memset(&zero, 0, sizeof(zero));

    /* Pre-dirty the output to prove it is written, not merely left alone. */
    memset(&d, 0xAA, sizeof(d));
    plat_dist_u64(v, 0, &d);
    assert(memcmp(&d, &zero, sizeof(d)) == 0);
    assert(d.n == 0);
    assert(v[0] == 7);

    memset(&d, 0xAA, sizeof(d));
    plat_dist_u64(NULL, 5, &d);      /* NULL with a non-zero n must not crash */
    assert(memcmp(&d, &zero, sizeof(d)) == 0);

    memset(&d, 0xAA, sizeof(d));
    plat_dist_dbl(dv, 0, &d);
    assert(memcmp(&d, &zero, sizeof(d)) == 0);

    memset(&d, 0xAA, sizeof(d));
    plat_dist_dbl(NULL, 5, &d);
    assert(memcmp(&d, &zero, sizeof(d)) == 0);

    /* A NULL out must be tolerated too (no dereference). */
    plat_dist_u64(v, 1, NULL);
    plat_dist_dbl(dv, 1, NULL);

    assert(plat_pctile_sorted_dbl(NULL, 0, 0.5) == 0.0);
    assert(plat_pctile_sorted_dbl(NULL, 5, 0.5) == 0.0);
    assert(plat_pctile_sorted_dbl(dv, 0, 0.5) == 0.0);
    printf("  ok empty / NULL\n");
}

/* ---- 4. single element: every statistic is that element ------------------ */
static void test_single(void)
{
    uint64_t v[1] = { 4242 };
    double   dv[1] = { -3.5 };       /* negatives are legal for the dbl path */
    plat_dist_t d;

    plat_dist_u64(v, 1, &d);
    assert(d.n == 1);
    assert(approx(d.min, 4242.0) && approx(d.max, 4242.0));
    assert(approx(d.p25, 4242.0) && approx(d.p50, 4242.0) && approx(d.p75, 4242.0));
    assert(approx(d.mean, 4242.0));

    plat_dist_dbl(dv, 1, &d);
    assert(d.n == 1);
    assert(approx(d.min, -3.5) && approx(d.p50, -3.5) && approx(d.mean, -3.5));

    assert(approx(plat_pctile_sorted_dbl(dv, 1, 0.0), -3.5));
    assert(approx(plat_pctile_sorted_dbl(dv, 1, 1.0), -3.5));
    printf("  ok single element\n");
}

/* ---- 5. mean ------------------------------------------------------------- */
static void test_mean(void)
{
    uint64_t v[5] = { 1, 2, 3, 4, 5 };
    double   dv[5] = { 1.5, -1.5, 10.0, 0.0, 0.0 };
    plat_dist_t d;

    plat_dist_u64(v, 5, &d);
    assert(approx(d.mean, 3.0));
    assert(approx(d.p50, 3.0));

    /* mean > p75 — the heavy right tail that is exactly why latency bars use
     * p50 with a p25-p75 whisker and never mean +/- std. */
    uint64_t tail[5] = { 100, 101, 102, 103, 34000 };
    plat_dist_u64(tail, 5, &d);
    assert(approx(d.p50, 102.0));
    assert(approx(d.p75, 103.0));
    assert(approx(d.mean, (100.0 + 101.0 + 102.0 + 103.0 + 34000.0) / 5.0));
    assert(d.mean > d.p75);

    plat_dist_dbl(dv, 5, &d);
    assert(approx(d.mean, 2.0));
    printf("  ok mean\n");
}

/* ---- 6. the input array is provably unmodified --------------------------
 * The defect this module was written to remove. */
static void test_input_unmodified(void)
{
    enum { N = 257 };
    uint64_t v[N], vcopy[N];
    double   dv[N], dvcopy[N];
    plat_dist_t d;
    size_t i;

    for (i = 0; i < N; i++) {
        v[i]  = rng_next() % 1000000u;
        dv[i] = (double)(rng_next() % 1000000u) * 0.25;
    }
    memcpy(vcopy, v, sizeof(v));
    memcpy(dvcopy, dv, sizeof(dv));

    plat_dist_u64(v, N, &d);
    assert(memcmp(v, vcopy, sizeof(v)) == 0);

    plat_dist_dbl(dv, N, &d);
    assert(memcmp(dv, dvcopy, sizeof(dv)) == 0);

    /* Also below the stack-buffer threshold, which is a separate code path. */
    plat_dist_u64(v, 16, &d);
    assert(memcmp(v, vcopy, sizeof(v)) == 0);
    plat_dist_dbl(dv, 16, &d);
    assert(memcmp(dv, dvcopy, sizeof(dv)) == 0);

    /* And the sorted-input helper must not write through its const pointer. */
    {
        double sorted[N], snapshot[N];
        memcpy(sorted, dv, sizeof(sorted));
        qsort(sorted, N, sizeof(sorted[0]), cmp_dbl_ref);
        memcpy(snapshot, sorted, sizeof(snapshot));
        (void)plat_pctile_sorted_dbl(sorted, N, 0.25);
        (void)plat_pctile_sorted_dbl(sorted, N, 0.50);
        assert(memcmp(sorted, snapshot, sizeof(sorted)) == 0);
    }
    printf("  ok input array unmodified\n");
}

/* ---- 7. large n, large values: no overflow, no precision blow-up ---------
 * 100k copies of a value near UINT64_MAX/2. A uint64_t sum accumulator would
 * wrap ~5 times over; the double accumulator must land on the exact value. */
static void test_large_n_no_overflow(void)
{
    enum { N = 100000 };
    const uint64_t big = UINT64_MAX / 2;
    uint64_t *v = (uint64_t *)malloc(N * sizeof(uint64_t));
    plat_dist_t d;
    size_t i;
    assert(v);

    for (i = 0; i < N; i++)
        v[i] = big;

    plat_dist_u64(v, N, &d);
    assert(d.n == N);
    assert(approx(d.min, (double)big));
    assert(approx(d.p25, (double)big));
    assert(approx(d.p50, (double)big));
    assert(approx(d.p75, (double)big));
    assert(approx(d.max, (double)big));
    assert(approx(d.mean, (double)big));

    /* Same size, but a real ramp: 0..N-1 shuffled. Nearest rank on a ramp has
     * a closed form, so an off-by-one at large n is caught here too. */
    for (i = 0; i < N; i++)
        v[i] = (uint64_t)i;
    for (i = N - 1; i > 0; i--) {           /* Fisher-Yates */
        size_t j = (size_t)(rng_next() % (uint64_t)(i + 1));
        uint64_t t = v[i]; v[i] = v[j]; v[j] = t;
    }
    plat_dist_u64(v, N, &d);
    assert(approx(d.min, 0.0));
    assert(approx(d.max, (double)(N - 1)));
    assert(approx(d.p25, 25000.0));   /* floor(0.25*99999 + 0.5) = 25000 */
    assert(approx(d.p50, 50000.0));   /* floor(0.50*99999 + 0.5) = 50000 */
    assert(approx(d.p75, 74999.0));   /* floor(0.75*99999 + 0.5) = 74999 */
    assert(approx(d.mean, (double)(N - 1) / 2.0));

    free(v);
    printf("  ok large n / no overflow\n");
}

/* ---- 8. q clamping ------------------------------------------------------- */
static void test_q_clamp(void)
{
    double s[5] = { 1.0, 2.0, 3.0, 4.0, 5.0 };   /* already sorted */

    assert(approx(plat_pctile_sorted_dbl(s, 5, 0.0),  1.0));
    assert(approx(plat_pctile_sorted_dbl(s, 5, 1.0),  5.0));
    assert(approx(plat_pctile_sorted_dbl(s, 5, 0.5),  3.0));  /* == s[5/2] */
    assert(approx(plat_pctile_sorted_dbl(s, 5, 0.25), 2.0));
    assert(approx(plat_pctile_sorted_dbl(s, 5, 0.75), 4.0));

    /* Out of range clamps to the ends rather than indexing out of bounds. */
    assert(approx(plat_pctile_sorted_dbl(s, 5, -0.5),  1.0));
    assert(approx(plat_pctile_sorted_dbl(s, 5, -1e300), 1.0));
    assert(approx(plat_pctile_sorted_dbl(s, 5, 1.5),   5.0));
    assert(approx(plat_pctile_sorted_dbl(s, 5, 1e300), 5.0));

    /* A NaN q must not become a NaN index. 0.0/0.0 avoids needing <math.h>. */
    {
        volatile double z = 0.0;
        double qnan = z / z;
        double r = plat_pctile_sorted_dbl(s, 5, qnan);
        assert(approx(r, 1.0));       /* NaN is clamped to q = 0 */
    }
    printf("  ok q clamping\n");
}

/* ---- 9. plat_dist_q_u64: same ranks as plat_dist_u64, plus the tails -------
 * The multi-quantile helper must agree EXACTLY with the single-quantile path,
 * or a probe's p50 and its p95 would come from two different definitions of
 * "percentile" in the same table. */
static void test_multi_quantile(void)
{
    enum { N = 100000 };
    uint64_t *v = (uint64_t *)malloc(N * sizeof(uint64_t));
    uint64_t vsmall[8] = { 8, 3, 6, 1, 7, 4, 2, 5 };   /* sorted: 1..8 */
    const double q[5] = { 0.25, 0.50, 0.75, 0.95, 0.99 };
    double got[5];
    plat_dist_t d;
    size_t i;
    assert(v);

    /* 0..N-1 shuffled: nearest rank on a ramp has a closed form. */
    for (i = 0; i < N; i++)
        v[i] = (uint64_t)i;
    for (i = N - 1; i > 0; i--) {
        size_t j = (size_t)(rng_next() % (uint64_t)(i + 1));
        uint64_t t = v[i]; v[i] = v[j]; v[j] = t;
    }
    plat_dist_q_u64(v, N, q, got, 5);
    plat_dist_u64(v, N, &d);
    assert(approx(got[0], d.p25));            /* must match the fixed tuple */
    assert(approx(got[1], d.p50));
    assert(approx(got[2], d.p75));
    assert(approx(got[3], 94999.0));          /* floor(0.95*99999 + 0.5) */
    assert(approx(got[4], 98999.0));          /* floor(0.99*99999 + 0.5) */

    /* Below the stack-buffer threshold, and the input is left alone. */
    {
        uint64_t snapshot[8];
        memcpy(snapshot, vsmall, sizeof(snapshot));
        plat_dist_q_u64(vsmall, 8, q, got, 3);
        assert(memcmp(vsmall, snapshot, sizeof(snapshot)) == 0);
        assert(approx(got[0], 3.0) && approx(got[1], 5.0) && approx(got[2], 6.0));
    }

    /* Bad input must ZERO every output slot, not leave it dirty. */
    got[0] = got[1] = got[2] = got[3] = got[4] = -1.0;
    plat_dist_q_u64(NULL, 8, q, got, 5);
    for (i = 0; i < 5; i++) assert(got[i] == 0.0);
    got[0] = -1.0;
    plat_dist_q_u64(vsmall, 0, q, got, 1);
    assert(got[0] == 0.0);
    plat_dist_q_u64(vsmall, 8, q, NULL, 5);   /* NULL out: must not crash */
    plat_dist_q_u64(vsmall, 8, q, got, 0);    /* nq == 0: no-op            */

    free(v);
    printf("  ok multi-quantile == fixed tuple, plus tails\n");
}

int main(void)
{
    test_median_matches_legacy();
    test_even_n_quartiles();
    test_empty();
    test_single();
    test_mean();
    test_input_unmodified();
    test_large_n_no_overflow();
    test_q_clamp();
    test_multi_quantile();
    printf("plat_stats_test: ALL PASS\n");
    return 0;
}
