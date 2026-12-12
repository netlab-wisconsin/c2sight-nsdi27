/**
 * File: src/experiments/ws_hierarchy/wsh_ring.h
 * Author: Peichen Guo
 * Description:
 *   Design spec: doc/specs/2026-09-03-ws-hierarchy-ds.zh.md §3.1, §8.
 *
 *   A SINGLE-CYCLE random pointer ring over every 64 B line of a buffer.
 *   Line i's offset 0 receives the VA of line p[i], where p is a uniformly
 *   random cyclic permutation (Sattolo's algorithm), so a dependent chase
 *   that starts anywhere visits every line exactly once and returns to its
 *   start. That is what the ws_hierarchy latency ladder needs: a chase that
 *   stays inside a working set of exactly @ws bytes, in an order no
 *   prefetcher can guess, with no "end of chain" to restart from.
 *
 *   home_interference/hi_chain builds a single PASS (blocked-random, ends in
 *   0) and cannot be re-used for this: a ring must close. Pure logic, no
 *   hardware -- tests/unit/wsh_ring_test.c pins the cycle property.
 *
 *   The buffer is described by plat_buf_t's chunk list (plat_mem.h). Lines
 *   are numbered globally across chunks in ascending virt order; a chunk's
 *   sub-64 B tail (there is none for hugetlb chunks) is not part of the ring.
 */
#ifndef WSH_RING_H
#define WSH_RING_H

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_mem.h"

#define WSH_LINE UINT64_C(64)

/* Number of whole 64 B lines in @buf's chunk list. */
uint64_t wsh_ring_lines(const plat_buf_t *buf);

/* VA of global line @k (0 <= k < wsh_ring_lines(buf)), or NULL if out of
 * range. Chunks are walked in list order; O(nchunks) per call. */
void *wsh_ring_line_va(const plat_buf_t *buf, uint64_t k);

/* Write the ring: every line's offset 0 becomes the VA of its successor
 * under a Sattolo permutation seeded with @seed. Nothing else in the line is
 * written. Returns the line count, or 0 on failure (no lines, out of memory
 * for the permutation scratch). Deterministic in @seed. */
uint64_t wsh_ring_build(const plat_buf_t *buf, uint64_t seed);

/* splitmix64 step -- exported so the test can reproduce the draw sequence. */
static inline uint64_t wsh_mix64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

#endif /* WSH_RING_H */
