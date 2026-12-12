/**
 * File: src/experiments/home_interference/hi_press.c
 * Author: Peichen Guo
 * Description:
 *   hi_press_target_block() / hi_press_line_at() / the block bitmap: see
 *   hi_press.h for the contract and for why the `shared` sweep is a
 *   deterministic bijection rather than ds §2.3's named random picker.
 *   Design spec: doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §2.3, §4.
 */
#include <string.h>

#include "hi_press.h"

long long hi_press_target_block(uint64_t cur, uint64_t wa, uint64_t nblocks)
{
    uint64_t c;
    if (wa == 0) return -1;          /* would aim at the block the probe is in */
    c = cur + wa;
    if (c >= nblocks) return -1;     /* the lead ran off the end of the extent */
    return (long long)c;
}

uint64_t hi_press_line_at(uint64_t k, int tid, int nthreads)
{
    uint64_t g;
    if (nthreads < 1) nthreads = 1;
    g = k * (uint64_t)nthreads + (uint64_t)tid;
    /* & (HI_LINES_PER_BLOCK - 1) rather than %, and it is only correct
     * because HI_LINES_PER_BLOCK is a power of two -- which is also what
     * makes the odd stride invertible and this map a bijection. */
    return (g * HI_PRESS_STRIDE) & (HI_LINES_PER_BLOCK - 1);
}

uint64_t hi_press_lines_for(int tid, int nthreads)
{
    uint64_t n, base;
    if (nthreads < 1) nthreads = 1;
    n    = HI_LINES_PER_BLOCK;
    base = n / (uint64_t)nthreads;
    return base + ((uint64_t)tid < n % (uint64_t)nthreads ? 1u : 0u);
}

int hi_press_bm_set(uint64_t *bm, uint64_t line)
{
    uint64_t w = (line & (HI_LINES_PER_BLOCK - 1)) >> 6;
    uint64_t b = 1ull << (line & 63);
    int      dup = (bm[w] & b) != 0;
    bm[w] |= b;
    return dup;
}

uint64_t hi_press_bm_count(const uint64_t *bm)
{
    uint64_t i, n = 0;
    for (i = 0; i < HI_PRESS_BM_WORDS; i++) n += (uint64_t)__builtin_popcountll(bm[i]);
    return n;
}

void hi_press_bm_or(uint64_t *dst, const uint64_t *src)
{
    uint64_t i;
    for (i = 0; i < HI_PRESS_BM_WORDS; i++) dst[i] |= src[i];
}

void hi_press_bm_clear(uint64_t *bm)
{
    memset(bm, 0, HI_PRESS_BM_WORDS * sizeof(uint64_t));
}
