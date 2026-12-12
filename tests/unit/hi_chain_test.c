#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/experiments/home_interference/hi_chain.h"

int main(void)
{
    size_t bytes = 4 * HI_BLOCK_BYTES;
    char *buf = aligned_alloc(HI_LINE, bytes);
    memset(buf, 0xAB, bytes);
    uint64_t *head = hi_chain_build(buf, bytes, 42);

    size_t n = bytes / HI_LINE, visited = 0, last_blk = 0;
    unsigned char *seen = calloc(n, 1);
    for (uint64_t cur = (uint64_t)head; cur; cur = *(uint64_t *)cur) {
        assert(cur >= (uint64_t)buf && cur < (uint64_t)buf + bytes);
        assert(cur % HI_LINE == 0);
        size_t idx = (cur - (uint64_t)buf) / HI_LINE;
        assert(!seen[idx]);
        seen[idx] = 1;
        size_t blk = idx / HI_LINES_PER_BLOCK;
        assert(blk >= last_blk);           /* single pass, block-monotone */
        last_blk = blk;
        visited++;
        for (size_t o = 8; o < HI_LINE; o++)         /* builder writes ONLY offset 0 */
            assert((unsigned char)buf[idx * HI_LINE + o] == 0xAB);
    }
    assert(visited == n);
    /* determinism: same seed -> same head */
    assert(hi_chain_build(buf, bytes, 42) == head);
    printf("hi_chain_test: ALL PASS (%zu lines)\n", visited);
    return 0;
}
