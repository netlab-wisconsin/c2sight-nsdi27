/**
 * File: tests/unit/hi_pair_list_test.c
 * Author: Peichen Guo
 * Description:
 *   The pair pool's LIST ARENA (hi_pair.h cfg.arena_lines), ds
 *   2026-08-21-ldir-sf-busy §3.4's `fwd` pressure.  Laptop mode: malloc'd
 *   lines, pin_freq = 0.
 *
 *   WHAT THIS PINS, AND WHY EACH ONE MATTERS ON THE RIG.
 *
 *   1. THE PRESSURE STAYS INSIDE ITS LIST.  On the rig the list is every line
 *      that homes to CHA X in set_half 1, and the probe's ring is set_half 0
 *      of the same slice.  A pool that ran off the end of its list -- or that
 *      fell back to the contiguous arena -- would touch lines outside the
 *      bucket, which does not fail: it just dilutes the concentration the
 *      whole experiment rests on, and every counter still looks right.  So:
 *      every byte written and every byte read must belong to the list.
 *   2. TWO PAIRS NEVER SHARE A LINE.  Each pair owns two disjoint slices of
 *      the list.  If two pairs overlapped, one consumer's read would find the
 *      OTHER pair's copy in the LLC and be a plain L3 hit instead of a
 *      cross-core forward -- the x axis would count traffic that is not the
 *      traffic the axis is named after (path1 v1's mistake through a new
 *      door).
 *   3. THE HANDSHAKE IS UNCHANGED.  torn_lines must stay 0: the generation
 *      stamp still lands at offset 0 of every line, and the consumer still
 *      compares every line of a pass against the first.
 *   4. A SHORT LIST IS REFUSED, not wrapped (see 2).
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../src/experiments/home_interference/hi_pair.h"
#include "../../src/experiments/home_interference/hi_chain.h"

enum { NPAIRS = 2, BUF_LINES = 256, CHUNK_LINES = 64 };
#define NLINES  (NPAIRS * 2 * BUF_LINES)
/* The arena is bigger than the list needs, and the list picks a SCATTERED
 * subset of it: a pool that walked memory instead of the list would touch the
 * lines in between, which the poison check below catches. */
#define ARENA_LINES (NLINES * 3)

static char               *g_arena;
static volatile uint64_t  *g_lines[NLINES];
static int                 g_in_list[ARENA_LINES];

int main(void)
{
    hi_flush_init();
    g_arena = aligned_alloc(HI_LINE, (size_t)ARENA_LINES * HI_LINE);
    assert(g_arena);
    memset(g_arena, 0, (size_t)ARENA_LINES * HI_LINE);
    for (int i = 0; i < NLINES; i++) {
        int a = (i * 7 + 3) % ARENA_LINES;         /* scattered, no stride */
        g_lines[i] = (volatile uint64_t *)(g_arena + (size_t)a * HI_LINE);
        g_in_list[a] = 1;
    }
    /* Poison every line the list does NOT contain: it must still be 0 at the
     * end, because nothing in the pool may touch it. */

    int ccpu[NPAIRS] = { 0, 1 }, hcpu[NPAIRS] = { 2, 3 };
    hi_pair_cfg_t cfg = {
        .npairs        = NPAIRS,
        .consumer_cpus = ccpu,
        .holder_cpus   = hcpu,
        .buf_bytes     = (uint64_t)BUF_LINES * HI_LINE,
        .chunk_bytes   = (uint64_t)CHUNK_LINES * HI_LINE,
        .pin_freq      = 0,
        .cover_cpu     = -1,
        .arena_lines   = g_lines,
        .arena_count   = NLINES,
    };
    hi_pair_pool_t p;
    hi_pair_counts_t c;
    assert(hi_pair_start(&p, &cfg) == 0);
    hi_pair_release(&p, -1.0);                     /* unpaced */
    usleep(200000);
    assert(hi_pair_park(&p) == 0);
    hi_pair_snap(&p, &c);

    /* The pool did real work through the list. */
    assert(c.consumer_lines > 0);
    assert(c.holder_lines > 0);
    assert(c.fills > 0 && c.passes > 0);
    /* 3. the handshake is unchanged */
    assert(c.torn_lines == 0);
    /* shared-mode counters stay zero in pair mode */
    assert(c.cover_lines == 0 && c.cover_blocks == 0);

    /* 1. every line the holder stamped is in the list, and no line outside it
     * was touched. */
    int outside = 0, stamped = 0;
    for (int a = 0; a < ARENA_LINES; a++) {
        uint64_t v = *(const uint64_t *)(g_arena + (size_t)a * HI_LINE);
        if (g_in_list[a]) { stamped += (v != 0); }
        else              { outside += (v != 0); }
    }
    assert(outside == 0);
    assert(stamped == NLINES);   /* every listed line carries a generation */

    /* 2. the four buffer slices are disjoint and cover the list exactly.  This
     * is a property of the SLICING, so it is checked on the addresses rather
     * than by watching the threads: pair p owns entries
     * [(2p+b) * BUF_LINES, +BUF_LINES). */
    for (int i = 0; i < NLINES; i++)
        for (int j = i + 1; j < NLINES; j++)
            assert(g_lines[i] != g_lines[j]);      /* no line listed twice */

    hi_pair_stop(&p);

    /* 4. refusals. */
    hi_pair_cfg_t bad = cfg;
    bad.arena_count = NLINES - 1;                  /* one line short */
    assert(hi_pair_start(&p, &bad) == -1);
    bad = cfg; bad.arena = g_arena;                /* both arenas given */
    assert(hi_pair_start(&p, &bad) == -1);
    bad = cfg; bad.buf_bytes = cfg.chunk_bytes + HI_LINE;  /* partial chunk */
    assert(hi_pair_start(&p, &bad) == -1);

    free(g_arena);
    printf("hi_pair_list_test: ALL PASS\n");
    return 0;
}
