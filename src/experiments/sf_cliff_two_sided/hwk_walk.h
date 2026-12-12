#ifndef HWK_WALK_H
#define HWK_WALK_H

#include <immintrin.h>
#include <stdint.h>

/* The production load block, also executed by the guard-page/checksum test.
 * One phase covers line phase, phase+tpc, ...; all phases partition W.
 * Return bytes actually loaded, including a partial final block. */
__attribute__((target("avx2"), always_inline))
static inline uint64_t hwk_walk_block(const char *base, uint64_t *line,
                                      uint64_t nlines, unsigned tpc,
                                      __m256i acc[4])
{
    uint64_t bytes = 0;
    #pragma GCC unroll 8
    for (unsigned k = 0; k < 8; k++) {
        if (*line >= nlines) break;
        const __m256i *v = (const __m256i *)(base + *line * 64);
        acc[k & 3] = _mm256_add_epi64(acc[k & 3], _mm256_load_si256(v));
        acc[(k + 1) & 3] = _mm256_add_epi64(acc[(k + 1) & 3],
                                          _mm256_load_si256(v + 1));
        *line += tpc;
        bytes += 64;
    }
    return bytes;
}
#endif
