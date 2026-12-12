/**
 * File: tests/unit/hi_redirty_test.c
 * Author: Peichen Guo
 * Description:
 *   The holder pool's `redirty` mode (hi_interf.h cfg.redirty), ds
 *   2026-08-21-ldir-bwlat §3.2.  Laptop mode: malloc'd extent, pin_freq=0, a
 *   fake cursor the test moves by hand.
 *
 *   Pins, in order:
 *     1. First pass is the `once` pass: every line of blocks [1, Wa] is
 *        written exactly as before (covered == Wa x 32768, done_block == Wa,
 *        overruns == 0), and offset 0 is never stored to.
 *     2. While the probe does not move, the sweeper keeps RE-WRITING the lead
 *        window: iters grows between two snapshots, and grows past covered.
 *     3. When the probe enters block c (cur = c), the sweeper stops touching
 *        block c AT ONCE: its dead bytes, cleared by the test, stay clear.
 *     4. Blocks beyond cur+Wa are never touched (the footprint cap survives
 *        the loop), and with redirty = 0 nothing is ever re-written.
 */
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../src/experiments/home_interference/hi_interf.h"
#include "../../src/experiments/home_interference/hi_chain.h"

enum { NB = 8, NT = 3, WA = 2 };
#define SENTINEL 0xDEADBEEFCAFEull

static uint64_t dead_bytes_set(const char *ext, uint64_t block)
{
    uint64_t n = 0;
    const char *b = ext + block * HI_BLOCK_BYTES;
    for (uint64_t l = 0; l < HI_LINES_PER_BLOCK; l++)
        n += (b[l * HI_LINE + HI_STORE_OFF] != 0);
    return n;
}

static void clear_dead_bytes(char *ext, uint64_t block)
{
    char *b = ext + block * HI_BLOCK_BYTES;
    for (uint64_t l = 0; l < HI_LINES_PER_BLOCK; l++)
        b[l * HI_LINE + HI_STORE_OFF] = 0;
}

static void reset_extent(char *ext, size_t bytes)
{
    memset(ext, 0, bytes);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        *(uint64_t *)(ext + off) = SENTINEL;     /* stands in for the chain ptr */
}

int main(void)
{
    hi_flush_init();
    size_t bytes = (size_t)NB * HI_BLOCK_BYTES;
    char *ext = aligned_alloc(HI_LINE, bytes);
    assert(ext);
    reset_extent(ext, bytes);

    _Atomic uint64_t cur = 0;
    int cpus[NT] = { 0, 1, 2 };
    hi_interf_cfg_t cfg = {
        .group = HI_G_AHEAD_WR, .nthreads = NT, .cpus = cpus,
        .extent_base = ext, .extent_blocks = NB, .wa_blocks = WA,
        .cur_block = &cur, .pin_freq = 0, .sweep_all = 1, .redirty = 1,
    };
    hi_interf_pool_t p;
    hi_interf_counts_t c0, c1;
    assert(hi_interf_start(&p, &cfg) == 0);
    hi_interf_release(&p, -2.0);
    usleep(150000);
    hi_interf_snap(&p, &c0);

    /* 1. the first pass is unchanged */
    assert(c0.overruns == 0);
    assert(c0.done_block == WA);
    assert(c0.covered_lines == (uint64_t)WA * HI_LINES_PER_BLOCK);
    assert(dead_bytes_set(ext, 1) == HI_LINES_PER_BLOCK);
    assert(dead_bytes_set(ext, 2) == HI_LINES_PER_BLOCK);
    assert(dead_bytes_set(ext, 3) == 0);              /* beyond cur+Wa */
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL);  /* offset 0 untouched */

    /* 2. the loop keeps re-writing the window */
    usleep(100000);
    hi_interf_snap(&p, &c1);
    assert(c1.iters > c0.iters);
    assert(c1.iters > c1.covered_lines);
    assert(c1.covered_lines == c0.covered_lines);      /* first pass only */
    assert(c1.done_block == WA);

    /* 3. the probe enters block 1: the sweeper must stop on block 1 at once
     * (it tests cur every 64 lines, so allow 20 ms for the in-flight stripe
     * to drain), then block 3 is admitted and written. */
    atomic_store(&cur, 1);
    usleep(20000);
    clear_dead_bytes(ext, 1);
    usleep(100000);
    assert(dead_bytes_set(ext, 1) == 0);               /* nobody came back */
    assert(dead_bytes_set(ext, 3) == HI_LINES_PER_BLOCK);
    assert(dead_bytes_set(ext, 4) == 0);               /* cur+Wa = 3 */
    hi_interf_snap(&p, &c1);
    assert(c1.done_block == 3);
    assert(c1.covered_lines == 3 * HI_LINES_PER_BLOCK);
    assert(c1.overruns == 0);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        assert(*(uint64_t *)(ext + off) == SENTINEL);

    assert(hi_interf_park(&p) == 0);
    hi_interf_stop(&p);

    /* 4. redirty = 0 never re-writes: with the probe parked at cur=0 the
     * sweeper finishes blocks 1..2, then waits; iters stays put. */
    reset_extent(ext, bytes);
    atomic_store(&cur, 0);
    cfg.redirty = 0;
    assert(hi_interf_start(&p, &cfg) == 0);
    hi_interf_release(&p, -2.0);
    usleep(150000);
    hi_interf_snap(&p, &c0);
    usleep(100000);
    hi_interf_snap(&p, &c1);
    assert(c0.iters == c1.iters);
    assert(c1.iters == c1.covered_lines);
    assert(hi_interf_park(&p) == 0);
    hi_interf_stop(&p);

    free(ext);
    printf("hi_redirty_test: ALL PASS\n");
    return 0;
}
