/**
 * File: tests/unit/hbl_fam_test.c
 * Author: Peichen Guo
 * Description:
 *   The rsf_bwlat pressure pool's cursor (src/experiments/host_bw_lat/hbl_fam.h,
 *   ds 2026-09-05 s3.3): the split covers the flat index space exactly once,
 *   and the Gray stepper visits every family member of every window and then
 *   wraps to its own start.  Two windows of a 3-dimensional family, four
 *   workers, chunk = 1 line.  NO ROOT, NO HARDWARE.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "../../src/experiments/host_bw_lat/hbl_fam.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

int main(void)
{
    enum { M = 3, NW = 2, F = 1 << M, T = NW * F };
    hbl_fwin_t fw[NW];
    char *bufs[NW];
    memset(fw, 0, sizeof fw);
    for (int w = 0; w < NW; w++) {
        bufs[w] = calloc(0x1000, 1);
        fw[w].pa = 0x10000ULL * (uint64_t)(w + 1);
        fw[w].va = bufs[w];
        fw[w].fam.base = fw[w].pa + 0x40;         /* member 0 is not the window base */
        fw[w].fam.basis[0] = 0x80;
        fw[w].fam.basis[1] = 0x200;
        fw[w].fam.basis[2] = 0x800;
        fw[w].fam.m = fw[w].fam.m_full = M;
    }

    /* (a) the split: 4 workers over 16 lines, 4 each, disjoint, in order */
    hbl_fam_cursor_t cs[4];
    uint64_t per = hbl_fam_split(cs, 4, 4, fw, NW, M, 1);
    CHECK(per == 4, "per = %llu", (unsigned long long)per);
    for (int i = 0; i < 4; i++) {
        CHECK(cs[i].i_start == (uint64_t)(4 * i) && cs[i].i_count == 4,
              "worker %d range [%llu,+%llu)", i,
              (unsigned long long)cs[i].i_start, (unsigned long long)cs[i].i_count);
    }
    /* (a2) rounding to chunks: 3 workers over 16 lines, chunk 4 */
    hbl_fam_cursor_t c3[3];
    hbl_fam_split(c3, 3, 3, fw, NW, M, 4);
    uint64_t covered = 0;
    for (int i = 0; i < 3; i++) {
        CHECK(c3[i].i_start % 4 == 0 && c3[i].i_count % 4 == 0 && c3[i].i_count >= 4,
              "chunk rounding worker %d", i);
        covered += c3[i].i_count;
    }
    CHECK(covered == T, "3 chunked workers cover %llu of %d", (unsigned long long)covered, T);

    /* (b) the stepper: every worker's 4 steps land on plat_walk_addr's members */
    int seen[T];
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < 4; k++) {
            uint64_t idx = cs[i].idx;
            char *va = hbl_fam_next(&cs[i]);
            int w = (int)(idx >> M);
            uint64_t want = plat_walk_addr(&fw[w].fam, (uint32_t)(idx & (F - 1)), 1);
            CHECK(va == fw[w].va + (want - fw[w].pa),
                  "worker %d step %d: va off by %ld", i, k,
                  (long)(va - (fw[w].va + (want - fw[w].pa))));
            CHECK(idx < T && !seen[idx], "index %llu revisited", (unsigned long long)idx);
            if (idx < T) seen[idx] = 1;
        }
        /* the 5th step wrapped to the worker's own start */
        CHECK(cs[i].idx == cs[i].i_start, "worker %d did not wrap to its start", i);
    }
    int total = 0;
    for (int i = 0; i < T; i++) total += seen[i];
    CHECK(total == T, "%d of %d members visited", total, T);

    /* (c) one worker, whole pool, crosses the window edge and wraps */
    hbl_fam_cursor_t one;
    hbl_fam_split(&one, 1, 1, fw, NW, M, 1);
    for (int k = 0; k < T; k++) {
        uint64_t idx = one.idx;
        int w = (int)(idx >> M);
        uint64_t want = plat_walk_addr(&fw[w].fam, (uint32_t)(idx & (F - 1)), 1);
        CHECK(one.pa_cur == want, "single worker step %d pa %#llx want %#llx", k,
              (unsigned long long)one.pa_cur, (unsigned long long)want);
        (void)hbl_fam_next(&one);
    }
    CHECK(one.idx == 0, "single worker did not wrap");

    for (int w = 0; w < NW; w++) free(bufs[w]);
    printf("hbl_fam_test: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
