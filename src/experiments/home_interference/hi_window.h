/**
 * File: src/experiments/home_interference/hi_window.h
 * Author: Peichen Guo
 * Description:
 *   Pure address-window functions for the s0 interferer, shared by both
 *   pacing modes.  Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md
 *   §1, §4.
 *
 *   hi_window_pick_behind() draws a random line from the victim's
 *   already-consumed window [cur-wb, cur-1], clamped at 0.  The clamp is
 *   the invariant the whole `behind` group rests on: cur==0 must return an
 *   empty window (-1), never a wrapped or negative index, because a picker
 *   that ran off either end would make the interferer touch a line the
 *   victim has not measured yet -- silently destroying the "the measured
 *   line stays dir=I" property (ds.zh.md §1).  wb==0 is the same case:
 *   spec §2 defines the window as [cur-Wb, cur-1], and for Wb==0 that
 *   interval is empty too, so it also returns -1 (not a modulo-by-zero).
 *
 *   hi_window_pick_inwin() draws a random line from the window the victim
 *   is INSIDE right now, [cur, cur+w_in-1], clamped at the extent end.  It
 *   deliberately breaks the invariant hi_window_pick_behind() protects: the
 *   line it returns is one the victim has NOT measured yet, so the victim's
 *   read of it is no longer guaranteed to find dir=I.  That is the whole
 *   point of the group -- `behind` isolates resource contention, `inwin`
 *   adds the coherence conflict on the measured line itself.  Treat a hit
 *   here as intended behaviour, not as a clamp bug.
 *
 *   Unlike the behind window, this one can run off the END of the extent
 *   (cur+w_in exceeds the last block near the end of every walk), so it
 *   takes the extent length and clamps there; cur >= nblocks (the victim
 *   walked off the end) is an empty window.
 *
 *   hi_ahead_admit() is the sweeper's per-block admission check for the
 *   `ahead` group: strictly ahead by >=1 block (a guard against racing the
 *   victim into the same block) and at most wa blocks ahead (a footprint
 *   cap, ds.zh.md §4).  Both bounds are strict.
 */
#ifndef HI_WINDOW_H
#define HI_WINDOW_H
#include <stdint.h>

/* Pick one global line index (block*HI_LINES_PER_BLOCK+line) from the
 * victim's behind window [cur-wb, cur-1], clamped at 0.  Returns -1 if the
 * window is empty (cur==0 or wb==0). */
long long hi_window_pick_behind(uint64_t cur, uint64_t wb, uint64_t rnd);

/* Pick one global line index from the window the victim is currently inside,
 * [cur, cur+w_in-1], clamped to the extent end (nblocks blocks).  Returns -1
 * if the window is empty: w_in==0, or cur>=nblocks. */
long long hi_window_pick_inwin(uint64_t cur, uint64_t w_in, uint64_t nblocks,
                               uint64_t rnd);

/* Ahead-sweeper admission for block c against victim progress cur:
 * 0 = work, 1 = wait (too far ahead), -1 = overrun (victim reached/passed c). */
int hi_ahead_admit(uint64_t cur, uint64_t c, uint64_t wa);
#endif
