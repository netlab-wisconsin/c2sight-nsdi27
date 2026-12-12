/**
 * File: src/experiments/sf_cliff_two_sided/sfl_walk.h
 * Author: Peichen Guo
 * Description:
 *   Which host-side structure the pressure stream is allowed to install into,
 *   plus the blocked-walk arithmetic the four modes share.
 *   Design spec: doc/specs/2026-08-18-ed-td-shared-structure-ds.zh.md §3
 *   (Phase Q, the pressure-source qualification) and §6-1.
 *
 *   THE EXPERIMENT NEEDS A PRESSURE STREAM THAT HITS ONE TRACKER ONLY. The
 *   cross-prefill matrix fills one structure and then beats on the other; if
 *   the beating stream also installs into the structure being held, ordinary
 *   capacity competition evicts the prefill set no matter whether the two
 *   structures share hardware, and the run discriminates nothing. Hence four
 *   walk modes, each a bet on a different mechanism:
 *
 *     READ         the legacy sequential clean-read stream. Installs into
 *                  BOTH: every line is filled from DRAM once per lap and
 *                  [Z24]'s reuse predictor puts it in the LLC, while the
 *                  core holding it privately is SF-tracked. The baseline,
 *                  and the source every historical rung was measured with.
 *     DEMOTE       blocked load -> CLDEMOTE. Leaves a clean LLC copy with no
 *                  private owner: TD-pure. The Phase Q1 candidate, and the
 *                  discriminator sf_ed_td_discrimination.md Section 11-4
 *                  already named.
 *     BLOCK_CYCLE  cycle a <= L2 block many times, then advance. Same number
 *                  of LLC installs per line per lap as READ, but the lap rate
 *                  is throttled by the in-block L2 hits, so the LLC-install
 *                  RATE falls one to two orders of magnitude at the same W.
 *                  ED-HEAVY, not ED-pure -- see the blind spot below.
 *     NTA          PREFETCHNTA + load. The bet is that an NTA fill lands in
 *                  L1 and its victim is not inserted into the LLC. The
 *                  semantics are UNVERIFIED on Sapphire Rapids and this repo
 *                  has no precedent for NTA loads (only NT stores, on the
 *                  bandwidth side), which is why Phase Q exists to qualify it
 *                  rather than trusting it.
 *
 *   BLIND SPOT, carried per the spec's Section 7-1/7-3: BLOCK_CYCLE is
 *   ED-heavy, not ED-pure. Its qualification bar is relaxed to "LLC installs
 *   down >= 10x versus the READ baseline at the same W", and any result taken
 *   with it must say ED-heavy. The verdict table reads the SLOPE of the
 *   crossing against prefill, which a constant residual LLC floor does not
 *   move.
 *
 *   Only the pure arithmetic lives here so it can be unit-tested with no
 *   root, no FPGA and no threads. The walk loops themselves stay inside the
 *   probe's worker, because each iteration must re-check the worker control
 *   block's go/quit flags -- a walk that ran to completion in a library call
 *   would hang the whole ladder at park time.
 */
#ifndef SFL_WALK_H
#define SFL_WALK_H
#include <stddef.h>
#include <stdint.h>

/* Values are stable: they appear in the CSV's pressure_mode column via
 * sfl_walk_mode_name(), and READ must stay 0 so a zeroed config is the
 * legacy stream. */
enum sfl_walk_mode {
    SFL_WALK_READ = 0,    /* sequential clean reads — the legacy stream       */
    SFL_WALK_DEMOTE,      /* blocked load -> CLDEMOTE — installs TD, not ED   */
    SFL_WALK_BLOCK_CYCLE, /* cycle a <=L2 block N times, then advance         */
    SFL_WALK_NTA,         /* PREFETCHNTA + load — L1 fill, no LLC victim      */
    SFL_WALK_NMODES
};

/* Name <-> id. parse returns -1 for an unknown string (never a default: a
 * typo'd --pressure-mode must refuse, not silently run the legacy stream and
 * report a number for the wrong experiment). name returns "?" out of range. */
int         sfl_walk_mode_parse(const char *s);
const char *sfl_walk_mode_name(int mode);

/* 1 when @mode walks in blocks, i.e. when --pressure-block applies. */
int         sfl_walk_mode_is_blocked(int mode);

/* How many blocks a (W, block) pair walks. 0 when either is 0 -- a zero block
 * size is a caller error, not a division. W below one block is one (short)
 * block, which is what makes a small W rung still walk. */
uint64_t sfl_walk_nblocks(uint64_t w_bytes, uint64_t block_bytes);

/* Byte range of block @b: *off = b * block, *len = the part of it inside W,
 * so the LAST block is truncated rather than running past the buffer.
 * Returns 0 on success, -1 for block_bytes == 0 or @b past the last block. */
int      sfl_walk_block_range(uint64_t w_bytes, uint64_t block_bytes,
                              uint64_t b, uint64_t *off, uint64_t *len);

#endif /* SFL_WALK_H */
