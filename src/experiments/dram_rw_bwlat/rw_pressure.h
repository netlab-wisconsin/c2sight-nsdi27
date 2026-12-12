/**
 * File: src/experiments/dram_rw_bwlat/rw_pressure.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md §3.3, §3.5.
 *   Execution plan: same date, Task 4.
 *
 *   THE HOST PRESSURE POOL: N pinned workers, each walking its OWN disjoint
 *   line list at most once, issue-paced to an absolute bytes/s target, in one
 *   of three modes -- BALLAST, READ, or full-line NT WRITE.
 *
 *   WHY ONE ACTOR FOR BOTH DIRECTIONS. The read panel and the write panel are
 *   compared to each other. If READ came from gd_press.c and WRITE from a new
 *   pool, every difference between the two pools' thread scaffolding, park
 *   protocol and ballast loop would sit inside that comparison with nothing
 *   naming it. One actor, one set of workers, one ballast, one pacer; the mode
 *   is the only thing that changes between the two panels.
 *
 *   WHY NOT EXTEND gd_press.c. It is compiled into the FROZEN dram_bwlat
 *   campaign binary, and its achieved GB/s IS that campaign's published x
 *   axis. Adding a mode is behaviour-neutral, but enabling AVX2 on its
 *   directory to get the NT kernel is not: gcc may auto-vectorise
 *   gd_press_issue()'s four-accumulator load loop into 256-bit loads and
 *   change the read actor's issue pattern. The pacer they now share was moved
 *   DOWN to L0 (include/platform/plat_pace.h) instead, which is additive.
 *
 *   THIS POOL WRAPS, AND gd_press's "AT MOST ONCE PER LINE" RULE DOES NOT
 *   APPLY HERE. That rule exists because gd_press's achieved GiB/s IS its
 *   figure's x axis, so a second touch that hits in cache would inflate the x
 *   of a point without moving any bytes. This experiment's x comes from a
 *   MEMORY-SIDE COUNTER (ds §2): a cache hit contributes nothing to it, so a
 *   wrap cannot inflate x -- it can only make the OFFERED rate exceed the
 *   achieved one, which is what G_MEDIA_MISS measures and publishes.
 *
 *   The wrap is also necessary: at a 1 GiB arena and a 20 GB/s target, one
 *   non-wrapping pass lasts 50 ms, far too short for a stable window. The
 *   pressure working set (order 1 GiB) is an order of magnitude past this
 *   host's 120 MiB LLC, so a wrapped read is overwhelmingly still a miss, and
 *   a wrapped full-line NT store never involves a cache at all.
 *
 *   rw_press_wraps() reports how many times the pool went round, and
 *   rw_press_bytes() / the counter's own bytes is published per cell.
 *
 *   BALLAST IS NOT PARKING. The matched-solo windows run the SAME threads on
 *   the SAME cores in a register-only loop. Letting the cores idle instead
 *   raises the probe core's turbo bin and puts that straight into
 *   delta_latency_ns -- measured on this rig at 2.3 ns on a 67 ns access.
 *
 *   THE WRITE MODE DESTROYS ITS SLICE'S CONTENTS. rw_press_prepare() zeroes
 *   and rewrites every line. A bucket that has been written can never serve as
 *   a chase pool again without a rebuild, because the chain pointers at offset
 *   0 are gone. In this experiment the probe and pressure buckets are disjoint
 *   by construction, so it is safe -- but do not reuse a written slice for a
 *   probe.
 *
 *   TEARDOWN IS go = 0 FIRST, THEN stop = 1: a worker only tests stop from its
 *   park spin, so setting stop while go is 1 hangs the join.
 */

#ifndef RW_PRESSURE_H
#define RW_PRESSURE_H

#include <stdint.h>

#include "../cha_imc_bottleneck/gd_pool.h"   /* gd_slice_t */

/* One handed-out sub-pool. THE SIBLING'S TYPE, not a look-alike: db_pool hands
 * out gd_slice_t, gd_probe_build() takes gd_slice_t, and this pool consumes
 * them. Until 2026-09-01 this was a separate struct with a comment claiming
 * layout compatibility that nothing asserted, and the one caller copied it
 * member by member anyway. A typedef cannot drift. */
typedef gd_slice_t rw_slice_t;

typedef enum {
    RW_PRESS_BALLAST  = 0,  /* register-only loop; ZERO media requests       */
    RW_PRESS_READ     = 1,  /* one cold volatile load per line               */
    RW_PRESS_WRITE_NT = 2   /* full-line NT store: 2 x _mm256_stream_si256   */
} rw_press_mode_t;

const char *rw_press_mode_name(rw_press_mode_t m);

/* Lines per pacing token when the caller does not choose. 8 lines = 512 B.
 * The predecessor measured the token size to be a FIRST-ORDER term near
 * saturation (8 lines capped the pool at 24.05 GB/s where 32 reached 30.26,
 * and 64 reached the same rate at +56 ns more added latency), so it is frozen
 * per campaign and recorded in the manifest -- a different token is a
 * different curve, not a tuning detail. */
#define RW_PRESS_GROUP_DEF 8

/* Ceiling on the WRITE token.
 *
 * RAISED 8 -> 64 ON 2026-09-01, and the old reasoning is what changed, not the
 * tolerance. The 8 came from "one write-combining buffer per line of a token,
 * inside SPR's ~10-12 per core". That count only bounds the group if the lines
 * of a token were being filled CONCURRENTLY -- and they are not:
 * rw_nt_group() walks the lines in order and rw_nt_line() finishes each one
 * with two consecutive 32 B stream stores, so exactly one buffer is open at a
 * time and it drains as a full-line burst before the next line starts. The
 * cap that does matter is the one this experiment cannot afford to trip: the
 * read and the write panel must use the SAME token size, or their two ladders
 * are paced differently and H1's read-vs-write knee comparison compares the
 * pacer instead of the memory (ds §4 Phase 0, which measures the write ceiling
 * at group 8 and 32 as a pre-registered control). 64 is above any token this
 * campaign uses and still refuses an absurd one. */
#define RW_PRESS_GROUP_WR_MAX 64

typedef struct {
    int        nworker;
    const int *cpus;          /* nworker cpu ids; borrowed                  */
    int        group;         /* lines per token; 0 -> RW_PRESS_GROUP_DEF   */
    int        pin_freq;      /* 1 = plat_cpu_pin_and_ramp                  */
    int        prefetch_off;  /* 1 = plat_cpu_prefetch_off on each worker   */
    uint64_t   wr_pattern;    /* the 64-bit lane the NT store broadcasts    */
    int        no_wrap;       /* 1 = stop at the end of the slice instead of
                               * wrapping. THE CAMPAIGN SETS 1 (ds §3.4):
                               * a second touch of a line hits the worker's
                               * own cache on the read arm and desynchronises
                               * the pacer's byte account on the write arm,
                               * and both inflate the offered rate that
                               * G_RATE judges. Running out is starvation,
                               * which voids the cell -- it is not a wrap.  */
} rw_press_cfg_t;

typedef struct rw_press rw_press_t;

/* Spawn @cfg->nworker workers, all PARKED. Returns 0, or -1 with nothing
 * running. With pin_freq the workers also ramp, which needs
 * host_timer_calibrate() to have run and takes a few seconds for the pool. */
int rw_press_start(rw_press_t **out, const rw_press_cfg_t *cfg);

/**
 * rw_press_prepare - fault, pattern and flush a slice that WRITE mode will use.
 *
 * SETUP, AND IT IS OUTSIDE THE WORK WINDOW BY CONSTRUCTION (ds §3.3). Faults
 * every page, writes @wr_pattern into every line, then CLFLUSHes -- flush
 * LAST. The flush is not tidiness for a write actor: an NT store to a line
 * that is dirty in some cache does not bypass coherence, it forces a
 * writeback, which puts READ traffic in a window whose whole x axis is a
 * direction.
 *
 * REFUSES a slice with any line not 64 B aligned, rather than rounding down: a
 * rounded address is a DIFFERENT line than the pool classified, and
 * _mm256_stream_si256 faults on the misaligned one anyway.
 *
 * Must run with the workers parked and the PMON shutter closed. Returns 0/-1.
 */
int rw_press_prepare(const rw_slice_t *whole, uint64_t wr_pattern);

/**
 * rw_press_arm - configure ONE window. The workers must be parked.
 *
 * @per_worker: @nworker slices; ignored and may be NULL in BALLAST.
 * @target_bps: bytes/s for the WHOLE pool.
 *                 <  0  unpaced (full throttle)
 *                 == 0  REFUSED in READ and WRITE_NT. "No traffic" is
 *                       BALLAST; a silently-zero rate produces a window with
 *                       no traffic AND no busy core, which is an
 *                       idle-neighbour turbo artifact wearing a
 *                       measurement's clothes.
 *                 >  0  paced; each worker gets target_bps / nworker
 *
 * Clears the per-window counters. Returns 0/-1.
 */
int rw_press_arm(rw_press_t *p, const rw_slice_t *per_worker,
                 rw_press_mode_t mode, double target_bps);

void rw_press_go(rw_press_t *p);   /* release the workers                   */
int  rw_press_end(rw_press_t *p);  /* go=0 then wait; -1 = void the cell    */

/* Counters of the LAST window. Stable only after rw_press_end() == 0. */
uint64_t rw_press_lines(const rw_press_t *p);
/* lines * 64. AN IDENTITY, NEVER THE FIGURE'S x. ds §2 and §5.2 G_MEDIA_DIR:
 * the x axis comes from a memory-side counter, never from ops x 64. This
 * number exists to prove the actor ran, and to be compared AGAINST the
 * counter -- a large gap between them is itself the finding. */
uint64_t rw_press_bytes(const rw_press_t *p);
uint64_t rw_press_ns(const rw_press_t *p);        /* widest worker span     */
int      rw_press_starved(const rw_press_t *p);   /* no_wrap: ran off a slice */
uint64_t rw_press_wraps(const rw_press_t *p);     /* times the pool went round*/
int      rw_press_align_err(const rw_press_t *p);
int      rw_press_pin_err(const rw_press_t *p);
rw_press_mode_t rw_press_mode(const rw_press_t *p);  /* what actually ran   */
int      rw_press_group(const rw_press_t *p);
double   rw_press_ticks_per_op(const rw_press_t *p);

void rw_press_quit(rw_press_t *p);

#endif /* RW_PRESSURE_H */
