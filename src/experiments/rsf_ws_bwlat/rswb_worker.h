/**
 * File: src/experiments/rsf_ws_bwlat/rswb_worker.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md §3.3, §3.4, §3.5.
 *   Execution plan: doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md Task 4.
 *
 *   THE STEADY-STATE WORKER POOL: N pinned workers, each walking its OWN
 *   disjoint shard of the active window in an affine permutation, epoch after
 *   epoch, paced per ISSUE rather than per wave.
 *
 *   THE SHAPE IS src/experiments/cha_imc_bottleneck/gd_press.{c,h} -- the park
 *   spin, the ready/parked handshake, the `go = 0` then `stop = 1` teardown,
 *   the per-worker fixed-point TSC deadline that REBASES instead of banking
 *   debt, and the per-worker sink on its own cache line. Reusing that shape is
 *   deliberate: "the workers are parked" then means the same thing in both
 *   experiments. FOUR THINGS ARE DIFFERENT, and each one is required by this
 *   ds rather than a preference.
 *
 *   (1) THIS POOL WRAPS, AND THAT IS THE MEASUREMENT. In gd_press a second
 *       read of a line is a bug (it moves no bytes but still counts as an op).
 *       Here the working set is walked over and over -- that IS what
 *       "steady-state working set" means (ds §3.2). So there is no starvation
 *       flag; instead the pool counts COMPLETE epochs and, separately, the
 *       ops of the unfinished last epoch. G_COVERAGE and G_STEADY read those
 *       two numbers, and ds §5.4 requires the partial epoch to be recorded
 *       apart from the complete ones rather than folded in.
 *
 *   (2) THERE IS A WRITE MODE. ds §3.5: an ordinary write-back TEMPORAL store
 *       at line offset RSWB_STORE_OFF (32). It must NOT load the target line
 *       first, and it must NOT be an NT store -- an NT store does not
 *       allocate, so it would not put the line in the caching socket's cache
 *       and the RSF would have nothing to track. Offset 0 is reserved for
 *       read-chain/debug metadata. The payload carries the epoch and the
 *       worker id so the cleanup pass can prove the last store landed.
 *
 *   (3) ONE WORKER ALSO SAMPLES. The `sample_worker` inserts a SERIALIZED
 *       timing sample every `sample_period_ops` operations -- an ordered load
 *       for read, a store plus mfence for write. The samples land in a
 *       PRE-FAULTED array in measurement order. Pre-faulting is not tidiness:
 *       a cold output array makes the first samples measure their own page
 *       faults, which is on record in this repo as a ~6 % floor that looked
 *       like a real effect.
 *
 *   (4) THE POOL PUBLISHES A RUNNING OP COUNT. The controller samples it on a
 *       100 ms bin while the window is open, so `rate_bin_cv` can show that
 *       the window was a steady load and not one burst and a silence. Reading
 *       it is one relaxed load per worker and touches no worker's own line.
 *
 *   BALLAST IS NOT PARKING. The matched IDLE/ambient window runs the SAME
 *   threads on the SAME cores in a register-only loop that touches no memory.
 *   Letting the cores idle instead raises the sampling core's turbo bin, and
 *   that difference lands straight in the latency being compared.
 *
 *   ALL PERMUTATION, SHARD, PACING AND PAYLOAD ARITHMETIC COMES FROM
 *   rswb_plan.h. There is deliberately no second copy here: the unit test
 *   proves the walk covers every line exactly once, and that proof is only
 *   about the code that actually runs if there is one expression.
 */

#ifndef RSWB_WORKER_H
#define RSWB_WORKER_H

#include <stdint.h>

#include "rswb_plan.h"

typedef enum {
    RSWB_WK_BALLAST = 0,   /* register-only loop; touches no memory        */
    RSWB_WK_RUN     = 1    /* the paced permutation walk over the shard    */
} rswb_wk_mode_t;

typedef struct {
    int   nworker;
    const int *cpus;          /* @nworker requester-socket cpus; borrowed   */
    int   sample_worker;      /* index into cpus[]; -1 disables sampling    */
    int   batch;              /* pacing token in lines; 0 -> 8              */
    long  sample_period_ops;  /* serialized sample every N ops              */
    long  sample_cap;         /* pre-allocated sample slots per window      */
    int   pin_freq;           /* 1 = plat_cpu_pin_and_ramp; 0 = bare pin    */
    int   prefetch_off;       /* 1 = plat_cpu_prefetch_off on each cpu      */
} rswb_worker_cfg_t;

/* ONE worker's window assignment. The walk is over the ACTIVE WINDOW, which
 * is a seed-rotated subset of the 32 MB buffer -- never permanently the low
 * address prefix (ds §3.2). Active line j maps to buffer line
 * (active_base + j) mod buf_lines, so the window wraps the buffer at most
 * once and the mapping is one add and one conditional subtract. */
typedef struct {
    void        *buf_base;    /* VA of buffer line 0                        */
    long         buf_lines;   /* lines in the 32 MB buffer                  */
    long         active_base; /* seed-rotated start line of the window      */
    rswb_shard_t sh;          /* this worker's [first, first+n) in ACTIVE space */
    /* WHICH shard this is, in the split's own numbering. It is NOT always
     * the worker index: `--shard-rotate R` gives worker i the shard
     * (i + R) mod nworker, which is how ds rev 2 §4.5 asks whether the
     * fast/slow fate follows the shard's addresses or the CPU. The raw
     * per-worker file writes this beside `cpu`, and without both columns the
     * discriminator cannot be run offline at all. */
    int          shard_id;
    long         perm_a, perm_b;
    uint32_t     epoch0;      /* first epoch id, for the write payload      */
    uint64_t     epoch_seed;  /* derived per epoch to re-draw (a, b)        */
} rswb_slice_t;

typedef struct rswb_worker rswb_worker_t;

/* Spawn @cfg->nworker workers, all PARKED. Returns 0, or -1 with nothing
 * running on a bad config, an allocation failure or a failed pin. With
 * pin_freq the workers also ramp, which needs host_timer_calibrate() to have
 * run in main() and costs up to ~6 s for the pool. */
int  rswb_worker_start(rswb_worker_t **out, const rswb_worker_cfg_t *cfg);

/**
 * rswb_worker_arm - configure ONE window. Call with the workers parked.
 *
 * @per_worker:    @nworker slices; ignored (may be NULL) in BALLAST mode.
 * @mode:          RSWB_WK_RUN or RSWB_WK_BALLAST.
 * @op:            read or write; ignored in BALLAST mode.
 * @target_ops_s:  ops/s for the WHOLE POOL.
 *                   < 0  unpaced (full throttle)
 *                  == 0  REFUSED in RUN mode -- "no traffic" is BALLAST, and
 *                        a silently-zero rate would look like a measured
 *                        floor rather than a configuration mistake
 *                   > 0  paced; each worker gets target_ops_s / nworker
 *
 * Clears the per-window counters and pre-faults THIS WINDOW'S SAMPLER's array
 * -- not every worker's. Since the sampler rotates, most workers eventually
 * own one, and clearing all of them here would touch ~11 MB between the warm
 * phase and the WORK window and evict the working set that warm just built.
 * Returns 0 / -1.
 */
int  rswb_worker_arm(rswb_worker_t *p, const rswb_slice_t *per_worker,
                     rswb_wk_mode_t mode, rswb_op_t op, double target_ops_s);

/**
 * rswb_worker_set_credit - arm the epoch-lead credit (ds rev 2 §4.4).
 *
 * @epoch_group:   publish progress every this many complete epochs
 * @lead_max:      groups a worker may lead the pool's SLOWEST by; <= 0 off
 *
 * THIS IS WHAT MAKES `balanced_unpaced` DIFFERENT FROM `unpaced`, and it is
 * the reason the published bandwidth means what its x axis says. With the
 * credit off, a worker whose shard still has its tracking entry walks that
 * shard tens of times while a worker that lost its entry walks its own once
 * -- `sum(ops)/t` is then a real work-conserving rate over a working set that
 * was never uniformly swept. With the credit on, a worker that reaches its
 * lead runs REGISTER-ONLY BALLAST until the pool catches up. Ballast, not a
 * pause and not more of its own shard: touching the shard again while
 * waiting would keep the very reuse pressure the credit exists to equalise.
 *
 * Call with the workers parked. Set before rswb_worker_arm(); the setting
 * persists across windows until changed. lead_max <= 0 restores plain
 * free-running behaviour, which is what every paced mode and the `unpaced`
 * diagnostic use.
 */
void rswb_worker_set_credit(rswb_worker_t *p, int epoch_group, int lead_max);

/**
 * rswb_worker_set_sampling - turn the serialized sampler on or off.
 *
 * ds rev 2 §3.5: a BANDWIDTH cell runs with it off. The sampler is a fixed
 * core inserting an ordered load every `sample_period_ops`, which makes it
 * the pool's slowest worker almost by construction -- and the pool's slowest
 * worker is the DENOMINATOR of the max/min spread the split gate reads. At
 * 22 MB that spread was 1.27-1.33 against a 1.25 ceiling, so with the sampler
 * left on the instrument was setting its own gate.
 *
 * Takes effect at the next rswb_worker_arm(); call with the workers parked.
 */
void rswb_worker_set_sampling(rswb_worker_t *p, int on);

/**
 * rswb_worker_set_sample_worker - move the sampler to worker @idx.
 *
 * 2026-08-29 queue-load patch §3.3: `B-relative` rotates the sampler with
 * (rep + queue_row + rung) so the campaign does not read every latency number
 * off ONE shard. Before that patch the index was frozen at
 * rswb_worker_start(), because only the sampler had a sample array; this
 * allocates and PRE-FAULTS one for @idx the first time it is asked for.
 *
 * Call with the workers parked, BEFORE rswb_worker_arm(); it takes effect at
 * that arm and persists until changed. @idx < 0 disables sampling entirely.
 * Returns 0, or -1 on a bad index or a failed allocation -- which the caller
 * must turn into a refused cell, never a silently unsampled one.
 *
 * A/C and `B-common` never call it: their sampler stays where
 * rswb_worker_start() put it.
 */
int  rswb_worker_set_sample_worker(rswb_worker_t *p, int idx);

/* ---- the two-phase start barrier ---------------------------------------
 *
 * A window starts in TWO steps, and they are separate calls because the
 * caller has to put the shutter and the clock BETWEEN them.
 *
 *   rswb_worker_arrive(p)   bring every worker to the starting line and wait
 *                           until all of them are there. A worker that has
 *                           arrived has executed NO operation yet.
 *   -- caller opens the PMON shutter and takes t0 here --
 *   rswb_worker_release(p)  release them.
 *
 * WHY IT IS TWO PHASES AND NOT ONE. The single-call version waited for
 * `running == n`, but a worker incremented that counter and then began
 * issuing immediately -- so a worker released early did operations that
 * landed in `completed_ops` and inside an already-open shutter while sitting
 * OUTSIDE the [t0, t1) the achieved rate is divided by. The skew is small
 * when the scheduler is kind and unbounded when it is not, which is the worst
 * kind of measurement error: invisible until it matters.
 *
 * arrive() returns 0, or -1 if the pool did not reach the line within 5 s --
 * which the caller must turn into a voided cell, because a window some
 * workers did not join is not a measurement of the socket aggregate. */
int  rswb_worker_arrive(rswb_worker_t *p);
void rswb_worker_release(rswb_worker_t *p);

/* 1 iff every worker is at the line with a ZERO operation count. The barrier's
 * own acceptance check, called between arrive() and start(). */
int  rswb_worker_at_line_clean(const rswb_worker_t *p);

/* The pool's running op total. Safe to call WHILE the window is open -- it is
 * one relaxed load per worker and touches no worker's own cache line. This is
 * what the 100 ms rate bins are sampled from. */
uint64_t rswb_worker_ops(const rswb_worker_t *p);
/* The pool's running COMPLETE-epoch minimum, also safe while open: the window
 * length condition "at least 8 complete epochs" is checked against it. */
int      rswb_worker_min_epochs_live(const rswb_worker_t *p);

/**
 * rswb_worker_uniform_ops_live - min_i(ops_i / n_i) * active_lines, live.
 *
 * The UNIFORM-PROGRESS counterpart of rswb_worker_ops(), and the quantity ds
 * rev 2 §4.4 requires G_RATE's 100 ms bins to be taken from.
 *
 * WHY THE SUM WILL NOT DO UNDER THE CREDIT. A worker held inside its epoch
 * lead runs ballast and contributes NO operations while it waits, so
 * `sum(ops)` sampled on a 100 ms bin is bursty BY CONSTRUCTION -- that is what
 * the credit does. Gating a credit-bounded window on it penalises the mode for
 * working. The uniform progress advances smoothly for the same reason: it is
 * the slowest shard's rate, and the credit is what keeps the pool near it.
 *
 * Safe while the window is open: one relaxed load per worker, exactly like
 * rswb_worker_ops(), and each shard's line count is fixed at arm time. The
 * arithmetic is rswb_uniform_progress_ops()'s -- there is deliberately no
 * second expression for it.
 */
double   rswb_worker_uniform_ops_live(const rswb_worker_t *p);

/* Drop go and wait (up to 10 s) for every worker to be back in its park spin.
 * Returns 0 when all parked -- only then are the counters stable -- and -1 on
 * timeout, which the caller must turn into a voided cell, never a number. */
int  rswb_worker_end(rswb_worker_t *p);

/* Counters of the LAST window. Stable only after rswb_worker_end() == 0. */
uint64_t rswb_worker_completed(const rswb_worker_t *p);
/* The MINIMUM complete-epoch count over the workers: an epoch of the WORKING
 * SET is only complete when every shard's is. */
int      rswb_worker_min_epochs(const rswb_worker_t *p);
/* Ops of the unfinished last epoch, summed. Recorded separately from the
 * complete epochs and never folded into the coverage judgement (ds §5.4). */
uint64_t rswb_worker_partial_ops(const rswb_worker_t *p);
/* The pool's active span in ns: the widest worker start-to-stop interval. */
uint64_t rswb_worker_ns(const rswb_worker_t *p);
/* The sample vector in MEASUREMENT ORDER, in TSC ticks. NULL when sampling
 * was disabled; *@n receives the count (which may be the cap). */
const uint64_t *rswb_worker_samples(const rswb_worker_t *p, long *n);
/* 1 when the sample array filled up and later samples were dropped. A capped
 * vector is still a valid distribution but is NOT the whole window, so the
 * caller records it rather than quietly publishing a truncated tail. */
int      rswb_worker_samples_capped(const rswb_worker_t *p);
/* ONE worker's window counters, for the per-worker balance audit. The pool's
 * `measure_epochs` is a MINIMUM over workers, so a single lagging worker
 * silently drags it down while `achieved_mops` -- a sum -- stays high. When
 * those two disagree, this is what says which worker is behind. */
typedef struct {
    int      cpu;
    int      shard_id;      /* the shard walked, NOT the worker index      */
    long     shard_lines;   /* its line count, for uniform-progress math   */
    uint64_t ops;
    int      epochs;
    long     nsample;
    /* THE SPLIT IS A RATE, NOT AN OP COUNT (ds rev 2 §7). Under the credit
     * every worker ends the window with nearly the same `ops`; what differs
     * is how long each was allowed to run. `busy_ns` EXCLUDES the credit
     * ballast, so `ops / busy_ns` is the worker's service rate either way and
     * one classification works in both modes. */
    uint64_t busy_ns, wait_ns;
    /* The worst lead this worker resumed at, in epoch groups. By the credit's
     * own contract it can never exceed @lead_max, so a value that does is an
     * assertion failure in the credit loop rather than a property of the
     * machine -- G_POOL_SPLIT carries it so a broken loop cannot publish. */
    int      lead_worst;
} rswb_wstat_t;

/* Returns 0, or -1 for an out-of-range index. */
int  rswb_worker_stat(const rswb_worker_t *p, int i, rswb_wstat_t *out);

/* Non-zero when any worker's pin or ramp failed. */
int      rswb_worker_pin_err(const rswb_worker_t *p);
/* The WORST (highest) ramp bracket floor over the pool, in TSC ticks. 0 when
 * pin_freq was off. G_FREQ compares host_tsc_to_ns() of this against
 * PLAT_CPU_TURBO_FLOOR_NS. */
uint64_t rswb_worker_worst_ramp(const rswb_worker_t *p);

/* Join every worker and free. Idempotent, NULL-safe. */
void rswb_worker_quit(rswb_worker_t *p);

#endif /* RSWB_WORKER_H */
