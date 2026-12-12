/**
 * File: src/experiments/ws_hierarchy/wsh_ring.c
 * Author: Peichen Guo
 * Description:
 *   Design spec: doc/specs/2026-09-03-ws-hierarchy-ds.zh.md §3.1.
 *   See wsh_ring.h. Sattolo's algorithm: start from the identity, and for
 *   i = n-1 down to 1 swap p[i] with p[j] for a uniform j in [0, i-1]. The
 *   result, read as the map i -> p[i], is one cycle of length n (never a
 *   fixed point, never two cycles), which is the property the chase needs.
 */
#include <stdlib.h>
#include <string.h>

#include "wsh_ring.h"

uint64_t wsh_ring_lines(const plat_buf_t *buf)
{
    if (!buf || !buf->chunks) return 0;
    uint64_t n = 0;
    for (size_t c = 0; c < buf->nchunks; c++)
        n += buf->chunks[c].bytes / WSH_LINE;
    return n;
}

void *wsh_ring_line_va(const plat_buf_t *buf, uint64_t k)
{
    if (!buf || !buf->chunks) return NULL;
    for (size_t c = 0; c < buf->nchunks; c++) {
        uint64_t in_chunk = buf->chunks[c].bytes / WSH_LINE;
        if (k < in_chunk)
            return (char *)buf->chunks[c].virt + k * WSH_LINE;
        k -= in_chunk;
    }
    return NULL;
}

uint64_t wsh_ring_build(const plat_buf_t *buf, uint64_t seed)
{
    const uint64_t n = wsh_ring_lines(buf);
    if (n == 0) return 0;

    /* Line index -> VA, once, so the O(nchunks) lookup is not paid n times
     * inside the shuffle. n x 8 B: 64 MiB at 512 MiB of working set. */
    void **va = malloc((size_t)n * sizeof(*va));
    uint64_t *p = malloc((size_t)n * sizeof(*p));
    if (!va || !p) { free(va); free(p); return 0; }

    {
        uint64_t k = 0;
        for (size_t c = 0; c < buf->nchunks; c++) {
            uint64_t in_chunk = buf->chunks[c].bytes / WSH_LINE;
            char *base = (char *)buf->chunks[c].virt;
            for (uint64_t i = 0; i < in_chunk; i++)
                va[k++] = base + i * WSH_LINE;
        }
    }

    for (uint64_t i = 0; i < n; i++) p[i] = i;
    uint64_t s = seed ^ 0x5DEECE66Dull;
    for (uint64_t i = n - 1; i >= 1; i--) {
        uint64_t j = wsh_mix64(&s) % i;         /* j in [0, i-1]: Sattolo   */
        uint64_t t = p[i]; p[i] = p[j]; p[j] = t;
    }

    for (uint64_t i = 0; i < n; i++)
        *(void **)va[i] = va[p[i]];

    free(p);
    free(va);
    return n;
}
