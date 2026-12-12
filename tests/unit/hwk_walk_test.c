#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include "src/experiments/sf_cliff_two_sided/hwk_walk.h"

__attribute__((target("avx2")))
static int exercise(char *base, uint64_t bytes, unsigned tpc)
{
    uint64_t expected = 0, actual = 0, loaded = 0;
    uint64_t *words = (uint64_t *)base;
    for (uint64_t i = 0; i < bytes / 8; i++) {
        words[i] = (i + 1) * UINT64_C(0x9e3779b97f4a7c15);
        expected += words[i];
    }
    for (unsigned phase = 0; phase < tpc; phase++) {
        __m256i acc[4] = {0};
        uint64_t line = phase;
        while (line < bytes / 64)
            loaded += hwk_walk_block(base, &line, bytes / 64, tpc, acc);
        for (unsigned a = 0; a < 4; a++) {
            uint64_t lanes[4];
            _mm256_storeu_si256((__m256i *)lanes, acc[a]);
            for (unsigned k = 0; k < 4; k++) actual += lanes[k];
        }
    }
    if (loaded != bytes || actual != expected) {
        fprintf(stderr, "W=%lu tpc=%u bytes=%lu expected=%lu checksum=%lu/%lu\n",
                bytes, tpc, loaded, bytes, actual, expected);
        return 1;
    }
    return 0;
}

int main(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *p = mmap(NULL, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + page, page, PROT_READ | PROT_WRITE))
        return 2;
    /* Every line count tests a different unroll/SMT tail; both ends touch
     * a real guard page in turn, so a prefix overrun fails in real loads. */
    for (unsigned tpc = 1; tpc <= 2; tpc++)
        for (size_t bytes = 64; bytes <= page; bytes += 64)
            if (exercise(p + page, bytes, tpc) ||
                exercise(p + 2 * page - bytes, bytes, tpc)) return 1;
    munmap(p, 3 * page);
    puts("hwk_walk: guarded full-prefix loads and byte counts PASS (256 cases)");
    return 0;
}
