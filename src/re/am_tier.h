/**
 * File: src/re/am_tier.h
 * Author: Peichen Guo
 * Description:
 *   The three-way latency tier: given a victim's own hot/llc/cold ruler and
 *   one probe latency, WHERE was the line served from?
 *   Design spec: doc/specs/2026-08-23-sf-evict-destination-ds.zh.md Section 2
 *   (`tier`, `cut_lo`, `cut_hi`).
 *
 *   WHY THIS IS ITS OWN FILE. The evict-dest experiment's entire primary
 *   readout is this classification, and "58 ns is an LLC hit and 120 ns is
 *   not" is a claim about arithmetic, not about hardware. Splitting it out
 *   lets tests/unit/am_tier_test.c pin the boundary conditions -- which side
 *   of each cut is inclusive, and that a cut derived from a DISORDERED ruler
 *   is refused rather than silently producing a tier -- on a laptop, with no
 *   root and no PMON.
 *
 *   The cuts are MIDPOINTS of the victim's own measured bands, never global
 *   constants: hot/llc/cold move by ~10 ns from one (CHA, set) to another on
 *   this die, and a fixed 45/90 ns pair would misclassify the tails.
 */
#ifndef AM_TIER_H
#define AM_TIER_H

#include <stdint.h>

enum { TIER_PRIV = 0, TIER_LLC, TIER_DRAM, TIER_N };

/* "priv" / "llc" / "dram", or "?" out of range. These strings are the CSV's
 * tier column and the figure legend -- one vocabulary, per the spec. */
const char *am_tier_name(int tier);

/* Midpoints of the measured bands. Both are written even when the bands are
 * disordered, so a caller that ignores am_ruler_ok() gets a defined number
 * rather than a garbage one; the ORDERING is what am_ruler_ok() judges. */
void am_tier_cuts(uint64_t hot, uint64_t llc, uint64_t cold,
                  uint64_t *cut_lo, uint64_t *cut_hi);

/* 1 when the three bands are ordered widely enough for the cuts to mean
 * something: llc must sit clearly above hot and clearly below cold. The
 * headline failure this catches is a live HW prefetcher, which pulls the
 * CLFLUSHed `cold` band down to private-hit class and collapses the ruler. */
int am_ruler_ok(uint64_t hot, uint64_t llc, uint64_t cold);

/* Which band @lat_ns falls in. Lower cut is EXCLUSIVE of TIER_PRIV's top
 * (lat < cut_lo is priv), upper cut is inclusive of TIER_DRAM's bottom
 * (lat >= cut_hi is dram). PURE. */
int am_tier_of(uint64_t lat_ns, uint64_t cut_lo, uint64_t cut_hi);

#endif /* AM_TIER_H */
