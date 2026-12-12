#include <assert.h>
#include <stdio.h>
#include "../../src/experiments/home_interference/hi_window.h"
#include "../../src/experiments/home_interference/hi_chain.h"

int main(void)
{
    /* behind: cur==0 -> empty */
    assert(hi_window_pick_behind(0, 2, 12345) == -1);
    /* behind: wb==0 -> empty window too (spec §2: [cur-0, cur-1] is empty),
     * not a modulo-by-zero.  Two cur values, not a single-point check. */
    assert(hi_window_pick_behind(5, 0, 12345) == -1);
    assert(hi_window_pick_behind(1, 0, 999999) == -1);
    /* behind: window [cur-wb, cur-1], clamped at 0 */
    uint64_t s = 7;
    int saw_blk3 = 0, saw_blk4 = 0;
    /* BLOCK diversity and LINE diversity are separate properties and need
     * separate assertions.  A single "two different idx values occurred" test
     * is satisfied by block diversity alone: mutate hi_window.c:17 to
     * `uint64_t line = 0;` and every draw is still either 3*32768 or 4*32768,
     * two distinct values -- while the behind interferer would hammer 2 lines
     * instead of 32768, which silently changes what behind_* measures.  So
     * count the DISTINCT in-block line indices too. */
    static unsigned char seen_line[HI_LINES_PER_BLOCK];
    unsigned nline = 0;
    for (int i = 0; i < 100000; i++) {
        long long idx = hi_window_pick_behind(5, 2, hi_mix64(&s));
        assert(idx >= 0);
        uint64_t blk  = (uint64_t)idx / HI_LINES_PER_BLOCK;
        uint64_t line = (uint64_t)idx % HI_LINES_PER_BLOCK;
        assert(blk == 3 || blk == 4);
        if (blk == 3) saw_blk3 = 1;
        if (blk == 4) saw_blk4 = 1;
        if (!seen_line[line]) { seen_line[line] = 1; nline++; }
    }
    assert(saw_blk3 && saw_blk4);       /* both blocks in the window must occur */
    /* 100k uniform draws over 32768 lines: the expected number of distinct
     * lines is 32768*(1 - e^-3.05) ~= 31.2k, and the spread around that is
     * tens, not thousands.  10000 is far below the honest value yet far above
     * anything a degenerate rule can reach -- a constant gives 1, and even a
     * `rnd & 0x1fff`-style truncation caps at 8192. */
    assert(nline > 10000);
    for (int i = 0; i < 100000; i++) {
        long long idx = hi_window_pick_behind(1, 4, hi_mix64(&s));
        assert((uint64_t)idx / HI_LINES_PER_BLOCK == 0);  /* clamp: only block 0 */
    }
    /* ---- inwin: [cur, cur+w_in-1], clamped at the extent end ------------ */
    /* Empty windows. w_in==0 is the same trap wb==0 is: a modulo-by-zero if
     * the guard is missing, and a `none` cell wearing an `inwin` label if the
     * guard silently returns something in range instead of -1. */
    assert(hi_window_pick_inwin(3, 0, 100, 12345) == -1);
    /* The victim walked off the end of the extent: nothing left to be inside. */
    assert(hi_window_pick_inwin(100, 4, 100, 12345) == -1);
    assert(hi_window_pick_inwin(101, 4, 100, 12345) == -1);
    /* Membership: cur=5, w_in=2 draws ONLY from blocks 5 and 6, and both
     * occur.  Note this is FORWARD of cur, where behind is strictly backward
     * -- swapping the two windows is the mistake that would make inwin_* a
     * second copy of behind_* with no visible symptom. */
    static unsigned char seen_line2[HI_LINES_PER_BLOCK];
    unsigned nline2 = 0;
    int saw5 = 0, saw6 = 0;
    for (int i = 0; i < 100000; i++) {
        long long idx = hi_window_pick_inwin(5, 2, 100, hi_mix64(&s));
        assert(idx >= 0);
        uint64_t blk  = (uint64_t)idx / HI_LINES_PER_BLOCK;
        uint64_t line = (uint64_t)idx % HI_LINES_PER_BLOCK;
        assert(blk == 5 || blk == 6);
        if (blk == 5) saw5 = 1;
        if (blk == 6) saw6 = 1;
        if (!seen_line2[line]) { seen_line2[line] = 1; nline2++; }
    }
    assert(saw5 && saw6);
    assert(nline2 > 10000);            /* same rationale as the behind case */
    /* End-of-extent clamp: cur is the LAST block and w_in reaches past it, so
     * every draw must stay in that block.  Without the clamp the picker would
     * hand back an index past the extent and the worker would store off the
     * end of the arena. */
    for (int i = 0; i < 100000; i++) {
        long long idx = hi_window_pick_inwin(99, 4, 100, hi_mix64(&s));
        assert(idx >= 0);
        assert((uint64_t)idx / HI_LINES_PER_BLOCK == 99);
    }
    /* w_in==1 is the default and must be the single block the victim is in,
     * never the next one. */
    for (int i = 0; i < 10000; i++) {
        long long idx = hi_window_pick_inwin(7, 1, 100, hi_mix64(&s));
        assert((uint64_t)idx / HI_LINES_PER_BLOCK == 7);
    }
    /* ahead admission: strictly ahead by >=1, at most wa ahead */
    assert(hi_ahead_admit(3, 3, 4) == -1);
    assert(hi_ahead_admit(3, 2, 4) == -1);
    assert(hi_ahead_admit(3, 4, 4) == 0);
    assert(hi_ahead_admit(3, 7, 4) == 0);
    assert(hi_ahead_admit(3, 8, 4) == 1);
    printf("hi_window_test: ALL PASS\n");
    return 0;
}
