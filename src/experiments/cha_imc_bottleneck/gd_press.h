/**
 * File: src/experiments/cha_imc_bottleneck/gd_press.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.3.
 *   Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §4, §5.
 *
 *   THE PRESSURE POOL: N pinned workers, each reading its OWN disjoint scatter
 *   list at most once per line, paced per ISSUE rather than per wave.
 *
 *   WHY NOT hi_interf / hip_* / hbl_* / hi_pair. All four existing pools are
 *   WAVE-DEADLINE pacers: the burst is chunk_bytes x nworkers and only the
 *   period moves. ds §3.3 asks for the opposite ("pacer 按 issue/completion,
 *   而不是 sleep 后突发"), and the burst-granularity trap is on record -- a
 *   256-line chunk at a fixed rate invalidates a small victim ring whole and
 *   then leaves it alone, so the victim's p50 never sees the conflict.
 *   Here the token is @group lines (default 8 = 512 B) and the deadline is
 *   per worker, so the offered load is smooth at the microsecond scale.
 *
 *   AT MOST ONCE PER LINE. A worker walks its slice forward and never wraps.
 *   Running out is STARVATION, not a wrap: the worker switches to ballast and
 *   raises gd_press_starved(), and the cell's G_NO_REUSE fires. A second touch
 *   would be a hit in the worker's own cache -- it moves no bytes but inflates
 *   the achieved GiB/s that IS the figure's x axis.
 *
 *   BALLAST IS NOT PARKING. The matched-solo windows run the SAME worker
 *   threads on the SAME cores, executing a register-only loop that touches no
 *   memory. Letting the cores go idle instead would raise the probe core's
 *   turbo bin and put that difference straight into delta_p50_ns -- measured
 *   on this machine at 2.3 ns on a 67 ns access, with the ramp floor moving
 *   21 -> 24 ns. Mode GD_PRESS_BALLAST is that loop.
 *
 *   EVERY WORKER HAS ITS OWN SINK. A file-scope sink RMW'd by every worker is
 *   one cache line hit once per swept line; on 2026-08-27 that landed 34.1 M
 *   inserts/s on a control CHA and no gate fired.
 *
 *   TEARDOWN IS go = 0 FIRST, THEN stop = 1 -- a worker only tests stop from
 *   its park spin, so setting stop while go is 1 hangs the join.
 */

#ifndef GD_PRESS_H
#define GD_PRESS_H

#include <stdint.h>

#include "gd_pool.h"

typedef enum {
    GD_PRESS_BALLAST = 0,   /* register-only loop; touches no memory        */
    GD_PRESS_READ    = 1    /* paced cold reads over the worker's slice     */
} gd_press_mode_t;

typedef struct {
    int        nworker;
    const int *cpus;        /* nworker requester-socket cpu ids; borrowed    */
    int        group;       /* lines issued back to back per token; 0 -> 8   */
    int        pin_freq;    /* 1 = plat_cpu_pin_and_ramp, 0 = bare pin (test)*/
    int        prefetch_off;/* 1 = plat_cpu_prefetch_off on each worker cpu  */
} gd_press_cfg_t;

typedef struct gd_press gd_press_t;

/* Spawn @cfg->nworker workers, all PARKED. Returns 0, or -1 with nothing
 * running on a bad config, an allocation failure, or a failed pin. With
 * pin_freq the workers also ramp, which needs host_timer_calibrate() to have
 * run in main() and takes up to ~6 s for the pool. */
int gd_press_start(gd_press_t **out, const gd_press_cfg_t *cfg);

/**
 * gd_press_arm - configure ONE window. Must be called with the workers parked.
 *
 * @per_worker: @nworker slices, one per worker; ignored in BALLAST mode and
 *              may be NULL there.
 * @mode:       GD_PRESS_READ or GD_PRESS_BALLAST.
 * @target_bps: bytes per second for the WHOLE pool.
 *                 < 0  unpaced (full throttle)
 *                == 0  refused in READ mode -- use BALLAST, which is what
 *                      "parked" means here (see the header note)
 *                 > 0  paced; each worker gets target_bps / nworker
 *
 * Clears the per-window counters. Returns 0 / -1.
 */
int gd_press_arm(gd_press_t *p, const gd_slice_t *per_worker,
                 gd_press_mode_t mode, double target_bps);

/* Release the workers. Returns immediately; the workers start within a few
 * hundred nanoseconds. */
void gd_press_go(gd_press_t *p);

/* Drop go and wait (up to 5 s) for every worker to be back in its park spin.
 * Returns 0 when all parked -- only then are the counters stable -- and -1 on
 * timeout, which the caller must turn into a voided cell rather than a
 * published number. */
int gd_press_end(gd_press_t *p);

/* Counters of the LAST window. Stable only after gd_press_end() returned 0. */
uint64_t gd_press_lines(const gd_press_t *p);    /* lines actually read      */
uint64_t gd_press_bytes(const gd_press_t *p);    /* lines * 64               */
uint64_t gd_press_ns(const gd_press_t *p);       /* max worker active span   */
int      gd_press_starved(const gd_press_t *p);  /* any worker ran out       */
int      gd_press_pin_err(const gd_press_t *p);

/* Join every worker and free. Idempotent, NULL-safe. */
void gd_press_quit(gd_press_t *p);

#endif /* GD_PRESS_H */
