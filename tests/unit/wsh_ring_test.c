/* wsh_ring_test -- the ring is ONE cycle over EVERY line, across chunk
 * boundaries, deterministic in the seed, and touches only offset 0.
 * Design spec: doc/specs/2026-09-03-ws-hierarchy-ds.zh.md §5 (G_RING). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/ws_hierarchy/wsh_ring.h"

static void fill(plat_buf_t *b, plat_chunk_t *ch, size_t nch, const size_t *bytes)
{
    memset(b, 0, sizeof(*b));
    for (size_t c = 0; c < nch; c++) {
        ch[c].virt  = aligned_alloc(WSH_LINE, bytes[c]);
        ch[c].bytes = bytes[c];
        ch[c].phys  = 0x1000 * (c + 1);
        memset(ch[c].virt, 0xAB, bytes[c]);
        b->bytes += bytes[c];
    }
    b->chunks = ch;
    b->nchunks = nch;
}

static void check_cycle(const plat_buf_t *b, uint64_t n)
{
    unsigned char *seen = calloc((size_t)n, 1);
    void *start = wsh_ring_line_va(b, 0);
    void *cur = start;
    uint64_t visited = 0;
    do {
        /* locate cur as a global line index */
        uint64_t idx = UINT64_MAX, k = 0;
        for (size_t c = 0; c < b->nchunks && idx == UINT64_MAX; c++) {
            char *base = b->chunks[c].virt;
            if ((char *)cur >= base && (char *)cur < base + b->chunks[c].bytes) {
                assert(((char *)cur - base) % WSH_LINE == 0);
                idx = k + (uint64_t)((char *)cur - base) / WSH_LINE;
            }
            k += b->chunks[c].bytes / WSH_LINE;
        }
        assert(idx != UINT64_MAX);
        assert(!seen[idx]);                 /* no line twice before closing */
        seen[idx] = 1;
        assert(*(void **)cur != cur);       /* never a fixed point         */
        for (size_t o = 8; o < WSH_LINE; o++)   /* only offset 0 written   */
            assert(((unsigned char *)cur)[o] == 0xAB);
        cur = *(void **)cur;
        visited++;
    } while (cur != start);
    assert(visited == n);                   /* ONE cycle of length n       */
    free(seen);
}

int main(void)
{
    /* three chunks of different sizes, including one that is not a
     * multiple of 4 KiB, so the global line numbering crosses boundaries */
    const size_t bytes[3] = { 4096, 64 * 37, 8192 };
    plat_chunk_t ch[3];
    plat_buf_t b;
    fill(&b, ch, 3, bytes);
    uint64_t n = wsh_ring_lines(&b);
    assert(n == 64 + 37 + 128);
    assert(wsh_ring_line_va(&b, 0) == ch[0].virt);
    assert(wsh_ring_line_va(&b, 64) == ch[1].virt);
    assert(wsh_ring_line_va(&b, 64 + 37) == ch[2].virt);
    assert(wsh_ring_line_va(&b, n) == NULL);

    assert(wsh_ring_build(&b, 7) == n);
    check_cycle(&b, n);

    /* determinism: same seed -> same successor of line 0; a different seed
     * (almost surely) a different one */
    void *succ7 = *(void **)wsh_ring_line_va(&b, 0);
    assert(wsh_ring_build(&b, 7) == n);
    assert(*(void **)wsh_ring_line_va(&b, 0) == succ7);
    assert(wsh_ring_build(&b, 8) == n);
    check_cycle(&b, n);
    assert(*(void **)wsh_ring_line_va(&b, 0) != succ7);

    /* the degenerate sizes: 2 lines must point at each other, 1 line is
     * refused by the chase's own caller (a ring of one is a fixed point) */
    const size_t two[1] = { 128 };
    plat_chunk_t c2[1]; plat_buf_t b2;
    fill(&b2, c2, 1, two);
    assert(wsh_ring_build(&b2, 1) == 2);
    assert(*(void **)wsh_ring_line_va(&b2, 0) == wsh_ring_line_va(&b2, 1));
    assert(*(void **)wsh_ring_line_va(&b2, 1) == wsh_ring_line_va(&b2, 0));

    for (int c = 0; c < 3; c++) free(ch[c].virt);
    free(c2[0].virt);
    printf("wsh_ring_test: ALL PASS (%llu lines, 3 chunks)\n",
           (unsigned long long)n);
    return 0;
}
