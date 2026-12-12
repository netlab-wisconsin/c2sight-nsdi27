/**
 * File: src/experiments/home_interference/hi_chain.c
 * Author: Peichen Guo
 * Description:
 *   hi_chain_build(): the single-pass blocked-random chase-chain builder.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md §3.
 *   Also defines hi_flush_opt / hi_flush_init() (declared in hi_chain.h,
 *   probed via hi_flush_init_ptr() in hi_flush.h -- hi_chain.h itself does
 *   not include hi_flush.h, so this file includes both).
 */
#include <stdlib.h>
#include "hi_chain.h"
#include "hi_flush.h"

int hi_flush_opt;
void hi_flush_init(void) { hi_flush_init_ptr(&hi_flush_opt); }

uint64_t *hi_chain_build(void *base, size_t bytes, uint64_t seed)
{
    size_t nblocks = bytes / HI_BLOCK_BYTES;
    size_t L = HI_LINES_PER_BLOCK;
    uint32_t *perm = malloc(L * sizeof *perm);
    uint64_t s = seed ? seed : 1, first = 0, prev = 0;

    for (size_t b = 0; b < nblocks; b++) {
        char *blk = (char *)base + b * HI_BLOCK_BYTES;
        for (size_t i = 0; i < L; i++) perm[i] = (uint32_t)i;
        for (size_t i = L - 1; i > 0; i--) {         /* Fisher-Yates */
            size_t j = hi_mix64(&s) % (i + 1);
            uint32_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
        }
        for (size_t i = 0; i < L; i++) {
            uint64_t line = (uint64_t)(blk + (uint64_t)perm[i] * HI_LINE);
            if (!first) first = line;
            else        *(uint64_t *)prev = line;
            prev = line;
        }
    }
    *(uint64_t *)prev = 0;
    free(perm);
    return (uint64_t *)first;
}

uint64_t *hi_chain_build_list(volatile uint64_t *const *lines, uint64_t n,
                              uint64_t block, uint64_t seed)
{
    if (!lines || !n || !block || n % block) return NULL;

    uint32_t *perm = malloc((size_t)block * sizeof *perm);
    if (!perm) return NULL;

    uint64_t s = seed ? seed : 1, first = 0, prev = 0;
    for (uint64_t b = 0; b < n / block; b++) {
        for (uint64_t i = 0; i < block; i++) perm[i] = (uint32_t)i;
        for (uint64_t i = block - 1; i > 0; i--) {        /* Fisher-Yates */
            uint64_t j = hi_mix64(&s) % (i + 1);
            uint32_t t = perm[i]; perm[i] = perm[j]; perm[j] = t;
        }
        for (uint64_t i = 0; i < block; i++) {
            uint64_t line = (uint64_t)(uintptr_t)lines[b * block + perm[i]];
            if (!first) first = line;
            else        *(uint64_t *)(uintptr_t)prev = line;
            prev = line;
        }
    }
    /* WRAP, not terminate: the ring has no end (see the header). */
    *(uint64_t *)(uintptr_t)prev = first;
    free(perm);
    return (uint64_t *)(uintptr_t)first;
}
