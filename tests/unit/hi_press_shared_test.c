/**
 * File: tests/unit/hi_press_shared_test.c
 * Author: Peichen Guo
 * Description:
 *   Pins the two properties the GDir `shared` pressure mode rests on
 *   (doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §2.3, §4; plan §0.5):
 *
 *     1. the sweeper's address stream is a BIJECTION onto the target block's
 *        lines -- every line exactly once, no line twice, across every thread
 *        of the pool -- because a second touch of a line is a hit in the
 *        pressure core's own cache and would inflate the achieved GiB/s that
 *        is the figure's x axis (gate G6);
 *     2. any PREFIX of that stream is scattered over the whole block rather
 *        than a contiguous run, because a paced sweeper is always stopped
 *        mid-block and the covered subset is what the probe samples against.
 *
 *   Plus the lead-window bounds (the sweeper must never aim at a block the
 *   probe has reached or passed) and the coverage bitmap.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/home_interference/hi_chain.h"
#include "../../src/experiments/home_interference/hi_press.h"

static unsigned char seen[HI_LINES_PER_BLOCK];

int main(void)
{
    /* ---- the lead window ------------------------------------------------ */
    /* wa == 0 would put the sweeper in the block the probe is inside. */
    assert(hi_press_target_block(0, 0, 1536) == -1);
    assert(hi_press_target_block(9, 0, 1536) == -1);
    /* the lead is FIXED at exactly wa blocks, and strictly ahead */
    assert(hi_press_target_block(0, 2, 1536) == 2);
    assert(hi_press_target_block(7, 2, 1536) == 9);
    assert(hi_press_target_block(7, 64, 1536) == 71);
    /* off the end of the extent -> nothing to do, never a wrapped block */
    assert(hi_press_target_block(1535, 2, 1536) == -1);
    assert(hi_press_target_block(1534, 2, 1536) == -1);
    assert(hi_press_target_block(1533, 2, 1536) == 1535);
    /* a probe that walked off the end (cur == nblocks) is also empty */
    assert(hi_press_target_block(1536, 2, 1536) == -1);

    /* ---- bijection, for several pool widths ----------------------------- */
    for (int nt = 1; nt <= 16; nt++) {
        uint64_t total = 0;
        memset(seen, 0, sizeof(seen));
        for (int tid = 0; tid < nt; tid++) {
            uint64_t mine = hi_press_lines_for(tid, nt);
            total += mine;
            for (uint64_t k = 0; k < mine; k++) {
                uint64_t l = hi_press_line_at(k, tid, nt);
                assert(l < HI_LINES_PER_BLOCK);
                assert(!seen[l]);            /* no line twice, ever */
                seen[l] = 1;
            }
        }
        assert(total == HI_LINES_PER_BLOCK); /* the shares tile the block */
        for (uint64_t l = 0; l < HI_LINES_PER_BLOCK; l++)
            assert(seen[l]);                 /* and cover it */
    }

    /* ---- a prefix is SCATTERED, not a contiguous run --------------------- *
     * The failure this guards against is a "simplification" to
     * line = k*nthreads + tid, which is a bijection too but sweeps the block
     * in address order: a sweeper stopped at 3 % coverage would then have
     * touched only the first 3 % of the block, putting every covered line in
     * the same few DRAM pages.  Measure the span of a 1 % prefix: scattered
     * draws span nearly the whole block, a contiguous run spans 1 % of it. */
    {
        const int nt = 4;
        uint64_t lo = HI_LINES_PER_BLOCK, hi = 0;
        uint64_t pref = HI_LINES_PER_BLOCK / 100 / nt;   /* 1 % of the block */
        for (int tid = 0; tid < nt; tid++)
            for (uint64_t k = 0; k < pref; k++) {
                uint64_t l = hi_press_line_at(k, tid, nt);
                if (l < lo) lo = l;
                if (l > hi) hi = l;
            }
        assert(hi - lo > HI_LINES_PER_BLOCK * 9 / 10);
    }

    /* ---- the coverage bitmap -------------------------------------------- */
    {
        static uint64_t a[HI_PRESS_BM_WORDS], b[HI_PRESS_BM_WORDS];
        hi_press_bm_clear(a);
        hi_press_bm_clear(b);
        assert(hi_press_bm_count(a) == 0);
        assert(hi_press_bm_set(a, 0) == 0);
        assert(hi_press_bm_set(a, 0) == 1);          /* reports the duplicate */
        assert(hi_press_bm_count(a) == 1);
        assert(hi_press_bm_set(a, 63) == 0);
        assert(hi_press_bm_set(a, 64) == 0);
        assert(hi_press_bm_set(a, HI_LINES_PER_BLOCK - 1) == 0);
        assert(hi_press_bm_count(a) == 4);
        /* OR is a merge, and disjoint inputs add */
        assert(hi_press_bm_set(b, 1000) == 0);
        assert(hi_press_bm_set(b, 2000) == 0);
        hi_press_bm_or(a, b);
        assert(hi_press_bm_count(a) == 6);
        hi_press_bm_clear(a);
        assert(hi_press_bm_count(a) == 0);

        /* the sweep's own stripes are disjoint, so the merged count is the
         * sum -- the property press_cover is computed from */
        const int nt = 8;
        static uint64_t merged[HI_PRESS_BM_WORDS], per[HI_PRESS_BM_WORDS];
        hi_press_bm_clear(merged);
        uint64_t sum = 0, pref = 137;
        for (int tid = 0; tid < nt; tid++) {
            hi_press_bm_clear(per);
            for (uint64_t k = 0; k < pref; k++)
                assert(hi_press_bm_set(per, hi_press_line_at(k, tid, nt)) == 0);
            sum += hi_press_bm_count(per);
            hi_press_bm_or(merged, per);
        }
        assert(sum == (uint64_t)nt * pref);
        assert(hi_press_bm_count(merged) == sum);
    }

    printf("hi_press_shared_test: OK\n");
    return 0;
}
