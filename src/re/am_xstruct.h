/**
 * File: src/re/am_xstruct.h
 * Author: Peichen Guo
 * Description:
 *   The pure arithmetic behind the ED/TD floating-ways experiment
 *   (--mode xstruct): how big a congruent pool a run needs, which victim a
 *   trial probes, where a drop curve crosses 50 %, and what total directory
 *   way count that crossing implies.
 *   Design spec: doc/specs/2026-08-23-ed-td-floating-ways-ds.zh.md Section 6/8.
 *
 *   WHY THIS IS ITS OWN FILE. The number the experiment exists to publish is
 *   W_dir, and W_dir is not measured -- it is COMPUTED from a crossing point
 *   by two lines of arithmetic (am_xs_cross, then am_xs_wdir). An off-by-one
 *   in either would move the verdict from "no floating ways" (39) to
 *   "[Y19]'s two floating ways" (37) without changing a single measured
 *   latency. That has to be pinned on a laptop, with no root and no PMON,
 *   which is what tests/unit/am_xstruct_test.c does.
 */
#ifndef AM_XSTRUCT_H
#define AM_XSTRUCT_H

/* Congruent lines one target must yield: the m_max TD occupants and the
 * n_max ED occupants are DISJOINT halves of one pool, so the run needs their
 * sum. Returns 0 when either argument is out of range -- the caller treats
 * that as "refuse to start", never as "need nothing". */
int am_xs_pool_need(int m_max, int n_max);

/* Which of the @m victims trial @rep probes. Round-robin, so a cell's
 * dram_pct is an unbiased estimate of the dead FRACTION of the m occupants;
 * a trial that probed all m in order would carry each earlier probe's own
 * ED entry and LLC deallocation into the later ones. Returns -1 when @m < 1
 * or @rep < 0. */
int am_xs_probe_idx(int rep, int m);

/* The first UPWARD crossing of @level by the drop curve (@n, @drop, @k
 * points, @n strictly increasing), linearly interpolated. Returns the
 * fractional n at the crossing, or -1.0 when the curve never reaches
 * @level -- "never crossed" must stay distinguishable from "crossed at 0",
 * because the first is a flat row (the H-P prediction) and the second is a
 * broken construction. When drop[0] is already >= level the answer is n[0]
 * exactly: there is no earlier rung to interpolate against, and inventing
 * one would fabricate a cliff position below the ladder. */
double am_xs_cross(const int *n, const double *drop, int k, double level);

/* Total directory ways per set implied by a crossing at @n_star with @m TD
 * occupants installed. The set is full when m + n exceeds the pool, so the
 * LAST surviving rung is n_star - 1 and W_dir = (n_star - 1) + m. Returns
 * -1.0 for a negative @n_star (never crossed) or @m < 1. */
double am_xs_wdir(double n_star, int m);

#endif /* AM_XSTRUCT_H */
