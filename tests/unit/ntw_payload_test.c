/* Exercise the production block writer, including the untouched half-line. */
#include "src/bandwidth/bw_host.c"
#include <assert.h>

int main(void)
{
    unsigned char *p = aligned_alloc(64, BW_BLK + 128);
    assert(p);
    const __m256i v = _mm256_set1_epi8(0x5a);
    for (int bytes = 32; bytes <= 64; bytes += 32) {
        memset(p, 0xa5, BW_BLK + 128);
        bw_blk_write((char *)p + 64, v, 1, bytes);
        _mm_mfence();
        for (int i = 0; i < BW_BLK; i++)
            assert(p[64+i] == (i % 64 < bytes ? 0x5a : 0xa5));
        for (int i = 0; i < 64; i++)
            assert(p[i] == 0xa5 && p[64+BW_BLK+i] == 0xa5);
    }
    free(p);
    return 0;
}
