/**
 * File: src/experiments/home_interference/hi_window.c
 * Author: Peichen Guo
 * Description:
 *   hi_window_pick_behind() / hi_window_pick_inwin() / hi_ahead_admit():
 *   see hi_window.h for the
 *   contract and the clamp/guard invariants.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md §1, §4.
 */
#include "hi_chain.h"
#include "hi_window.h"

long long hi_window_pick_behind(uint64_t cur, uint64_t wb, uint64_t rnd)
{
    if (cur == 0 || wb == 0) return -1;
    uint64_t lo   = cur > wb ? cur - wb : 0;      /* window [lo, cur-1] */
    uint64_t blk  = lo + (rnd >> 32) % (cur - lo);
    uint64_t line = (rnd & 0xffffffffull) % HI_LINES_PER_BLOCK;
    return (long long)(blk * HI_LINES_PER_BLOCK + line);
}

long long hi_window_pick_inwin(uint64_t cur, uint64_t w_in, uint64_t nblocks,
                               uint64_t rnd)
{
    if (w_in == 0 || cur >= nblocks) return -1;
    uint64_t hi_b = cur + w_in;                   /* exclusive upper bound   */
    if (hi_b > nblocks) hi_b = nblocks;           /* clamp at the extent end */
    uint64_t blk  = cur + (rnd >> 32) % (hi_b - cur);
    uint64_t line = (rnd & 0xffffffffull) % HI_LINES_PER_BLOCK;
    return (long long)(blk * HI_LINES_PER_BLOCK + line);
}

int hi_ahead_admit(uint64_t cur, uint64_t c, uint64_t wa)
{
    if (c <= cur)      return -1;   /* victim reached it: overrun */
    if (c > cur + wa)  return 1;    /* cap the s0 footprint at wa blocks */
    return 0;
}
