/**
 * File: src/experiments/home_interference/hi_cover.h
 * Author: Peichen Guo
 * Description:
 *   The press_cover RING BITMAP for the ldir_bw_lat `shared` pressure mode.
 *   Design spec: doc/specs/2026-08-21-ldir-bwlat-ds.zh.md §5 ("press_cover
 *   怎么测"), amended by the plan's D5
 *   (doc/specs/done/2026-08-21-ldir-bwlat-plan.zh.md).
 *
 *   Each pressure thread owns one bitmap and sets a bit per line it touches;
 *   when the probe ENTERS block c, a retire thread ORs every thread's slot
 *   for c, popcounts the union (= distinct lines touched while c was in the
 *   lead window), adds it to cover_lines and clears the slot.
 *
 *   WHY Wa+1 SLOTS AND NOT Wa.  The lead window is [cur+1, cur+Wa].  With
 *   Wa slots, block c+Wa would reuse block c's slot the instant the probe
 *   enters c -- the exact moment c has to be counted -- so the counter and
 *   the consumers would race on one slot.  One spare slot means block c's
 *   slot is next reused by c+Wa+1, which enters the window one block later
 *   (2.2 ms on the host probe), and the count has that long to finish.
 *
 *   NOT SHARED BETWEEN THREADS (ds §5): a single bitmap would false-share
 *   on the very lines the experiment measures.  Per thread it is
 *   (Wa+1) x 4 KiB = 12 KiB at Wa=2 -- L1-resident.
 *
 *   The set is a plain |= (private line, no atomics).  The only writer that
 *   can collide with it is the retire thread's clear, and only on a
 *   straggler pick made with a stale cursor; the worst case is one 64-bit
 *   word of stale bits (<= 64 / 32768 = 0.2 % of one block), documented as
 *   a bound, not hidden.
 */
#ifndef HI_COVER_H
#define HI_COVER_H
#include <stddef.h>
#include <stdint.h>

#include "hi_chain.h"              /* HI_LINES_PER_BLOCK */

#define HI_COVER_WORDS_PER_BLOCK (HI_LINES_PER_BLOCK / 64ull)   /* 512 */

/* Slot index of @block in a ring of wa+1 slots. */
static inline uint64_t hi_cover_slot(uint64_t block, uint64_t wa)
{
    return block % (wa + 1);
}

/* Words one thread's bitmap needs for a ring of wa+1 slots. */
static inline size_t hi_cover_words(uint64_t wa)
{
    return (size_t)(wa + 1) * HI_COVER_WORDS_PER_BLOCK;
}

/* Mark @line_in_block (0..32767) of @slot as touched. */
static inline void hi_cover_set(uint64_t *bm, uint64_t slot,
                                uint64_t line_in_block)
{
    bm[slot * HI_COVER_WORDS_PER_BLOCK + (line_in_block >> 6)]
        |= 1ull << (line_in_block & 63);
}

/* OR slot @slot across the @n bitmaps, return the popcount of the union,
 * and clear that slot in every bitmap.  Other slots are untouched. */
uint64_t hi_cover_retire(uint64_t *const *bms, int n, uint64_t slot);

/* lines / (blocks x 32768), clamped to [0, 1]; 0 when blocks == 0. */
double hi_cover_frac(uint64_t lines, uint64_t blocks);

/* The random-with-replacement expectation 1 - exp(-touches / lines); 0 when
 * lines == 0.  ds §5's cross-check against the bitmap. */
double hi_cover_analytic(uint64_t touches, uint64_t lines);

#endif
