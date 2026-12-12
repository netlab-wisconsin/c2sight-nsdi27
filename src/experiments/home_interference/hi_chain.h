/**
 * File: src/experiments/home_interference/hi_chain.h
 * Author: Peichen Guo
 * Description:
 *   Single-pass blocked-random chase-chain builder for home_interference.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md §3.
 *
 *   The victim's co-run extent is one seeded Fisher-Yates permutation per
 *   HI_BLOCK_BYTES block, blocks visited in address order, never revisited --
 *   so the victim can atomically publish a monotone `cur_block` progress
 *   counter that the interferer opens its address window against (§1-§2).
 *   Offset 0 of every line holds the VA of the next line in the chain; the
 *   last line holds 0.  HI_STORE_OFF=32 is where interferer stores land
 *   instead -- offset 0 is the chain pointer, and writing there breaks the
 *   chain.  This is the hardest invariant in the whole experiment (§2).
 */
#ifndef HI_CHAIN_H
#define HI_CHAIN_H
#include <stddef.h>
#include <stdint.h>

#define HI_LINE            64ull
#define HI_BLOCK_BYTES     (2ull << 20)
#define HI_LINES_PER_BLOCK (HI_BLOCK_BYTES / HI_LINE)   /* 32768 */
#define HI_STORE_OFF       32ull  /* interferer stores land here; 0 is the chain ptr */

extern int  hi_flush_opt;
void hi_flush_init(void);

static inline uint64_t hi_mix64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* Single-pass blocked-random chain over [base, base+bytes): all lines of
 * block 0 in a seeded Fisher-Yates order, then block 1, ...  Offset 0 of
 * each line holds the VA of the next line; the last line holds 0.
 * Returns the VA of the first line.
 *
 * PRECONDITION: bytes must be a NON-ZERO multiple of HI_BLOCK_BYTES.  Zero
 * satisfies "multiple of" but not this: with nblocks == 0 the builder never
 * enters its loop and then writes the chain terminator through a null `prev`
 * (hi_chain.c:20-39).  The caller must reject a zero extent BEFORE calling. */
uint64_t *hi_chain_build(void *base, size_t bytes, uint64_t seed);

/**
 * hi_chain_build_list - the same chain over an ADDRESS LIST instead of a
 * contiguous extent, and WRAPPING instead of terminating.
 *
 * Design spec: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §3.2.
 *
 * WHY A SECOND BUILDER.  The ldir_sf_busy probe reads a RING of lines chosen
 * by their CHA slice and SF set (include/coherence/hi_lists.h), so its lines
 * are scattered over tens of hugepages and the block a line belongs to is not
 * derivable from its address the way `(va - base) / 2 MiB` derives it for a
 * contiguous extent.  The list IS the order, and @block entries of it are one
 * block.
 *
 * TWO DIFFERENCES FROM hi_chain_build(), both load-bearing:
 *
 *   1. IT WRAPS.  The last line points back at the first, so the probe walks
 *      the ring for as long as the window lasts instead of running out of
 *      chain.  Re-visiting a line is intended and is not a self-hit: the
 *      holder pool re-writes each line once per lap, so the probe's own copy
 *      from the previous lap has been invalidated by the holder's RFO before
 *      it comes round again (ds §3.2).  G1 is what proves that per cell.
 *   2. THE BLOCK INDEX IS COUNTED, NOT COMPUTED.  Because the chain visits
 *      every entry of block b before any entry of block b+1, a walker that
 *      has consumed `c` lines is inside block `(c / @block) % (n / @block)`.
 *      That is how the probe publishes its cursor without an extra load in
 *      the timed loop, and it is only true while the per-block permutation
 *      stays INSIDE its block -- which is what hi_chain_list_test pins.
 *
 * @lines: the ring, in list order.  Entry i is a 64 B line; the builder
 *         writes the VA of the next line at its offset 0 and touches nothing
 *         else (+HI_STORE_OFF stays free for the pressure's stores).
 * @n:     entries; must be a non-zero multiple of @block.
 * @block: entries per block.
 * @seed:  the permutation seed.
 *
 * Returns the head (the first entry of block 0's permutation), or NULL on a
 * bad argument.  A zero @n is REFUSED rather than returning a chain that
 * terminates: the caller's walk loop has no end test for a wrapping ring.
 */
uint64_t *hi_chain_build_list(volatile uint64_t *const *lines, uint64_t n,
                              uint64_t block, uint64_t seed);
#endif
