/**
 * File: src/bandwidth/bw_stats.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-08-02
 * Description:
 *   Implementation of the pure-logic bandwidth helpers declared in
 *   include/bandwidth/bw_stats.h: pairing traffic-generator trace beats into
 *   per-op latencies, plus percentile/mean over the result.
 *
 *   No hardware, no I/O, no global state — every entry point is reentrant so
 *   the harness can post-process several trace drains in parallel. Unit tests
 *   live in src/bandwidth/bw_stats_test.c and need no root.
 *
 *   Pairing note: the AXI id is 12 bits, so at most 4096 ops can be in flight
 *   and one direct-mapped slot per id is enough to match a DONE to its ISSUE
 *   in O(1). Ids are recycled as soon as an op retires, which is why a slot is
 *   cleared on match and why a second ISSUE on a still-open id overwrites the
 *   first (a lost DONE must not make the *next* op look absurdly slow).
 */
#include <stdlib.h>
#include <string.h>

#include "bandwidth/bw_stats.h"

#define BW_ID_SLOTS 4096u
#define BW_ID_MASK  (BW_ID_SLOTS - 1u)

/* The shared trace timer is 48 bits and free-running: it is not reset per run,
 * so a long capture can straddle a wrap. Masking the difference to 48 bits
 * makes the delta correct across one wrap and is a no-op otherwise, because a
 * single op's latency is always far below 2^48 ticks (~8 days at 400 MHz). */
#define BW_TS_MASK  0x0000FFFFFFFFFFFFULL

size_t bw_pair_latencies(const bw_beat_t *beats, size_t n,
                         uint64_t *lat_ticks, size_t max_pairs)
{
    uint64_t issue_ts[BW_ID_SLOTS];
    uint8_t  issue_valid[BW_ID_SLOTS];
    size_t   pairs = 0;

    if (!beats || n == 0 || !lat_ticks || max_pairs == 0)
        return 0;

    /* Only the validity flags need clearing; issue_ts is written before read. */
    memset(issue_valid, 0, sizeof(issue_valid));

    for (size_t i = 0; i < n; i++) {
        unsigned id = (unsigned)beats[i].op_id & BW_ID_MASK;

        if (beats[i].kind == BW_BEAT_ISSUE) {
            issue_ts[id]    = beats[i].ts;
            issue_valid[id] = 1;
            continue;
        }

        /* DONE without a live ISSUE: the ISSUE scrolled out of the trace ring
         * (or the capture started mid-flight) — drop it rather than guess. */
        if (!issue_valid[id])
            continue;

        lat_ticks[pairs++] = (beats[i].ts - issue_ts[id]) & BW_TS_MASK;
        issue_valid[id] = 0;
        if (pairs == max_pairs)
            break;
    }

    return pairs;
}

static int bw_cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    /* Compare, never subtract: the tick deltas do not fit an int. */
    return (x > y) - (x < y);
}

double bw_percentile(uint64_t *v, size_t n, double p)
{
    if (!v || n == 0)
        return 0.0;

    qsort(v, n, sizeof(*v), bw_cmp_u64);
    if (n == 1)
        return (double)v[0];

    /* Written as !(p >= 0) so a NaN percentile clamps to 0 instead of feeding
     * an undefined double->size_t conversion below. */
    if (!(p >= 0.0))
        p = 0.0;
    if (p > 100.0)
        p = 100.0;

    double rank = (p / 100.0) * (double)(n - 1);
    size_t lo   = (size_t)rank;
    if (lo >= n - 1)
        return (double)v[n - 1];

    double frac = rank - (double)lo;
    double a    = (double)v[lo];
    double b    = (double)v[lo + 1];
    return a + frac * (b - a);
}

double bw_mean(const uint64_t *v, size_t n)
{
    long double sum = 0.0L;   /* a 64-bit accumulator can overflow on big runs */

    if (!v || n == 0)
        return 0.0;

    for (size_t i = 0; i < n; i++)
        sum += (long double)v[i];

    return (double)(sum / (long double)n);
}
