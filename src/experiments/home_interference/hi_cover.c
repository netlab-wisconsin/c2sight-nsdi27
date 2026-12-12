/**
 * File: src/experiments/home_interference/hi_cover.c
 * Author: Peichen Guo
 * Description:
 *   hi_cover_retire() / hi_cover_frac() / hi_cover_analytic(): see
 *   hi_cover.h.  Design spec: doc/specs/2026-08-21-ldir-bwlat-ds.zh.md §5.
 */
#include <math.h>

#include "hi_cover.h"

uint64_t hi_cover_retire(uint64_t *const *bms, int n, uint64_t slot)
{
    uint64_t pop  = 0;
    size_t   base = (size_t)slot * HI_COVER_WORDS_PER_BLOCK;
    for (size_t w = 0; w < HI_COVER_WORDS_PER_BLOCK; w++) {
        uint64_t u = 0;
        for (int t = 0; t < n; t++) {
            u |= bms[t][base + w];
            bms[t][base + w] = 0;
        }
        pop += (uint64_t)__builtin_popcountll(u);
    }
    return pop;
}

double hi_cover_frac(uint64_t lines, uint64_t blocks)
{
    if (blocks == 0) return 0.0;
    double f = (double)lines / ((double)blocks * (double)HI_LINES_PER_BLOCK);
    if (f < 0.0) f = 0.0;
    if (f > 1.0) f = 1.0;
    return f;
}

double hi_cover_analytic(uint64_t touches, uint64_t lines)
{
    if (lines == 0) return 0.0;
    return 1.0 - exp(-(double)touches / (double)lines);
}
