/**
 * File: src/experiments/cha_imc_bottleneck/gd_probe.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.2.
 *
 *   THE TIMED PROBE: a remote-host blocked-random cold read, one line touched
 *   once per cell, run ON THE CALLING THREAD so the PMON window the caller
 *   brackets is exactly the window the probe occupies.
 *
 *   THE CHAIN is hi_chain_build_list() over the slice: a seeded Fisher-Yates
 *   inside each block of @block entries, blocks in list order. The list is
 *   already a seeded permutation of its bucket, so the block structure adds
 *   locality control rather than randomness. The builder produces a WRAPPING
 *   ring; this probe walks exactly @samples * @hops entries and therefore
 *   never reaches the wrap -- which is what "at most once per line" means
 *   here, and gd_probe_res_t.wrapped says so if the arithmetic ever slips.
 *
 *   ONE SAMPLE = @hops DEPENDENT LOADS, and the reported per-hop latency is
 *   (ticks - nop_bracket) / hops. That is the same frame as every other
 *   chase probe in this repo. IT IS ALSO A MEAN: a mixture of fast and slow
 *   lines inside one sample appears as a shifted mean, never as two modes, so
 *   the p25/p75 in the CSV is the spread BETWEEN groups of @hops lines.
 *
 *   THE CALLER OWNS the pin, the ramp, the prefetcher state and the PMON
 *   shutter. This module times, it does not configure the machine -- except
 *   that it refuses to run on a core whose ramp bracket it was told is above
 *   the turbo floor, because a downclocked chase is a plausible number for a
 *   different machine state.
 */

#ifndef GD_PROBE_H
#define GD_PROBE_H

#include <stdint.h>

#include "gd_pool.h"

typedef struct {
    unsigned hops;        /* dependent loads per sample; 0 -> 16             */
    long     samples;     /* samples in the window                           */
    long     block;       /* chain block size in entries; 0 -> 512           */
    uint64_t seed;        /* permutation seed                                */
    double   ramp_floor_ns; /* what the caller's ramp measured; > 0 required  */
    double   freq_floor_ns; /* refuse above this; 0 -> no check               */
} gd_probe_cfg_t;

typedef struct {
    double   p25, p50, p75, p95, p99, mean;   /* per-hop ns                   */
    long     n;                               /* samples taken                */
    uint64_t hops_done;
    uint64_t elapsed_ns;                      /* wall time of the walk        */
    uint64_t nop_bracket_ticks;               /* the frame that was removed   */
    int      wrapped;                         /* the walk reached the ring wrap*/
} gd_probe_res_t;

/**
 * gd_probe_build - lay the chase chain into @s.
 *
 * Writes the next-line VA at offset 0 of every line of @s, so it MUTATES the
 * slice's memory and must run with the PMON shutter closed, before the
 * pre-window flush (the flush is what makes the first read cold again).
 *
 * Returns the head, or NULL on a bad argument (a slice shorter than
 * @cfg->block, or a block that does not divide the slice).
 */
volatile uint64_t *gd_probe_build(const gd_probe_cfg_t *cfg, const gd_slice_t *s);

/**
 * gd_probe_run - walk @head for @cfg->samples samples and summarise.
 *
 * Runs on the CALLING thread. @label is passed to plat_samples_label() so the
 * automatic sample sink can tell the three windows of one cell apart; it must
 * therefore be unique per window (e.g. "SS.r0.rep2.loaded").
 *
 * Returns 0, or -1 on a bad argument or a refused ramp floor. Quantiles come
 * from plat_dist_q_u64(); nothing here sorts by hand.
 */
int gd_probe_run(const gd_probe_cfg_t *cfg, volatile uint64_t *head,
                 const char *label, gd_probe_res_t *out);

#endif /* GD_PROBE_H */
