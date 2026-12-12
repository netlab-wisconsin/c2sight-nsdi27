/**
 * File: tests/unit/hi_holder_list_test.c
 * Author: Peichen Guo
 * Description:
 *   The holder pool's LIST MODE (hi_interf.h cfg.list), ds
 *   2026-08-21-ldir-sf-busy §3.2, §3.3.  Laptop mode: a malloc'd arena, a
 *   scattered line list, pin_freq=0, and a cursor the test moves by hand.
 *
 *   WHAT LIST MODE CHANGES, AND WHY EACH HALF NEEDS PINNING.
 *
 *   1. THE ADDRESS SOURCE.  A block is @list_block ENTRIES of the ring, not
 *      2 MiB of address space.  The lines are deliberately scattered here --
 *      entry i is nowhere near entry i+1 -- so a sweeper that quietly kept
 *      using `extent_base + c * 2 MiB` would write a completely different set
 *      of lines while every counter still looked right.
 *   2. THE SWEEP NEVER ENDS.  The ring wraps, so block c addresses entries
 *      `(c mod nblocks) * list_block`.  The probe laps the ring many times in
 *      one window and each lap needs the lines written AGAIN, because a line
 *      the probe already read is still valid in its own L1 and a re-visit
 *      would be a self-hit rather than the forward this row measures.  So the
 *      test drives the cursor PAST the end of the ring and checks the sweeper
 *      follows it round instead of stopping at the last block -- which is
 *      what the old `c < extent_blocks` bound would have done, silently, with
 *      G2 (holder late) as the only symptom.
 *
 *   Offset 0 stays untouched throughout: it is the chase pointer.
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

enum { NB = 4, BLOCK = 64, N = NB * BLOCK, NT = 3, WA = 2 };
#define SENTINEL 0xDEADBEEFCAFEull

static char               *g_arena;
static volatile uint64_t  *g_lines[N];

/* Entry i of the ring is line (i * 37 + 11) mod N of the arena: a fixed,
 * scattered mapping, so list order and address order disagree everywhere. */
static void build_scattered(void)
{
    for (int i = 0; i < N; i++)
        g_lines[i] = (volatile uint64_t *)(g_arena
                        + (size_t)((i * 37 + 11) % N) * HI_LINE);
}

static void reset_ring(void)
{
    memset(g_arena, 0, (size_t)N * HI_LINE);
    for (int i = 0; i < N; i++)
        *(uint64_t *)(uintptr_t)g_lines[i] = SENTINEL;   /* the chain pointer */
}

/* How many lines of ring BLOCK @b carry the holder's store. */
static int block_written(uint64_t b)
{
    int n = 0;
    for (int l = 0; l < BLOCK; l++) {
        const char *p = (const char *)g_lines[b * BLOCK + l];
        n += (p[HI_STORE_OFF] != 0);
    }
    return n;
}

static void clear_block(uint64_t b)
{
    for (int l = 0; l < BLOCK; l++) {
        char *p = (char *)(uintptr_t)g_lines[b * BLOCK + l];
        p[HI_STORE_OFF] = 0;
    }
}

static void check_chain_intact(const char *where)
{
    for (int i = 0; i < N; i++)
        if (*(uint64_t *)(uintptr_t)g_lines[i] != SENTINEL) {
            fprintf(stderr, "FAIL %s: offset 0 of entry %d was written\n",
                    where, i);
            exit(1);
        }
}

int main(void)
{
    hi_flush_init();
    g_arena = aligned_alloc(HI_LINE, (size_t)N * HI_LINE);
    assert(g_arena);
    build_scattered();
    reset_ring();

    _Atomic uint64_t cur = 0;
    int cpus[NT] = { 0, 1, 2 };
    hi_interf_cfg_t cfg = {
        .group = HI_G_AHEAD_WR, .nthreads = NT, .cpus = cpus,
        .wa_blocks = WA, .cur_block = &cur, .pin_freq = 0, .sweep_all = 1,
        .list = g_lines, .list_lines = N, .list_block = BLOCK,
    };
    hi_interf_pool_t p;
    hi_interf_counts_t c0, c1;
    assert(hi_interf_start(&p, &cfg) == 0);
    hi_interf_release(&p, -2.0);
    usleep(150000);
    hi_interf_snap(&p, &c0);

    /* 1. The first pass fills the lead window [1, Wa] through the LIST. */
    assert(c0.overruns == 0);
    assert(c0.done_block == WA);
    assert(c0.covered_lines == (uint64_t)WA * BLOCK);
    assert(block_written(1) == BLOCK);
    assert(block_written(2) == BLOCK);
    assert(block_written(3) == 0);                 /* beyond cur + Wa */
    assert(block_written(0) == 0);                 /* the sweep starts at 1 */
    check_chain_intact("first pass");

    /* 2. Walk the probe forward one block at a time, PAST the end of the
     * ring.  Block NB is entry range 0..BLOCK-1 again, block NB+1 is the same
     * entries as block 1, and so on: the sweeper must follow, which is what
     * the old `c < extent_blocks` bound could not do. */
    for (uint64_t step = 1; step <= NB + 2; step++) {
        atomic_store(&cur, step);
        usleep(60000);
        uint64_t target = step + WA;               /* the block just admitted */
        assert(block_written(target % NB) > 0);
        hi_interf_snap(&p, &c1);
        assert(c1.done_block >= target);
        assert(c1.overruns == 0);
    }
    check_chain_intact("after the wrap");

    /* 3. THE MODULO IS THE ONLY PLACE THE WRAP HAPPENS.  Counters stay
     * monotone across it -- done_block keeps counting past NB, so the probe's
     * own G2 comparison (its monotone cursor against this) is still valid on
     * lap 3. */
    hi_interf_snap(&p, &c1);
    assert(c1.done_block > NB);
    assert(c1.covered_lines > (uint64_t)NB * BLOCK);

    /* 4. The lines really are re-written on a later lap: clear a block the
     * probe has already passed and step the cursor forward one block at a
     * time until the sweeper comes round to those entries again.
     *
     * ONE BLOCK AT A TIME, not a jump: hi_ahead_admit() counts every block the
     * cursor has already passed as an OVERRUN, so a cursor that leaps forward
     * would make the sweeper charge through the blocks in between and report
     * overruns that are the test's fault, not the pool's. */
    clear_block(1);
    assert(block_written(1) == 0);
    uint64_t step = NB + 2;                       /* where loop 2 left it */
    int refilled = 0;
    for (int i = 0; i < 2 * NB + WA + 2 && !refilled; i++) {
        atomic_store(&cur, ++step);
        usleep(60000);
        refilled = (block_written(1) == BLOCK);
    }
    assert(refilled);
    hi_interf_snap(&p, &c1);
    assert(c1.overruns == 0);
    check_chain_intact("re-written lap");

    assert(hi_interf_park(&p) == 0);
    hi_interf_stop(&p);

    /* 5. REFUSALS: a list whose length is not a whole number of blocks would
     * make the probe's cursor arithmetic point at a block that does not
     * exist, and a list on a non-ahead group has no sweeper to use it. */
    hi_interf_cfg_t bad = cfg;
    bad.list_lines = N - 1;
    assert(hi_interf_start(&p, &bad) == -1);
    bad = cfg; bad.list_block = 0;
    assert(hi_interf_start(&p, &bad) == -1);
    bad = cfg; bad.group = HI_G_UNREL_RD;
    assert(hi_interf_start(&p, &bad) == -1);
    bad = cfg; bad.cur_block = NULL;
    assert(hi_interf_start(&p, &bad) == -1);

    free(g_arena);
    printf("hi_holder_list_test: ALL PASS\n");
    return 0;
}
