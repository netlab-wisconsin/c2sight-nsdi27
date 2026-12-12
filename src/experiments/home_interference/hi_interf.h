/**
 * File: src/experiments/home_interference/hi_interf.h
 * Author: Peichen Guo
 * Description:
 *   The s0 (remote-socket) interferer thread pool for home_interference.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md §2 (the
 *   per-group inner loop) and §4 (the pool's shape, the wave pacing, the
 *   slaved sweeper).
 *
 *   One pool serves two very different shapes, selected by cfg.group:
 *
 *   - PACED (unrel_* / behind_*): wave-paced workers, each wave one
 *     HI_CHUNK_LINES chunk per thread, every touch followed by a
 *     clflushopt so each iteration is a complete transaction and the two
 *     groups' inner loops are identical -- their difference is then ONLY
 *     the address window (§2).  unrel_* draws uniformly from its own
 *     region; behind_* draws from the victim's already-measured window
 *     [cur-Wb, cur-1] via hi_window_pick_behind().
 *   - SLAVED (ahead_*): min(4, nthreads) sweeper threads, striped by
 *     in-block line index, walking blocks c = 1..extent_blocks-1 in order
 *     and touching each line exactly once, admitted per block by
 *     hi_ahead_admit().  No pacing and NO flush -- the point is to leave
 *     the line remote-S/remote-M when the victim arrives (§2).
 *
 *   TWO INVARIANTS THIS FILE EXISTS TO PROTECT.
 *
 *   1. NO STORE EVER LANDS AT LINE OFFSET 0.  Offset 0 holds the victim's
 *      chase pointer; a store there breaks the chain and the victim walks
 *      into garbage.  Every store goes to +HI_STORE_OFF.  Reads may touch
 *      offset 0 -- a read does not damage anything.  tests/unit/
 *      hi_interf_test.c pins this for both shapes.
 *   2. TEARDOWN IS go=0 FIRST, THEN stop=1.  A worker only tests ctl->stop
 *      from its park spin, and the ahead sweeper's admission spin only
 *      exits on go==0 or stop.  Setting stop while go==1 would leave a
 *      paced worker running chunks and waiting on pacing deadlines forever
 *      and the join would hang.  Copied verbatim from the donor's
 *      hbl_quit() (src/experiments/host_hdm_bw_lat/host_hdm_bw_lat_probe.c
 *      :674-684), where the same ordering is load-bearing.
 *
 *   Per-cell use (Task 6's sequence): start -> release(target) ->
 *   (victim walks the extent) -> park -> snap -> ... -> stop.  Counters are
 *   cleared by release and are stable once park returned 0.
 *
 *   TWO THINGS main() OWES THIS POOL BEFORE hi_interf_start:
 *   hi_flush_init() (hi_chain.h) -- without it hi_flush_line() silently falls
 *   back from clflushopt to the serializing clflush, which is correct but
 *   caps the paced groups' achievable rate; and, when cfg->pin_freq is set,
 *   host_timer_calibrate() (plat_timer.h), which plat_cpu_ramp() needs to
 *   judge its own P-state.
 */
#ifndef HI_INTERF_H
#define HI_INTERF_H

#include <stdatomic.h>
#include <stdint.h>

#include "hi_plan.h"      /* hi_group_t: the one definition, never duplicated */

/* One paced chunk = 256 lines = 16 KiB, and one WAVE = one chunk on each of
 * the nthreads workers.  The wave, not the chunk, is the pacing unit (see
 * hi_interf_release). */
#define HI_CHUNK_LINES  256ull

/* At most 4 ahead sweepers (ds §4): the sweep is slaved to the victim's
 * block rate, so more threads only add contention, not coverage.
 *
 * cfg.sweep_all LIFTS this cap, and the reason it exists is a different
 * experiment: path1 v3 uses the ahead shape not as interference but as a
 * HOLDER POOL, where every extra thread is another private L2 the swept lines
 * can sit in (doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md §3.1).
 * There the thread count IS the coverage, because the pending footprint per
 * holder is Wa x 2 MiB / nthreads and it has to stay inside one L2. */
#define HI_MAX_SWEEPERS 4

typedef struct {
    hi_group_t group;                 /* unrel/behind/inwin/ahead; NONE = no pool */
    int        nthreads;
    const int *cpus;                  /* nthreads s0 cpu ids; caller-owned      */
    char      *unrel_base;  uint64_t unrel_lines;    /* unrel_* window          */
    char      *extent_base; uint64_t extent_blocks;  /* behind + ahead window   */
    uint64_t   wb_blocks, wa_blocks;
    /* inwin_* window width, in blocks, measured FORWARD from cur: the paced
     * worker draws from [cur, cur+w_in_blocks-1]. 0 makes that window empty
     * and the pool would spin producing `skipped` only, so hi_interf_start()
     * refuses it for an inwin_* group rather than run a `none` cell under an
     * `inwin` label. */
    uint64_t   w_in_blocks;
    /* NON-ZERO = the inwin_* picker ignores the block machinery entirely and
     * draws uniformly over [extent_base, extent_base + extent_lines*64).
     *
     * It exists because hi_window's window is quantised to HI_BLOCK_BYTES
     * (2 MiB) and a path1 cache-resident victim's whole extent is SMALLER
     * than one block: an L1 ring is 32 KiB and an L2 ring is 1 MiB, so
     * extent_blocks rounds to 0 and there is no window left to aim at.  The
     * semantic being expressed is the same one host_bw_lat_probe already
     * builds out of the block picker for its 8 MiB ring -- cursor pinned at
     * 0, window opened to the whole extent, which IS a uniform draw over the
     * ring -- so this field changes the mechanism, not the distribution.
     * 0 (the default) leaves every existing caller on the block path. */
    uint64_t   extent_lines;
    /* Victim progress, published release-store by the victim thread. It must
     * NEVER exceed extent_blocks: hi_window_pick_behind() returns a line index
     * strictly below cur*HI_LINES_PER_BLOCK, so cur == extent_blocks is the
     * largest value whose behind window still lies inside the extent, and one
     * more would put a behind store past the end of it. The pool clamps and
     * counts such a draw as `skipped` rather than storing, but the caller
     * (Task 6, which owns cur_block) is the one that must not publish it. */
    const _Atomic uint64_t *cur_block;
    int        pin_freq;              /* 1 = pin+ramp (rig); 0 = bare pin (test) */
    /* 0 (default) = a *_wr group stores a byte at +HI_STORE_OFF, which
     * hi_chain's layout leaves dead.  1 = the store becomes a
     * value-preserving read-modify-write at the same offset: same RFO, same
     * invalidation of every other copy, no byte changed.  Set it when the
     * victim's buffer has NO dead offset -- a path1 cache-hit chase ring is
     * pointers all the way across, so a plain store corrupts one and the
     * victim follows it into a segfault. */
    int        preserve_store;
    /* Lines per thread per wave.  0 (default) = HI_CHUNK_LINES (256).  The
     * WAVE (nthreads chunks in parallel) is the pacing unit, so the chunk
     * sets the BURST SIZE at a fixed rate: 256 x 8 threads at 2 GiB/s is a
     * 128 KiB burst every 61 us, which invalidates a 512-line (L1) victim
     * ring whole and then leaves it alone -- the victim's p50 never sees the
     * conflict, only its mean and p95 do (path1 log.md, 2026-08-20).
     * 16 makes it an 8 KiB burst every 3.8 us.  Runs are comparable only at
     * equal chunk_lines: the rate is the same, the burst shape is not. */
    uint64_t   chunk_lines;
    /* AHEAD SHAPE ONLY.  0 (default) = at most HI_MAX_SWEEPERS threads sweep
     * and the rest idle for the whole cell.  1 = every one of nthreads sweeps,
     * striped by in-block line index.
     *
     * Set it when the pool is a HOLDER POOL rather than an interferer: path1
     * v3 wants each swept line to end M in a DIFFERENT core's L2, and the
     * per-thread pending footprint (wa_blocks x HI_BLOCK_BYTES / nthreads)
     * must fit one L2, so the thread count is a capacity parameter, not a
     * throughput one.  With the cap in force an 11- or 20-thread request would
     * silently run 4 sweepers, put 5x the intended footprint on each, and the
     * lines would spill to LLC with every gate still passing. */
    int        sweep_all;
    /* AHEAD SHAPE ONLY (ldir_bw_lat, doc/specs/2026-08-21-ldir-bwlat-ds.zh.md
     * §3.2).  0 (default) = the `once` holder mode: every line is written
     * exactly once and the sweeper waits whenever it is Wa blocks ahead --
     * path1 v3's shape, word for word.  1 = the `redirty` mode: while it
     * waits, the sweeper LOOPS over its own stripe of every block in the
     * lead window [cur+1, cur+Wa], re-writing each line, and drops a block
     * the instant the probe enters it.
     *
     * Why a second mode exists: under `shared` pressure a third party reads
     * (M -> S) or RFOs (M moves) the window's lines at high rate, and a line
     * written once goes cold after its first touch -- every later pressure
     * read would be the pressure's OWN hit, which is path1 v1's error
     * through a different door.  The holder's contract is "the line the
     * probe is about to read is M in my L2", and under `shared` that has to
     * be re-asserted continuously.  Counting is unchanged: covered_lines and
     * done_block describe the FIRST pass, iters counts every store. */
    int        redirty;
    /* ---- LIST MODE (ldir_sf_busy, doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md
     * §3.2, §3.3).  AHEAD SHAPE ONLY.  NULL (the default) leaves every
     * existing caller on the contiguous-extent path, byte for byte.
     *
     * WHAT CHANGES.  The probe's ring is no longer a contiguous extent: it is
     * a list of lines picked by their CHA slice and SF set
     * (include/coherence/hi_lists.h), scattered over tens of hugepages.  So a
     * "block" is @list_block consecutive ENTRIES of @list rather than 2 MiB of
     * address space, and the sweeper addresses block c through the list.
     *
     * AND THE SWEEP NEVER ENDS.  The ring WRAPS (hi_chain_build_list), so the
     * probe laps it many times inside one window and each lap needs the lines
     * written again -- the probe's own copy from the previous lap is still
     * valid otherwise, and a re-visit would be a self-hit instead of a
     * forward.  The sweeper therefore counts c upward without a bound and
     * takes c modulo the block count when it computes addresses: the cursor,
     * the lead window and the admission test all stay MONOTONE, which is what
     * keeps hi_ahead_admit() and the G2 late-block check correct across laps.
     *
     * The caller must publish a MONOTONE cur_block for the same reason -- the
     * probe's is (lines consumed / @list_block), never taken modulo. */
    volatile uint64_t *const *list;
    uint64_t                  list_lines;   /* entries; multiple of the block */
    uint64_t                  list_block;   /* entries per block              */
} hi_interf_cfg_t;

typedef struct {
    uint64_t iters;          /* paced: op+flush count.  ahead: lines touched  */
    uint64_t skipped;        /* behind: draws where the window was empty      */
    uint64_t covered_lines;  /* ahead: lines in blocks that completed in time */
    uint64_t overruns;       /* ahead: blocks the victim reached first        */
    uint64_t done_block;     /* ahead: highest completed block, MIN over the
                              * sweepers -- so it is the block index every
                              * sweeper is done with, not just the fastest    */
} hi_interf_counts_t;

/* Opaque; defined in hi_interf.c.  The pool object itself is complete so a
 * caller can DECLARE one by value (on the stack, or inside its own context
 * struct), but a live pool must never be COPIED OR MOVED: every worker holds
 * &pool.cfg and pool.ctl, so a copy leaves the threads pointing at the
 * original and the two views of the pool drift apart.  Pass it by pointer. */
struct hi_interf_ctl;
struct hi_interf_worker;

typedef struct {
    hi_interf_cfg_t          cfg;      /* shallow copy: the caller keeps owning
                                        * cpus[], the buffers and cur_block,
                                        * and they must outlive the pool      */
    struct hi_interf_ctl    *ctl;
    struct hi_interf_worker *w;
    int                      nthreads;
    int                      nsweep;   /* ahead: active sweepers; else 0      */
    int                      running;
} hi_interf_pool_t;

/* Spawn nthreads workers, all PARKED, and return 0.  Returns -1 (nothing
 * left running, nothing allocated) on a bad config, an allocation or
 * pthread_create failure, or -- with cfg->pin_freq -- if any worker failed to
 * pin its cpu.  With pin_freq the workers also ramp to their top P-state
 * before reporting ready, which takes up to ~6 s per pool and requires
 * host_timer_calibrate() to have run in main() (plat_cpu.h (a)). */
int  hi_interf_start(hi_interf_pool_t *p, const hi_interf_cfg_t *cfg);

/* Clear the counters and release the workers for one cell.  target_gib_s < 0
 * = unpaced (full throttle), == 0 = stay parked, > 0 = wave-paced at that
 * aggregate rate: period_ns = chunk_bytes * nthreads * 1e9 / target_bps.
 * ahead_* ignores the rate entirely (it is slaved to cur_block).  Must be
 * called with the workers parked. */
void hi_interf_release(hi_interf_pool_t *p, double target_gib_s);

/* Drop go and wait (up to 5 s) until every worker is back at its park spin.
 * Returns 0 when every worker is parked -- only then are the counters stable
 * and the cell's numbers usable -- and -1 on timeout, which is also reported
 * on stderr.  A caller that records the cell should set HI_GATE_PARK_TIMEOUT
 * (hi_plan.h) on -1 rather than publish counters that are still moving. */
int hi_interf_park(hi_interf_pool_t *p);

/* Join every worker and free the pool.  Idempotent.  See invariant 2. */
void hi_interf_stop(hi_interf_pool_t *p);

/* Sum the per-thread counters into *out (done_block is a min over sweepers).
 * Safe to call while the pool runs -- each counter is a single aligned u64
 * written by its owning thread -- but only STABLE once park returned 0.
 * A live snapshot is also self-consistent in the one direction a drain poll
 * needs: done_block is read FIRST, and a sweeper publishes covered before
 * done_block, so a snapshot showing done_block == N always carries the
 * covered_lines of block N as well, never a value from before it. */
void hi_interf_snap(hi_interf_pool_t *p, hi_interf_counts_t *out);

/* The block index EVERY sweeper is already past, read LIVE -- the same MIN
 * hi_interf_snap() puts in counts.done_block, without the rest of the
 * snapshot.  Returns 0 for a non-ahead or non-running pool, which reads as
 * "nothing swept yet" and is the safe answer for both callers.
 *
 * It exists so the party the sweep is slaved to can check, at each block
 * boundary it crosses, that the sweep of THAT block finished first (path1 v3
 * gate G2).  The sweeper's own `overruns` cannot answer that: it is counted
 * from the sweeper's side and only for blocks the sweeper actually reached,
 * so a sweeper that never got to block c at all leaves no record of it.
 * Cheap enough for a per-block call -- nsweep aligned u64 loads -- and NOT
 * for a per-line one. */
uint64_t hi_interf_done_block_now(const hi_interf_pool_t *p);

#endif
