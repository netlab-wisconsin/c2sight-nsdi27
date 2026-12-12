/**
 * File: tests/unit/hi_pair_shared_test.c
 * Author: Peichen Guo
 * Description:
 *   hi_pair's `shared` shape (ds 2026-08-21-ldir-bwlat §3.4): the consumers
 *   draw from the PROBE's lead window [cur+1, cur+Wa] instead of a paired
 *   arena, no pair-holders run, and a retire thread counts the cover bitmap.
 *   Laptop mode: malloc'd extent, pin_freq=0, a cursor the test moves.
 *
 *   Pins:
 *     1. EVERY store lands in (cur, cur+Wa] and at +HI_STORE_OFF -- offset 0
 *        (the chase pointer) is never written.  Checked with press_op = wr,
 *        because a read leaves no trace to check.
 *     2. No holder runs: holder_lines == fills == 0; cover counts are 0 in
 *        pair mode (unrel == 0, ds §5 G4).
 *     3. The retire thread counts exactly the blocks the probe entered, and
 *        a window hammered unpaced is covered ~completely.
 *     4. Rung 0 parks; config refusals for a half-specified shared mode.
 */
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../src/experiments/home_interference/hi_pair.h"
#include "../../src/experiments/home_interference/hi_chain.h"

enum { NB = 8, NC = 2, WA = 2 };
#define CHUNK_BYTES (16ull << 10)
#define SENTINEL 0x5151515151515151ull

static uint64_t dead_bytes_set(const char *ext, uint64_t block)
{
    uint64_t n = 0;
    const char *b = ext + block * HI_BLOCK_BYTES;
    for (uint64_t l = 0; l < HI_LINES_PER_BLOCK; l++)
        n += (b[l * HI_LINE + HI_STORE_OFF] != 0);
    return n;
}

static void reset_extent(char *ext, size_t bytes)
{
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL;
}

int main(void)
{
    size_t bytes = (size_t)NB * HI_BLOCK_BYTES;
    char *ext = aligned_alloc(HI_LINE, bytes);
    assert(ext);
    reset_extent(ext, bytes);

    _Atomic uint64_t cur = 0;
    int ccpu[NC] = { 0, 1 };
    hi_pair_cfg_t cfg = {
        .npairs = NC, .consumer_cpus = ccpu, .holder_cpus = NULL,
        .arena = NULL, .buf_bytes = 0, .chunk_bytes = CHUNK_BYTES,
        .pin_freq = 0,
        .shared_extent = ext, .shared_blocks = NB, .shared_wa = WA,
        .shared_cur = &cur, .cover_cpu = 2,
    };

    /* 4b. refusals: a shared config missing any one of its four parts. */
    {
        hi_pair_pool_t bad;
        hi_pair_cfg_t b = cfg;
        b.shared_blocks = 0;          assert(hi_pair_start(&bad, &b) == -1);
        b = cfg; b.shared_wa = 0;     assert(hi_pair_start(&bad, &b) == -1);
        b = cfg; b.shared_cur = NULL; assert(hi_pair_start(&bad, &b) == -1);
        b = cfg; b.cover_cpu = -1;    assert(hi_pair_start(&bad, &b) == -1);
    }

    hi_pair_pool_t p;
    hi_pair_counts_t c;
    assert(hi_pair_start(&p, &cfg) == 0);

    /* 1. wr, unpaced, cur = 0: stores only in blocks 1..2, only at +32. */
    hi_pair_release2(&p, -1.0, 1);
    usleep(150000);
    assert(hi_pair_park(&p) == 0);
    hi_pair_snap(&p, &c);
    assert(c.consumer_lines > 0);
    assert(c.holder_lines == 0 && c.fills == 0);             /* 2. */
    assert(dead_bytes_set(ext, 0) == 0);
    assert(dead_bytes_set(ext, 1) > 0);
    assert(dead_bytes_set(ext, 2) > 0);
    for (uint64_t b = 3; b < NB; b++) assert(dead_bytes_set(ext, b) == 0);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL);
    /* nothing retired yet: the probe never moved */
    assert(c.cover_blocks == 0 && c.cover_lines == 0);

    /* 3. move the probe through blocks 1..3 while hammering: blocks 1, 2, 3
     * retire, and blocks 1-2 (hammered unpaced for 150 ms by two threads
     * over 65536 lines) are covered essentially in full. */
    reset_extent(ext, bytes);
    hi_pair_release2(&p, -1.0, 0);                           /* rd this time */
    usleep(150000);
    atomic_store(&cur, 1); usleep(30000);
    atomic_store(&cur, 2); usleep(30000);
    atomic_store(&cur, 3); usleep(30000);
    assert(hi_pair_park(&p) == 0);
    hi_pair_snap(&p, &c);
    assert(c.cover_blocks == 3);
    assert(c.cover_lines <= 3 * HI_LINES_PER_BLOCK);
    assert(c.cover_lines >= (uint64_t)(1.98 * HI_LINES_PER_BLOCK)); /* blocks 1-2 */
    /* rd wrote nothing anywhere */
    for (uint64_t b = 0; b < NB; b++) assert(dead_bytes_set(ext, b) == 0);

    /* 4a. rung 0 parks */
    hi_pair_release2(&p, 0.0, 0);
    usleep(50000);
    hi_pair_snap(&p, &c);
    assert(c.consumer_lines == 0);
    assert(hi_pair_park(&p) == 0);
    hi_pair_stop(&p);
    hi_pair_stop(&p);                                        /* idempotent */

    /* 2b. pair mode reports no cover at all, and hi_pair_release() is the
     * read form of hi_pair_release2(). */
    {
        size_t arena_bytes = (size_t)NC * 2 * (64ull << 10);
        char *arena = aligned_alloc(HI_LINE, arena_bytes);
        assert(arena);
        memset(arena, 0, arena_bytes);
        int hcpu[NC] = { 2, 3 };
        hi_pair_cfg_t pc = {
            .npairs = NC, .consumer_cpus = ccpu, .holder_cpus = hcpu,
            .arena = arena, .buf_bytes = 64ull << 10,
            .chunk_bytes = CHUNK_BYTES, .pin_freq = 0, .cover_cpu = -1,
        };
        assert(hi_pair_start(&p, &pc) == 0);
        hi_pair_release(&p, -1.0);
        usleep(100000);
        assert(hi_pair_park(&p) == 0);
        hi_pair_snap(&p, &c);
        assert(c.consumer_lines > 0 && c.holder_lines > 0);
        assert(c.cover_blocks == 0 && c.cover_lines == 0
               && c.shared_skipped == 0);
        hi_pair_stop(&p);
        free(arena);
    }

    /* 5. shared mode WITH holder_cpus: the pool spawns parked spinners on
     * them (population control, hi_pair.h) -- they must store nothing,
     * count nothing, and not stop the pool from parking. */
    {
        reset_extent(ext, bytes);
        atomic_store(&cur, 0);
        int spin[NC] = { 3, 4 };
        hi_pair_cfg_t sc = cfg;
        sc.holder_cpus = spin;
        assert(hi_pair_start(&p, &sc) == 0);
        assert(p.nthr == NC + 1 + NC);
        hi_pair_release2(&p, -1.0, 1);
        usleep(100000);
        assert(hi_pair_park(&p) == 0);
        hi_pair_snap(&p, &c);
        assert(c.consumer_lines > 0);
        assert(c.holder_lines == 0 && c.fills == 0);
        assert(dead_bytes_set(ext, 0) == 0 && dead_bytes_set(ext, 3) == 0);
        assert(dead_bytes_set(ext, 1) > 0);
        hi_pair_stop(&p);
    }

    free(ext);
    printf("hi_pair_shared_test: ALL PASS\n");
    return 0;
}
