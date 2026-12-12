/**
 * File: src/bandwidth/bw_stats_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-08-02
 * Description:
 *   Pure unit test (no hardware, no root) for the bandwidth harness' trace
 *   pairing and percentile helpers in include/bandwidth/bw_stats.h.
 *
 *   The cases here pin the behaviour that the open-loop bandwidth runs depend
 *   on: the traffic generator keeps ~64 ops in flight, so DONE beats come back
 *   out of order and must be matched by the 12-bit AXI op_id, the trace ring
 *   truncates on both ends (a DONE whose ISSUE scrolled out, an ISSUE whose
 *   DONE has not landed yet), and op_id wraps every 4096 ops.
 *
 *   Build/run: gcc ... src/bandwidth/bw_stats.c src/bandwidth/bw_stats_test.c
 *              && ./bw_stats_test   -> prints PASS
 */

/* A -DNDEBUG in some other build profile would silently turn every assert()
 * below into a no-op and make this test pass without checking anything. */
#undef NDEBUG

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bandwidth/bw_stats.h"

/* Relative compare: the large-magnitude mean case cannot use an absolute eps. */
static int approx(double a, double b)
{
    double d = fabs(a - b);
    return d <= 1e-9 * (1.0 + fabs(b));
}

static bw_beat_t mk(uint8_t kind, uint16_t op_id, uint64_t ts)
{
    bw_beat_t b;
    b.ts    = ts;
    b.op_id = op_id;
    b.kind  = kind;
    return b;
}

#define I(id, ts) mk(BW_BEAT_ISSUE, (id), (ts))
#define D(id, ts) mk(BW_BEAT_DONE,  (id), (ts))

/* ---- 1. simple in-order pairing ---- */
static void test_in_order(void)
{
    bw_beat_t beats[] = { I(1, 0), D(1, 10), I(2, 5), D(2, 25) };
    uint64_t lat[8];
    size_t n = bw_pair_latencies(beats, 4, lat, 8);
    assert(n == 2);
    assert(lat[0] == 10);
    assert(lat[1] == 20);
    printf("  ok in-order pairing\n");
}

/* ---- 2. pipelined completion: match by op_id, not by position ---- */
static void test_out_of_order(void)
{
    bw_beat_t beats[] = {
        I(10, 100), I(11, 110), I(12, 120),
        D(12, 200),                 /* 80  */
        D(10, 210),                 /* 110 */
        D(11, 230),                 /* 120 */
    };
    uint64_t lat[8];
    size_t n = bw_pair_latencies(beats, 6, lat, 8);
    assert(n == 3);
    /* Latencies come out in DONE order, each one matched to its own ISSUE. */
    assert(lat[0] == 80);
    assert(lat[1] == 110);
    assert(lat[2] == 120);
    printf("  ok out-of-order pairing\n");
}

/* ---- 3. orphan DONE (its ISSUE scrolled out of the ring) is dropped ---- */
static void test_orphan_done(void)
{
    bw_beat_t beats[] = { D(5, 50), I(5, 60), D(5, 90) };
    uint64_t lat[8];
    size_t n = bw_pair_latencies(beats, 3, lat, 8);
    assert(n == 1);
    assert(lat[0] == 30);

    /* A DONE may only be consumed once: the slot is cleared on match. */
    bw_beat_t twice[] = { I(5, 10), D(5, 20), D(5, 40) };
    n = bw_pair_latencies(twice, 3, lat, 8);
    assert(n == 1);
    assert(lat[0] == 10);
    printf("  ok orphan DONE dropped\n");
}

/* ---- 4. dangling ISSUE (DONE not captured before ring truncation) ---- */
static void test_dangling_issue(void)
{
    bw_beat_t beats[] = { I(1, 0), I(2, 5), D(2, 25) };
    uint64_t lat[8];
    size_t n = bw_pair_latencies(beats, 3, lat, 8);
    assert(n == 1);
    assert(lat[0] == 20);

    /* All-ISSUE trace yields nothing at all. */
    bw_beat_t only_i[] = { I(1, 0), I(2, 5), I(3, 9) };
    n = bw_pair_latencies(only_i, 3, lat, 8);
    assert(n == 0);
    printf("  ok dangling ISSUE dropped\n");
}

/* ---- 5. op_id wrap and re-issue before completion ---- */
static void test_id_wrap_and_reuse(void)
{
    uint64_t lat[8];

    /* ids straddling the 12-bit wrap all pair independently. */
    bw_beat_t wrap[] = {
        I(4094, 0), I(4095, 1), I(0, 2), I(1, 3),
        D(4094, 100), D(4095, 102), D(0, 104), D(1, 106),
    };
    size_t n = bw_pair_latencies(wrap, 8, lat, 8);
    assert(n == 4);
    assert(lat[0] == 100);
    assert(lat[1] == 101);
    assert(lat[2] == 102);
    assert(lat[3] == 103);

    /* Re-issued id before its DONE: the latest unmatched ISSUE wins, so the
     * reported latency is 30-20, not 30-10. */
    bw_beat_t reuse[] = { I(7, 10), I(7, 20), D(7, 30) };
    n = bw_pair_latencies(reuse, 3, lat, 8);
    assert(n == 1);
    assert(lat[0] == 10);

    /* Out-of-range id must be masked, not indexed out of bounds. */
    bw_beat_t oob[] = { I(4096 + 7, 10), D(7, 40) };
    n = bw_pair_latencies(oob, 2, lat, 8);
    assert(n == 1);
    assert(lat[0] == 30);
    printf("  ok op_id wrap / reuse / masking\n");
}

/* ---- 6. max_pairs cap ---- */
static void test_max_pairs(void)
{
    bw_beat_t beats[] = {
        I(1, 0), D(1, 1), I(2, 0), D(2, 2), I(3, 0), D(3, 3),
        I(4, 0), D(4, 4), I(5, 0), D(5, 5),
    };
    uint64_t lat[8];
    const uint64_t sentinel = 0xDEADBEEFULL;
    for (size_t i = 0; i < 8; i++)
        lat[i] = sentinel;

    size_t n = bw_pair_latencies(beats, 10, lat, 3);
    assert(n == 3);
    assert(lat[0] == 1 && lat[1] == 2 && lat[2] == 3);
    for (size_t i = 3; i < 8; i++)
        assert(lat[i] == sentinel);   /* nothing written past max_pairs */

    /* Degenerate caps must not write at all. */
    n = bw_pair_latencies(beats, 10, lat, 0);
    assert(n == 0);
    assert(lat[0] == 1);              /* untouched from the run above */

    n = bw_pair_latencies(NULL, 0, lat, 8);
    assert(n == 0);
    printf("  ok max_pairs cap\n");
}

/* ---- 7. percentiles ---- */
static void test_percentile(void)
{
    uint64_t v[100];
    for (size_t i = 0; i < 100; i++)
        v[i] = 100 - i;              /* descending: sorting must be observable */

    /* rank = p/100 * (n-1); n=100 -> p50 = 50.5, p95 = 95.05, p99 = 99.01 */
    double p50 = bw_percentile(v, 100, 50.0);
    assert(approx(p50, 50.5));
    for (size_t i = 0; i < 100; i++)
        assert(v[i] == i + 1);       /* sorted ascending IN PLACE */

    assert(approx(bw_percentile(v, 100, 95.0), 95.05));
    assert(approx(bw_percentile(v, 100, 99.0), 99.01));
    assert(approx(bw_percentile(v, 100, 0.0), 1.0));
    assert(approx(bw_percentile(v, 100, 100.0), 100.0));

    /* p is clamped to [0,100]. */
    assert(approx(bw_percentile(v, 100, -10.0), 1.0));
    assert(approx(bw_percentile(v, 100, 1e6), 100.0));

    uint64_t one[1] = { 4242 };
    assert(approx(bw_percentile(one, 1, 50.0), 4242.0));
    assert(approx(bw_percentile(one, 1, 99.0), 4242.0));

    uint64_t none[1] = { 7 };
    assert(bw_percentile(none, 0, 50.0) == 0.0);
    assert(none[0] == 7);            /* n==0 must not touch the array */
    assert(bw_percentile(NULL, 0, 50.0) == 0.0);

    /* Interpolation between two distinct ranks. */
    uint64_t two[2] = { 100, 0 };
    assert(approx(bw_percentile(two, 2, 50.0), 50.0));
    assert(two[0] == 0 && two[1] == 100);
    printf("  ok percentiles\n");
}

/* ---- 8. mean ---- */
static void test_mean(void)
{
    uint64_t v[4] = { 1, 2, 3, 4 };
    assert(approx(bw_mean(v, 4), 2.5));
    assert(v[0] == 1 && v[3] == 4);  /* bw_mean does not modify its input */

    assert(bw_mean(v, 0) == 0.0);
    assert(bw_mean(NULL, 0) == 0.0);

    /* Must not overflow a 64-bit accumulator. */
    uint64_t big[4];
    for (size_t i = 0; i < 4; i++)
        big[i] = UINT64_MAX / 2;
    assert(approx(bw_mean(big, 4), (double)(UINT64_MAX / 2)));
    printf("  ok mean\n");
}

/* ---- 9. tick conversion (400 MHz shared timer) ---- */
static void test_ticks_to_ns(void)
{
    assert(approx(bw_ticks_to_ns(400.0), 1000.0));
    assert(approx(bw_ticks_to_ns(0.0), 0.0));
    printf("  ok ticks->ns\n");
}

int main(void)
{
    test_in_order();
    test_out_of_order();
    test_orphan_done();
    test_dangling_issue();
    test_id_wrap_and_reuse();
    test_max_pairs();
    test_percentile();
    test_mean();
    test_ticks_to_ns();
    printf("PASS\n");
    return 0;
}
