/**
 * File: src/experiments/home_interference/hi_press.h
 * Author: Peichen Guo
 * Description:
 *   Pure address / coverage functions for the GDir bw-lat experiment's
 *   `shared` pressure mode.  Design spec:
 *   doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §2.3, §2.4, §4.
 *   Execution plan (and the two judgements this file implements):
 *   doc/specs/2026-08-21-gdir-bwlat-plan.zh.md §0.4, §0.5.
 *
 *   WHAT `shared` IS.  The pressure pool stops streaming its own arena and
 *   instead reads (or RFOs) lines out of the probe's OWN extent, a fixed
 *   distance AHEAD of the probe: block `cur + Wa`, where `cur` is the block
 *   the probe published last.  Every line the pressure touches is therefore a
 *   line the probe is about to read, and the measured quantity becomes "what
 *   does a cold read cost when a third party got there first".
 *
 *   TWO PROPERTIES THE WHOLE EXPERIMENT RESTS ON, AND WHY THEY FORCE A
 *   DETERMINISTIC SWEEP RATHER THAN ds §2.3's NAMED RANDOM PICKER.
 *
 *   1. AT MOST ONE TOUCH PER LINE.  A second touch of the same line is a hit
 *      in the pressure core's own cache: it moves no bytes, so it inflates
 *      the achieved GiB/s that IS the x axis, and it is exactly the path1 v1
 *      mistake (path1 log.md §10.1).  ds §4's gate G6 states the same thing
 *      as a measurement: imc_cas_rd per pressure byte must match the `unrel`
 *      mode's within 20 %.  hi_window_pick_inwin() draws WITH replacement, so
 *      it cannot satisfy either -- at touches == lines it has already re-drawn
 *      37 % of its draws, and its coverage saturates at 1 - 1/e.
 *   2. COVERAGE IS THE DOSE.  ds §4's gate G4 wants press_cover to rise
 *      monotonically with the rung, so the covered subset must be settable to
 *      any fraction of the block, and the fraction must be SCATTERED over the
 *      block rather than a contiguous prefix (the probe reads the block in a
 *      random order, so a prefix would still be unbiased, but it would put
 *      every covered line in the same DRAM pages and confound page locality
 *      with coverage).
 *
 *   hi_press_line_at() gives both at once: over k = 0, 1, 2, ... it is a
 *   BIJECTION onto the block's lines (each line exactly once), the threads
 *   partition k by residue so no two threads can ever draw the same line, and
 *   any prefix of k lands scattered across the whole block.
 *
 *   THE BITMAP IS NOT REDUNDANT WITH THE BIJECTION.  The bijection makes
 *   at-most-once true by construction; the bitmap MEASURES it, so a future
 *   edit that breaks the stride, the striping or the block retirement shows
 *   up as press_dup_lines > 0 instead of as a silently inflated x axis.
 */
#ifndef HI_PRESS_H
#define HI_PRESS_H
#include <stdint.h>

#include "hi_chain.h"     /* HI_LINES_PER_BLOCK */

/* Odd, so multiplication by it is invertible mod 32768 (a power of two) and
 * hi_press_line_at() is a bijection; ~0.626 x 32768 so successive k land far
 * apart and any prefix is scattered over the whole 2 MiB block. */
#define HI_PRESS_STRIDE 20507ull

/* Bitmap words for one block's lines. */
#define HI_PRESS_BM_WORDS (HI_LINES_PER_BLOCK / 64)   /* 512 words = 4 KiB */

/* The block the `shared` sweeper must be working on, given the probe's
 * published progress `cur` and the lead distance `wa` in blocks.  Returns -1
 * when there is nothing to do: wa == 0 (the window would contain the block
 * the probe is inside), or cur + wa is past the end of the extent.
 *
 * The lead is FIXED, not a range: every line the pressure touches is then the
 * same age when the probe reaches it, which is the whole point of Wa being a
 * knob (ds §2.4 -- small Wa leaves the line hot in cache, large Wa leaves
 * only a dir=A directory entry behind). */
long long hi_press_target_block(uint64_t cur, uint64_t wa, uint64_t nblocks);

/* The line index inside a block that thread `tid` of `nthreads` touches on
 * its k-th step (k counts that thread's own steps, from 0).  A bijection over
 * the block when k runs 0..HI_LINES_PER_BLOCK/nthreads-1 on every thread.
 * nthreads must be >= 1 and must divide nothing in particular -- a remainder
 * only means the last few lines belong to the lower tids. */
uint64_t hi_press_line_at(uint64_t k, int tid, int nthreads);

/* How many of a block's lines this thread owns, so a caller can tell "swept
 * the whole block" from "ran out of time". */
uint64_t hi_press_lines_for(int tid, int nthreads);

/* Set the bit for `line`.  Returns 1 if it was ALREADY set (a duplicate
 * touch, which must never happen -- see the header note above), else 0. */
int hi_press_bm_set(uint64_t *bm, uint64_t line);

/* Population count of the whole block bitmap. */
uint64_t hi_press_bm_count(const uint64_t *bm);

/* OR `src` into `dst` (both one block wide) -- the cross-thread merge ds §4
 * asks for.  The sweep's striping already makes the inputs disjoint, so this
 * is the check, not the mechanism. */
void hi_press_bm_or(uint64_t *dst, const uint64_t *src);

/* Zero the whole block bitmap. */
void hi_press_bm_clear(uint64_t *bm);

#endif
