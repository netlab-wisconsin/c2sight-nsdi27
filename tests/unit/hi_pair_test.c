/**
 * File: tests/unit/hi_pair_test.c
 * Author: Peichen Guo
 * Description:
 *   The paired forwarding-pressure pool (hi_pair.h).  No root, no FPGA, no
 *   NUMA node: malloc'd memory and pin_freq=0, which is the pool's laptop
 *   mode (pin failures ignored, no P-state ramp).
 *
 *   WHAT THIS CAN AND CANNOT PIN.  It cannot check that the traffic is really
 *   a cache-to-cache forward -- that needs the rig's counters and lives in the
 *   probe's G1 gate.  What it CAN pin is the handshake, and the handshake is
 *   where a silent failure would come from: a pool whose two sides run one
 *   buffer out of phase, or into the same buffer, still produces a plausible
 *   GiB/s number under the same label.
 *
 *   Four things, in order of importance:
 *     1. A CONSUMER NEVER READS A BUFFER THE HOLDER IS STILL WRITING
 *        (hi_pair.h invariant 1).  The holder stamps a generation number into
 *        every line before publishing; the consumer compares each line
 *        against the first of its pass.  torn_lines MUST be 0.
 *     2. EVERY PUBLISHED BUFFER IS DRAINED.  fills and passes track each
 *        other to within one buffer per pair -- at most one buffer can be
 *        in flight on each side at any instant.  A pool that filled without
 *        draining (or drained a buffer twice) breaks that immediately.
 *     3. THE BYTE ACCOUNTING IS EXACT.  consumer_lines == passes x lines per
 *        buffer, holder_lines == fills x lines per buffer.  The x axis of
 *        every path1 v3 figure is consumer_lines x 64 B, so a partial pass
 *        counted as a whole one moves the axis.
 *     4. THE PACER MEANS GiB/s.  A commanded rate delivers roughly that many
 *        bytes -- the wave deadline, not a per-chunk one (a per-chunk
 *        deadline divides the delivered rate by npairs, which is the specific
 *        error the band below excludes).
 *
 *   Plus the config refusals: they are the difference between a REFUSED run
 *   and a run that silently measures half the pairs.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../../src/experiments/home_interference/hi_pair.h"
#include "../../src/experiments/home_interference/hi_chain.h"

enum { NPAIR = 2 };
#define BUF_BYTES   (64ull << 10)
#define CHUNK_BYTES (16ull << 10)

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(void)
{
    const uint64_t lines_per_buf = BUF_BYTES / HI_LINE;
    size_t arena_bytes = (size_t)NPAIR * 2 * BUF_BYTES;
    char *arena = aligned_alloc(HI_LINE, arena_bytes);
    assert(arena);
    memset(arena, 0, arena_bytes);

    int ccpu[NPAIR] = { 0, 1 };
    int hcpu[NPAIR] = { 2, 3 };

    hi_pair_cfg_t cfg = {
        .npairs = NPAIR, .consumer_cpus = ccpu, .holder_cpus = hcpu,
        .arena = arena, .buf_bytes = BUF_BYTES, .chunk_bytes = CHUNK_BYTES,
        .pin_freq = 0,
    };

    /* --- config refusals -------------------------------------------------
     * Each of these would otherwise run and produce a number.  A consumer and
     * a holder on ONE cpu is the worst of them: the "forward" becomes a hit
     * in the same core's own L2, so the pool reports its commanded rate while
     * generating none of the traffic the x axis claims. */
    {
        hi_pair_pool_t bad;
        hi_pair_cfg_t b = cfg;
        b.npairs = 0;                assert(hi_pair_start(&bad, &b) == -1);
        b = cfg; b.arena = NULL;     assert(hi_pair_start(&bad, &b) == -1);
        b = cfg; b.chunk_bytes = 0;  assert(hi_pair_start(&bad, &b) == -1);
        b = cfg; b.chunk_bytes = 100;/* not a multiple of a line */
                                     assert(hi_pair_start(&bad, &b) == -1);
        b = cfg; b.buf_bytes = CHUNK_BYTES + HI_LINE;   /* partial last chunk */
                                     assert(hi_pair_start(&bad, &b) == -1);
        int same[NPAIR] = { 0, 1 };
        b = cfg; b.holder_cpus = same;
                                     assert(hi_pair_start(&bad, &b) == -1);
    }

    /* --- unpaced: the handshake under maximum pressure -------------------
     * Unpaced is the harshest case for invariant 1: nothing throttles either
     * side, so if the flags admitted both into one buffer it would happen
     * here. */
    hi_pair_pool_t p;
    hi_pair_counts_t c;
    assert(hi_pair_start(&p, &cfg) == 0);
    hi_pair_release(&p, -1.0);
    usleep(200000);
    assert(hi_pair_park(&p) == 0);
    hi_pair_snap(&p, &c);

    assert(c.torn_lines == 0);                     /* invariant 1           */
    assert(c.fills  > 0);
    assert(c.passes > 0);
    /* At most one buffer in flight per pair on each side, so the two counts
     * can differ by at most 2 per pair (one published-not-yet-drained, one
     * being filled).  A larger gap means the two sides are not alternating
     * over the same pair of buffers. */
    assert(c.fills >= c.passes);
    assert(c.fills - c.passes <= (uint64_t)(2 * NPAIR));
    /* The consumer meters per CHUNK and the park can land mid-buffer, so its
     * line count is a whole number of passes plus at most one partial buffer
     * per pair.  The holder meters per FILL, which is atomic with respect to
     * the park, so its count is exact. */
    assert(c.consumer_lines >= c.passes * lines_per_buf);
    assert(c.consumer_lines <  (c.passes + NPAIR) * lines_per_buf);
    assert(c.holder_lines   == c.fills * lines_per_buf);

    /* --- paced: a commanded rate means GiB/s ---------------------------- */
    const double target = 0.25;              /* low: must not saturate      */
    double t0 = now_s();
    hi_pair_release(&p, target);
    usleep(300000);
    assert(hi_pair_park(&p) == 0);
    double win = now_s() - t0;
    hi_pair_snap(&p, &c);

    assert(c.torn_lines == 0);
    double want  = target * (double)(1ull << 30) * win / (double)HI_LINE;
    double ratio = (double)c.consumer_lines / want;
    /* The band excludes a per-CHUNK deadline (which would divide the rate by
     * NPAIR) and nothing else; it stays loose on both sides so a loaded box
     * cannot flake it. */
    if (ratio < 0.4 || ratio > 2.0)
        fprintf(stderr, "hi_pair_test: paced rate off band: lines=%llu "
                "want=%.0f ratio=%.3f window=%.3f s\n",
                (unsigned long long)c.consumer_lines, want, ratio, win);
    assert(ratio > 0.4 && ratio < 2.0);
    /* The counters were CLEARED by the second release, so this window's
     * numbers cannot carry the unpaced window's. */
    assert(c.consumer_lines < (uint64_t)want * 2 + lines_per_buf);

    /* --- rung 0 parks BOTH sides ---------------------------------------- *
     * The holder is not paced, so the only thing that stops it is the
     * handshake plus the park.  A rung-0 cell that still generated traffic
     * would put a floor under the x axis that no figure could subtract. */
    hi_pair_release(&p, 0.0);
    usleep(50000);
    hi_pair_snap(&p, &c);
    assert(c.consumer_lines == 0 && c.holder_lines == 0);
    assert(hi_pair_park(&p) == 0);

    hi_pair_stop(&p);
    hi_pair_stop(&p);                              /* idempotent            */

    /* --- the LIST arena, and the WRITING consumer (ldir_sf_busy ds §14.3) -
     * The pin pool's shape: the two buffers of a pair are slices of a line
     * LIST, and the consumer STORES at +HI_STORE_OFF before it reads the
     * stamp.  Three things are pinned here, and the first is the one the
     * construction stands on -- a consumer that only read would demote the
     * holder's M line to two-core S, and a two-core S line leaves the snoop
     * filter, i.e. the pool would stop pinning the ways it exists to pin.
     *
     *   (a) invariant 1 still holds with the store in front of the read;
     *   (b) the store really landed, on EVERY line, and at +HI_STORE_OFF
     *       ONLY -- offset 0 still carries the holder's generation;
     *   (c) write = 0 over the same list behaves as before (no byte moved). */
    {
        volatile uint64_t **list = calloc((size_t)NPAIR * 2 * lines_per_buf,
                                          sizeof *list);
        assert(list);
        memset(arena, 0, arena_bytes);
        for (uint64_t i = 0; i < (uint64_t)NPAIR * 2 * lines_per_buf; i++)
            list[i] = (volatile uint64_t *)(arena + i * HI_LINE);

        hi_pair_cfg_t lc = cfg;
        lc.arena       = NULL;
        lc.arena_lines = (volatile uint64_t *const *)list;
        lc.arena_count = (uint64_t)NPAIR * 2 * lines_per_buf;

        hi_pair_pool_t lp;
        hi_pair_counts_t lcnt;
        assert(hi_pair_start(&lp, &lc) == 0);

        /* (c) FIRST, while every +HI_STORE_OFF byte is still 0: a reading
         * consumer must leave them 0.  Doing it after the writing pass could
         * not tell "did not write" from "wrote the same value again". */
        hi_pair_release2(&lp, -1.0, 0);
        usleep(150000);
        assert(hi_pair_park(&lp) == 0);
        hi_pair_snap(&lp, &lcnt);
        assert(lcnt.torn_lines == 0);
        assert(lcnt.consumer_lines > 0);
        for (uint64_t i = 0; i < lc.arena_count; i++)
            assert(*(const volatile uint8_t *)((char *)list[i] + HI_STORE_OFF)
                   == 0);

        /* (a) and (b): the same pool, the same list, consumers WRITING. */
        hi_pair_release2(&lp, -1.0, 1);
        usleep(300000);
        assert(hi_pair_park(&lp) == 0);
        hi_pair_snap(&lp, &lcnt);
        assert(lcnt.torn_lines == 0);                       /* (a)          */
        assert(lcnt.consumer_lines > 0);
        assert(lcnt.holder_lines   > 0);

        uint64_t stored = 0, stamped = 0;
        for (uint64_t i = 0; i < lc.arena_count; i++) {
            const char *ln = (const char *)list[i];
            if (*(const volatile uint8_t *)(ln + HI_STORE_OFF)) stored++;
            if (*(const volatile uint64_t *)ln) stamped++;
        }
        /* Unpaced for 0.3 s over 4096 lines: every line is written many times
         * over, so "every one of them" is the right assertion, not "most". */
        assert(stored  == lc.arena_count);                  /* (b) the store */
        assert(stamped == lc.arena_count);                  /* (b) offset 0  */

        assert(hi_pair_park(&lp) == 0);
        hi_pair_stop(&lp);
        free(list);
    }

    free(arena);
    printf("hi_pair_test: ALL PASS\n");
    return 0;
}
