/**
 * File: tests/unit/hi_cover_test.c
 * Author: Peichen Guo
 * Description:
 *   The press_cover ring bitmap (hi_cover.h), ds 2026-08-21-ldir-bwlat §5 as
 *   amended by the plan's D5 (Wa+1 slots).  Pure functions, no threads, no
 *   root.  Pins: (1) the slot ring has Wa+1 slots and wraps; (2) retire()
 *   counts the UNION over threads, not the sum; (3) retire() clears the slot
 *   it counted and nothing else; (4) the two fractions are bounded in [0, 1]
 *   and are 0 with no retired block.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/home_interference/hi_chain.h"
#include "../../src/experiments/home_interference/hi_cover.h"

int main(void)
{
    const uint64_t wa = 2;
    /* Wa+1 slots: block 1 and block 4 share slot 1; block 3 takes slot 0. */
    assert(hi_cover_slot(1, wa) == 1);
    assert(hi_cover_slot(3, wa) == 0);
    assert(hi_cover_slot(4, wa) == 1);
    assert(hi_cover_words(wa) == 3 * HI_COVER_WORDS_PER_BLOCK);

    size_t words = hi_cover_words(wa);
    uint64_t *a = calloc(words, sizeof(uint64_t));
    uint64_t *b = calloc(words, sizeof(uint64_t));
    assert(a && b);
    uint64_t *bms[2] = { a, b };

    /* Overlapping touches: a sets lines {0, 1, 100}, b sets {1, 100, 32767}
     * in slot 2 -> union is 4 lines, not 6. */
    hi_cover_set(a, 2, 0);  hi_cover_set(a, 2, 1);   hi_cover_set(a, 2, 100);
    hi_cover_set(b, 2, 1);  hi_cover_set(b, 2, 100); hi_cover_set(b, 2, 32767);
    /* and one line in ANOTHER slot, which retire(slot 2) must neither count
     * nor clear */
    hi_cover_set(a, 0, 7);

    assert(hi_cover_retire(bms, 2, 2) == 4);
    /* slot 2 is now empty in both maps ... */
    assert(hi_cover_retire(bms, 2, 2) == 0);
    /* ... and slot 0 still holds its one bit */
    assert(hi_cover_retire(bms, 2, 0) == 1);

    /* A full slot counts every line once. */
    for (uint64_t l = 0; l < HI_LINES_PER_BLOCK; l++) hi_cover_set(b, 1, l);
    assert(hi_cover_retire(bms, 2, 1) == HI_LINES_PER_BLOCK);

    /* Fractions. */
    assert(hi_cover_frac(0, 0) == 0.0);
    assert(hi_cover_frac(HI_LINES_PER_BLOCK, 1) == 1.0);
    assert(fabs(hi_cover_frac(HI_LINES_PER_BLOCK, 2) - 0.5) < 1e-12);
    assert(hi_cover_frac(10 * HI_LINES_PER_BLOCK, 1) == 1.0);   /* clamped */
    assert(hi_cover_analytic(0, 0) == 0.0);
    assert(hi_cover_analytic(0, 100) == 0.0);
    assert(fabs(hi_cover_analytic(100, 100) - (1.0 - exp(-1.0))) < 1e-12);
    assert(hi_cover_analytic(1000000, 1) <= 1.0);

    free(a);
    free(b);
    printf("hi_cover_test: ALL PASS\n");
    return 0;
}
