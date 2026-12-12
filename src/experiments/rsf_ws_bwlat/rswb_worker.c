/**
 * File: src/experiments/rsf_ws_bwlat/rswb_worker.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The steady-state worker pool. Contract, the four differences from
 *   gd_press, and the reason the arithmetic lives in rswb_plan.c are all in
 *   rswb_worker.h. Design spec:
 *   doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md §3.3-3.5.
 *
 *   THE PACER IS FIXED POINT AND IT DOES NOT BANK DEBT. The deadline is kept
 *   as (epoch_tsc, due_q16) rather than as a double, because this box has
 *   been up for weeks: a TSC value is already ~1e16 ticks and a double's
 *   53-bit mantissa cannot hold one exactly, which would quantise a 50 ns
 *   token to nothing. When a worker falls behind by more than one token -- a
 *   preemption, an SMI, a slow HDM window -- the epoch is REBASED instead of
 *   letting the debt accumulate: a token bucket that banks its debt answers a
 *   stall with a catch-up BURST, and a burst is exactly the offered-load
 *   shape ds §3.4 exists to avoid. The lost operations show up as
 *   achieved < target, and G_RATE decides what to do about them.
 *
 *   THE PACING CLOCK IS A BARE __rdtsc(). No lfence, no rdtscp: this is a
 *   pacing clock, not a measurement bracket, and at ~50 ns per token a
 *   serialising read would be a large fraction of the thing being timed. The
 *   SAMPLES, by contrast, use host_tsc_begin/end -- which ARE the serialising
 *   bracket -- because a sample is a measurement.
 *
 *   THE PARK TIMEOUT IS WALL TIME on CLOCK_MONOTONIC, exactly as in the donor
 *   pool: L0's plat_timer.h carries the TSC path only, so this one static
 *   helper is not a duplicated L0 primitive.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <immintrin.h>

#include "platform/plat_cpu.h"
#include "platform/plat_timer.h"

#include "rswb_worker.h"

#define RSWB_PARK_TIMEOUT_S 10.0
/* Rebase the fixed-point epoch well before (tsc - epoch) << 16 could
 * overflow. 2^40 ticks is ~7 minutes at 2.4 GHz -- far longer than any
 * window, so in practice this fires once per window at most. */
#define RSWB_TSC_EPOCH_SPAN (1ULL << 40)

typedef struct rswb_wk {
    /* --- set once at start --- */
    int                 id;
    int                 cpu;
    int                 is_sampler;
    struct rswb_worker *pool;

    /* --- per window, written by the controller while parked --- */
    rswb_slice_t        slice;
    rswb_op_t           op;
    rswb_wk_mode_t      mode;
    uint64_t            tok_q16;      /* 0 = unpaced                        */
    int                 batch;
    long                sample_period;

    /* --- per window, written by the worker --- */
    _Atomic uint64_t    ops;          /* read live by the controller        */
    _Atomic int         epochs;       /* complete epochs, read live         */
    /* THE PUBLISHED GROUP COUNTER IS NOT HERE. It lives in the pool's own
     * cache-line-padded array -- see rswb_group_t. Putting it in this struct
     * next to `ops` was a FALSE-SHARING BUG: `ops` is stored every `batch`
     * operations, about every 16 ns, so every credit poll of another worker's
     * progress took a coherence miss caused by that worker's op counter and
     * not by any progress at all. On the controls it cost 22 % of throughput
     * at a 2 MB working set (2026-08-29), which is the whole reason the
     * credit looked unaffordable. */
    uint64_t            wait_ticks;   /* time held in credit ballast        */
    int                 lead_worst;   /* worst lead RESUMED at, in groups   */
    uint64_t            partial_ops;
    uint64_t            t_start, t_end;
    uint64_t            sink;
    uint64_t            ramp_floor;
    int                 pin_err;

    /* --- the sampler's own storage --- */
    uint64_t           *samp;
    long                nsamp;
    long                samp_cap;
    int                 samp_capped;

    pthread_t           th;
} __attribute__((aligned(64))) rswb_wk_t;

/* THE RELEASE IS A GENERATION COUNTER, NOT A LEVEL FLAG, AND THAT IS A BUG FIX.
 *
 * The obvious handshake -- a `go` flag the worker waits to see rise, then waits
 * to see fall -- has a LOST WAKEUP, and it cost this experiment a campaign
 * before it was found (2026-08-28). The worker used to increment `parked`
 * BEFORE observing `go == 0`, so rswb_worker_end() could see parked == n and
 * return while that worker was still spinning in `while (go)`. The controller
 * then armed the next window and set `go = 1` again -- and the worker, which
 * had never sampled the 0, stayed in its spin and SAT OUT THE WHOLE NEXT
 * WINDOW. Every cell here runs three windows back to back (warm, WORK, matched
 * IDLE), so the race fired constantly: a subset of workers contributed almost
 * no operations, `achieved_mops` (a SUM) stayed plausible, and the damage
 * showed up only as a 6x spread in per-worker ops that looked exactly like a
 * co-tenant on those cores.
 *
 * `gen` is incremented once per window and a worker runs the window whose
 * generation it has not yet seen. A counter cannot be missed the way an edge
 * can. `go` survives as the STOP flag the worker polls inside the window, and
 * `running` is what end() waits on.
 */
/* ONE PUBLISHED PROGRESS COUNTER PER WORKER, ONE PER CACHE LINE.
 * Written once every `epoch_group` complete epochs by its owner, read by every
 * other worker at its own group boundary. Because nothing else shares the
 * line, a poll hits in L1 until the owner actually publishes -- so the
 * coherence traffic is set by the PUBLISH rate, which the credit chooses, and
 * not by the poll rate or by the op counter. */
typedef struct {
    _Atomic uint64_t v;
    char             pad[64 - sizeof(_Atomic uint64_t)];
} __attribute__((aligned(64))) rswb_group_t;

struct rswb_worker {
    rswb_wk_t          *w;
    rswb_group_t       *grp;      /* @n padded counters; NULL when nworker 0 */
    int                 n;
    int                 sample_worker;
    long                sample_cap;
    _Atomic uint32_t    gen;      /* one increment per released window     */
    _Atomic uint32_t    start;    /* == gen once the window may begin      */
    _Atomic int         go;       /* 1 while the current window should run */
    _Atomic int         stop;
    _Atomic int         arrived;  /* workers at the starting line          */
    _Atomic int         running;  /* workers inside a window               */
    _Atomic int         ready;    /* workers that finished pin/ramp        */
    /* ds rev 2 §4.4's epoch-lead credit. Both zero -> plain free running,
     * which is what every paced mode and the `unpaced` diagnostic use. */
    int                 epoch_group;
    int                 lead_max;
    int                 sampling_on;   /* 1 = the sampler runs this window  */
};

/* ---- wall clock, for the park timeout only ------------------------------ */

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ---- the pacer ---------------------------------------------------------- */

typedef struct {
    uint64_t epoch_tsc;   /* the fixed-point base                           */
    uint64_t due_q16;     /* next token's deadline, q16 ticks past the base  */
    uint64_t tok_q16;     /* 0 = unpaced                                    */
} pacer_t;

static inline void pacer_init(pacer_t *p, uint64_t tok_q16)
{
    p->tok_q16   = tok_q16;
    p->epoch_tsc = __rdtsc();
    p->due_q16   = 0;
}

static inline void pacer_wait(pacer_t *p)
{
    if (!p->tok_q16) return;                 /* unpaced: no branch beyond this */
    p->due_q16 += p->tok_q16;

    uint64_t now = __rdtsc();
    uint64_t rel = now - p->epoch_tsc;
    if (rel >= RSWB_TSC_EPOCH_SPAN) {        /* keep (rel << 16) in range */
        p->epoch_tsc = now;
        p->due_q16   = (p->due_q16 > (rel << 16)) ? p->due_q16 - (rel << 16) : 0;
        rel = 0;
    }
    uint64_t now_q16 = rel << 16;

    if (now_q16 > p->due_q16 + p->tok_q16) {
        /* More than one token behind: REBASE. Banking the debt would answer a
         * stall with a catch-up burst. */
        p->due_q16 = now_q16;
        return;
    }
    while (now_q16 < p->due_q16) {
        now = __rdtsc();
        rel = now - p->epoch_tsc;
        if (rel >= RSWB_TSC_EPOCH_SPAN) break;
        now_q16 = rel << 16;
    }
}

/* ---- the walk ----------------------------------------------------------- */

/* Buffer line of ACTIVE line @j. The active window is a seed-rotated subset,
 * so it wraps the buffer at most once: one add and one conditional subtract,
 * never a modulo in the inner loop. */
static inline long buf_line_of(const rswb_slice_t *s, long j)
{
    long line = s->active_base + j;
    if (line >= s->buf_lines) line -= s->buf_lines;
    return line;
}

/* One serialized sample. host_tsc_begin/end is the lfence;rdtscp;lfence frame
 * -- do not hand-roll a second one (ds §3.5). */
static inline void take_sample(rswb_wk_t *w, volatile uint64_t *p, uint64_t pay)
{
    uint64_t t0 = host_tsc_begin();
    if (w->op == RSWB_OP_READ) {
        w->sink += *p;
        _mm_lfence();                 /* the load must retire inside the frame */
    } else {
        *(volatile uint64_t *)((char *)p + RSWB_STORE_OFF) = pay;
        _mm_mfence();                 /* store-completion, ds §3.5            */
    }
    const uint64_t dt = host_tsc_end(t0);
    if (w->nsamp < w->samp_cap) w->samp[w->nsamp++] = dt;
    else                        w->samp_capped = 1;
}

/* Register-only, and SHORT. It holds the core in the same active state a
 * running worker is in without touching a single line of the shard -- the
 * whole point of the credit is that a worker which is ahead stops applying
 * reuse pressure, so re-walking its own shard while it waits would defeat it.
 *
 * THE CHUNK SIZE IS THE RELEASE LATENCY, AND 4096 WAS FAR TOO COARSE.
 * A blocked worker only notices that the pool has caught up (or that `go` has
 * dropped) at a chunk boundary, so the chunk is a floor on how long every
 * unblock costs. At 4096 iterations that is ~4 us of dependent xorshift --
 * against a 2 MB working set, where one epoch of a 1490-line shard takes
 * about 3 us. Measured on the controls 2026-08-29: the credit cost 51 % of
 * throughput at (group 1, lead 1) and still 7 % at (8, 1), and the whole
 * effect sat at 2 MB while 28 MB was already within 2 %. That is the shape of
 * a fixed per-unblock penalty, not of a synchronisation cost.
 *
 * 64 iterations is ~190 dependent ops, ~60 ns. Polling that often is cheap
 * where it matters: the pool's `group` counters are read-shared and stay in
 * L1 between publishes, and a publish -- the only write -- happens once every
 * `epoch_group` epochs per worker. The invalidation rate is set by the
 * publish rate, not by the poll rate. */
static inline uint64_t credit_ballast(uint64_t x)
{
    for (int i = 0; i < 64; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; }
    return x;
}

/* The pool's slowest published group. One relaxed load per worker from the
 * padded array, so a poll costs 22 L1 hits until somebody actually
 * publishes. */
static inline uint64_t pool_group_min(const struct rswb_worker *P)
{
    uint64_t lo = atomic_load_explicit(&P->grp[0].v, memory_order_relaxed);
    for (int i = 1; i < P->n; i++) {
        const uint64_t g =
            atomic_load_explicit(&P->grp[i].v, memory_order_relaxed);
        if (g < lo) lo = g;
    }
    return lo;
}

/**
 * credit_gate - publish this worker's progress and hold it inside its credit.
 *
 * Called at an epoch-GROUP boundary, never per epoch: at the small end of the
 * ladder an epoch is well under a millisecond, and a pool-wide minimum taken
 * that often would make the pool a synchronisation experiment instead of a
 * workload.
 *
 * Returns the (possibly updated) alive flag, so a stop during the wait tears
 * the window down exactly the way a stop anywhere else does -- a worker
 * parked on a credit that will never arrive is the same lost wakeup this pool
 * already paid for once (2026-08-28), and the ONLY exit conditions here are
 * "the pool caught up" and "go dropped".
 */
static int credit_gate(rswb_wk_t *w, int alive)
{
    struct rswb_worker *P = w->pool;
    if (P->lead_max <= 0) return alive;

    const uint64_t my =
        atomic_load_explicit(&P->grp[w->id].v, memory_order_relaxed) + 1;
    atomic_store_explicit(&P->grp[w->id].v, my, memory_order_release);

    uint64_t mn = pool_group_min(P);
    if (rswb_credit_blocked(my, mn, P->lead_max)) {
        const uint64_t t0 = __rdtsc();
        uint64_t x = 0x9E3779B97F4A7C15ULL ^ (uint64_t)w->id;
        while (alive && rswb_credit_blocked(my, mn, P->lead_max)) {
            x = credit_ballast(x);
            alive = atomic_load_explicit(&P->go, memory_order_relaxed);
            mn = pool_group_min(P);
        }
        w->sink += x;
        w->wait_ticks += __rdtsc() - t0;
    }
    /* Recorded only on a NORMAL resume. A teardown break leaves the lead
     * wherever it was, and that is not a contract violation. */
    if (alive) {
        const int lead = (my > mn) ? (int)(my - mn) : 0;
        if (lead > w->lead_worst) w->lead_worst = lead;
    }
    return alive;
}

static void run_window(rswb_wk_t *w)
{
    const rswb_slice_t *s = &w->slice;
    const long n = s->sh.n;
    if (n <= 0) return;

    pacer_t pace;
    pacer_init(&pace, w->tok_q16);

    const int batch = w->batch > 0 ? w->batch : 8;
    int in_token = 0;
    long to_sample = w->is_sampler ? w->sample_period : 0;

    uint64_t epoch = s->epoch0;
    long     a = s->perm_a, b = s->perm_b;
    uint64_t ops = 0;
    int      epochs = 0;

    int alive = 1;
    while (alive) {
        long i = 0;
        /* The epoch's first index is rswb_perm_at(a, b, n, 0) == b; every
         * later one is one add and one conditional subtract. Calling
         * rswb_perm_at() per operation would put two 64-bit modulos on the
         * critical path and measure the arithmetic instead of the memory. */
        long k = b;
        for (; i < n && alive; i++, k = rswb_perm_next(k, a, n)) {
            const long j = s->sh.first + k;
            volatile uint64_t *p = (volatile uint64_t *)
                ((char *)s->buf_base + (size_t)buf_line_of(s, j) * RSWB_LINE);
            const uint64_t pay = (w->op == RSWB_OP_WRITE)
                               ? rswb_payload(w->id, (uint32_t)epoch, j) : 0;

            if (w->is_sampler && --to_sample <= 0) {
                to_sample = w->sample_period;
                take_sample(w, p, pay);
            } else if (w->op == RSWB_OP_READ) {
                w->sink += *p;
            } else {
                /* An ordinary write-back TEMPORAL store at offset 32. No load
                 * of the target line first, and never an NT store: an NT
                 * store does not allocate, so the caching socket would hold
                 * nothing for the RSF to track (ds §3.5). */
                *(volatile uint64_t *)((char *)p + RSWB_STORE_OFF) = pay;
            }
            ops++;

            if (++in_token >= batch) {
                in_token = 0;
                pacer_wait(&pace);
                /* Publish the count AND re-read `go` on the token boundary
                 * rather than per op: the controller's 100 ms bins do not
                 * need per-op resolution, and one relaxed load per operation
                 * is a real cost when an op is an L2 hit. Overrunning the
                 * stop by at most `batch` operations costs nothing -- the
                 * window's duration is measured, not assumed. */
                atomic_store_explicit(&w->ops, ops, memory_order_relaxed);
                alive = atomic_load_explicit(&w->pool->go, memory_order_relaxed);
            }
        }
        if (i == n) {
            epochs++;
            atomic_store_explicit(&w->epochs, epochs, memory_order_relaxed);
            /* ds rev 2 §4.4: hold this worker inside its epoch-lead credit.
             * Inert (one compare) when the credit is off. */
            if (w->pool->epoch_group > 0 &&
                epochs % w->pool->epoch_group == 0)
                alive = credit_gate(w, alive);
            /* A fresh derived seed per epoch, byte-identical across the four
             * paths (ds §3.4). */
            epoch++;
            const uint64_t es = rswb_mix64(s->epoch_seed ^ (uint64_t)epoch);
            a = rswb_perm_a(n, es);
            b = rswb_perm_b(n, es);
        } else {
            w->partial_ops = (uint64_t)i;   /* the unfinished last epoch */
            break;
        }
    }
    atomic_store_explicit(&w->ops, ops, memory_order_relaxed);
}

/* Register-only. Touches NO memory: its whole job is to hold the core in the
 * same active C-state and turbo bin a loaded window puts it in, so the
 * matched IDLE window does not differ from WORK by "the neighbours went
 * idle". No _mm_pause either -- pause yields the pipeline, and a yielding
 * core is not a busy one. */
static void run_ballast(rswb_wk_t *w)
{
    uint64_t x = 0x9E3779B97F4A7C15ULL ^ (uint64_t)w->id;
    while (atomic_load_explicit(&w->pool->go, memory_order_relaxed)) {
        for (int i = 0; i < 4096; i++) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        }
    }
    w->sink += x;
}

static void *worker_main(void *arg)
{
    rswb_wk_t *w = (rswb_wk_t *)arg;
    struct rswb_worker *P = w->pool;

    /* start() encodes the pin_freq decision as a sentinel in ramp_floor, so
     * the worker needs no second copy of the config. */
    if (w->ramp_floor == UINT64_MAX) {
        const uint64_t fl = plat_cpu_pin_and_ramp(w->cpu);
        w->ramp_floor = fl;
        if (!fl) w->pin_err = 1;
    } else {
        if (plat_cpu_pin(w->cpu) != 0) w->pin_err = 1;
        w->ramp_floor = 0;
    }
    atomic_fetch_add_explicit(&P->ready, 1, memory_order_release);

    uint32_t seen = 0;
    for (;;) {
        uint32_t g;
        while ((g = atomic_load_explicit(&P->gen, memory_order_acquire)) == seen) {
            if (atomic_load_explicit(&P->stop, memory_order_acquire))
                return NULL;
            _mm_pause();
        }
        seen = g;
        if (atomic_load_explicit(&P->stop, memory_order_acquire)) return NULL;

        /* PHASE 1: arrive at the line. NO operation has been executed yet, and
         * none may be until the controller publishes `start` -- that is what
         * keeps every operation inside the window the clock measures. */
        atomic_fetch_add_explicit(&P->arrived, 1, memory_order_release);
        while (atomic_load_explicit(&P->start, memory_order_acquire) != g) {
            if (atomic_load_explicit(&P->stop, memory_order_acquire)) break;
            _mm_pause();
        }
        /* PHASE 2: run. */
        atomic_fetch_add_explicit(&P->running, 1, memory_order_release);
        atomic_fetch_sub_explicit(&P->arrived, 1, memory_order_release);
        w->t_start = __rdtsc();
        if (w->mode == RSWB_WK_RUN) run_window(w);
        else                        run_ballast(w);
        w->t_end = __rdtsc();
        atomic_fetch_sub_explicit(&P->running, 1, memory_order_release);
    }
}

/* ---- lifecycle ---------------------------------------------------------- */

int rswb_worker_start(rswb_worker_t **out, const rswb_worker_cfg_t *cfg)
{
    if (!out || !cfg || cfg->nworker <= 0 || cfg->nworker > RSWB_MAX_WORKERS ||
        !cfg->cpus)
        return -1;
    *out = NULL;

    rswb_worker_t *P = calloc(1, sizeof(*P));
    if (!P) return -1;
    P->w = calloc((size_t)cfg->nworker, sizeof(*P->w));
    if (!P->w) { free(P); return -1; }
    if (posix_memalign((void **)&P->grp, 64,
                       (size_t)cfg->nworker * sizeof(*P->grp)) != 0 ||
        !P->grp) {
        free(P->w); free(P); return -1;
    }
    memset(P->grp, 0, (size_t)cfg->nworker * sizeof(*P->grp));
    P->n             = cfg->nworker;
    P->sample_worker = cfg->sample_worker;
    P->sample_cap    = cfg->sample_cap > 0 ? cfg->sample_cap : 65536;
    P->sampling_on   = 1;
    atomic_init(&P->gen, 0);
    atomic_init(&P->start, 0);
    atomic_init(&P->go, 0);
    atomic_init(&P->stop, 0);
    atomic_init(&P->arrived, 0);
    atomic_init(&P->running, 0);
    atomic_init(&P->ready, 0);

    for (int i = 0; i < cfg->nworker; i++) {
        rswb_wk_t *w = &P->w[i];
        w->id   = i;
        w->cpu  = cfg->cpus[i];
        w->pool = P;
        w->is_sampler = (i == cfg->sample_worker);
        w->batch = cfg->batch > 0 ? cfg->batch : 8;
        w->sample_period = cfg->sample_period_ops > 0 ? cfg->sample_period_ops
                                                      : 1024;
        w->ramp_floor = cfg->pin_freq ? UINT64_MAX : 0;
        atomic_init(&w->ops, 0);
        atomic_init(&w->epochs, 0);
        if (w->is_sampler) {
            w->samp_cap = P->sample_cap;
            w->samp = calloc((size_t)w->samp_cap, sizeof(uint64_t));
            if (!w->samp) { rswb_worker_quit(P); return -1; }
        }
        if (cfg->prefetch_off) plat_cpu_prefetch_off(w->cpu);
    }

    for (int i = 0; i < cfg->nworker; i++) {
        if (pthread_create(&P->w[i].th, NULL, worker_main, &P->w[i]) != 0) {
            atomic_store_explicit(&P->stop, 1, memory_order_release);
            for (int j = 0; j < i; j++) pthread_join(P->w[j].th, NULL);
            free(P->grp); free(P->w); free(P);
            return -1;
        }
    }

    /* Wait for every worker to reach its park spin. Ramping is ~6 s for the
     * pool, so this is generous. */
    const double t0 = mono_s();
    while (atomic_load_explicit(&P->ready, memory_order_acquire) < P->n) {
        if (mono_s() - t0 > 30.0) { rswb_worker_quit(P); return -1; }
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }

    *out = P;
    return 0;
}

int rswb_worker_arm(rswb_worker_t *p, const rswb_slice_t *per_worker,
                    rswb_wk_mode_t mode, rswb_op_t op, double target_ops_s)
{
    if (!p) return -1;
    if (mode == RSWB_WK_RUN && !per_worker) return -1;
    /* "No traffic" is BALLAST, not a zero rate. A silently-zero rate would
     * look like a measured floor rather than a configuration mistake. */
    if (mode == RSWB_WK_RUN && target_ops_s == 0.0) return -1;

    const double tsc_per_ns = host_timer_tsc_per_ns();
    if (mode == RSWB_WK_RUN && target_ops_s > 0.0 && tsc_per_ns <= 0.0) {
        fprintf(stderr, "[rswb_worker] host_timer_calibrate() has not run: a "
                        "paced window would be unpaced in disguise\n");
        return -1;
    }

    const double ticks = rswb_pace_ticks(target_ops_s, p->n,
                                         p->w[0].batch, tsc_per_ns);
    const uint64_t tok = rswb_pace_q16(ticks);

    for (int i = 0; i < p->n; i++) {
        rswb_wk_t *w = &p->w[i];
        w->mode = mode;
        w->op   = op;
        w->tok_q16 = tok;
        /* Decided here, while the workers are parked, so the inner loop keeps
         * a plain per-worker flag and never loads a shared one per op. */
        w->is_sampler = (i == p->sample_worker) && p->sampling_on;
        if (per_worker) w->slice = per_worker[i];
        atomic_store_explicit(&w->ops, 0, memory_order_relaxed);
        atomic_store_explicit(&w->epochs, 0, memory_order_relaxed);
        atomic_store_explicit(&p->grp[i].v, 0, memory_order_relaxed);
        w->wait_ticks = 0;
        w->lead_worst = 0;
        w->partial_ops = 0;
        w->t_start = w->t_end = 0;
        w->nsamp = 0;
        w->samp_capped = 0;
        /* PRE-FAULT, BUT ONLY THIS WINDOW'S SAMPLER.
         *
         * A cold output array makes the first samples measure their own page
         * faults; that showed up in this repo once as a ~6 % floor that
         * looked like a real effect. So the sampler's array is cleared before
         * every window.
         *
         * The OTHERS must not be. Since the 2026-08-29 patch rotates the
         * sampler, every worker eventually owns a `sample_cap`-sized array --
         * 512 KB each, ~11 MB over a 22-worker pool. Clearing all of them
         * here would touch 11 MB immediately after the warm phase and
         * immediately before the WORK window opens, evicting a large part of
         * the very working set the warm phase just established. A
         * non-sampling worker's array is never read (nsamp is zeroed above
         * and rswb_worker_samples() reads only the current sampler's), and it
         * was already faulted when rswb_worker_set_sample_worker() allocated
         * it. */
        if (w->samp && w->is_sampler)
            memset(w->samp, 0, (size_t)w->samp_cap * sizeof(uint64_t));
    }
    return 0;
}

void rswb_worker_set_sampling(rswb_worker_t *p, int on)
{
    if (p) p->sampling_on = on ? 1 : 0;
}

int rswb_worker_set_sample_worker(rswb_worker_t *p, int idx)
{
    if (!p) return -1;
    if (idx < 0) { p->sample_worker = -1; return 0; }
    if (idx >= p->n) return -1;
    rswb_wk_t *w = &p->w[idx];
    if (!w->samp) {
        /* ALLOCATED HERE, PRE-FAULTED HERE. calloc gives zeroed pages, but a
         * zeroed page from the allocator is still a fresh mapping the first
         * store faults on -- and a cold output array makes the first samples
         * measure their own page faults (this repo's ~6 % floor that looked
         * like a real effect). The memset is the fault; rswb_worker_arm()
         * repeats it every window for the same reason. */
        w->samp_cap = p->sample_cap;
        w->samp = calloc((size_t)w->samp_cap, sizeof(uint64_t));
        if (!w->samp) { w->samp_cap = 0; return -1; }
        memset(w->samp, 0, (size_t)w->samp_cap * sizeof(uint64_t));
    }
    p->sample_worker = idx;
    return 0;
}

void rswb_worker_set_credit(rswb_worker_t *p, int epoch_group, int lead_max)
{
    if (!p) return;
    /* A credit with no group boundary to check at would never fire, and a
     * group with no credit is a counter nobody reads -- both are off. */
    p->epoch_group = (epoch_group > 0 && lead_max > 0) ? epoch_group : 0;
    p->lead_max    = (epoch_group > 0 && lead_max > 0) ? lead_max    : 0;
}

int rswb_worker_arrive(rswb_worker_t *p)
{
    if (!p) return -1;
    atomic_store_explicit(&p->go, 1, memory_order_release);
    atomic_fetch_add_explicit(&p->gen, 1, memory_order_release);
    const double t0 = mono_s();
    while (atomic_load_explicit(&p->arrived, memory_order_acquire) < p->n) {
        if (mono_s() - t0 > 5.0) return -1;
        _mm_pause();
    }
    return 0;
}

int rswb_worker_at_line_clean(const rswb_worker_t *p)
{
    if (!p) return 0;
    if (atomic_load_explicit(&p->arrived, memory_order_acquire) != p->n) return 0;
    for (int i = 0; i < p->n; i++)
        if (atomic_load_explicit(&p->w[i].ops, memory_order_relaxed) != 0)
            return 0;
    return 1;
}

void rswb_worker_release(rswb_worker_t *p)
{
    if (!p) return;
    atomic_store_explicit(&p->start,
                          atomic_load_explicit(&p->gen, memory_order_acquire),
                          memory_order_release);
}

uint64_t rswb_worker_ops(const rswb_worker_t *p)
{
    if (!p) return 0;
    uint64_t t = 0;
    for (int i = 0; i < p->n; i++)
        t += atomic_load_explicit(&p->w[i].ops, memory_order_relaxed);
    return t;
}

int rswb_worker_min_epochs_live(const rswb_worker_t *p)
{
    if (!p || p->n <= 0) return 0;
    int m = atomic_load_explicit(&p->w[0].epochs, memory_order_relaxed);
    for (int i = 1; i < p->n; i++) {
        const int e = atomic_load_explicit(&p->w[i].epochs, memory_order_relaxed);
        if (e < m) m = e;
    }
    return m;
}

double rswb_worker_uniform_ops_live(const rswb_worker_t *p)
{
    if (!p || p->n <= 0) return 0.0;
    uint64_t ops[RSWB_MAX_WORKERS];
    long     nl[RSWB_MAX_WORKERS];
    long     total = 0;
    for (int i = 0; i < p->n; i++) {
        ops[i] = atomic_load_explicit(&p->w[i].ops, memory_order_relaxed);
        nl[i]  = p->w[i].slice.sh.n;
        total += nl[i];
    }
    return rswb_uniform_progress_ops(ops, nl, p->n, total);
}

int rswb_worker_end(rswb_worker_t *p)
{
    if (!p) return -1;
    /* Drop `go` so the workers leave their window loops, then wait for the
     * running count to reach zero. With the generation counter there is no
     * edge to miss: a worker that has not yet started this window will start,
     * see go == 0, and finish immediately. */
    atomic_store_explicit(&p->go, 0, memory_order_release);
    const double t0 = mono_s();
    while (atomic_load_explicit(&p->running, memory_order_acquire) > 0) {
        if (mono_s() - t0 > RSWB_PARK_TIMEOUT_S) return -1;
        _mm_pause();
    }
    return 0;
}

uint64_t rswb_worker_completed(const rswb_worker_t *p)
{
    return rswb_worker_ops(p);
}

int rswb_worker_min_epochs(const rswb_worker_t *p)
{
    return rswb_worker_min_epochs_live(p);
}

uint64_t rswb_worker_partial_ops(const rswb_worker_t *p)
{
    if (!p) return 0;
    uint64_t t = 0;
    for (int i = 0; i < p->n; i++) t += p->w[i].partial_ops;
    return t;
}

uint64_t rswb_worker_ns(const rswb_worker_t *p)
{
    if (!p || p->n <= 0) return 0;
    uint64_t lo = 0, hi = 0;
    for (int i = 0; i < p->n; i++) {
        if (!p->w[i].t_start || !p->w[i].t_end) continue;
        if (!lo || p->w[i].t_start < lo) lo = p->w[i].t_start;
        if (p->w[i].t_end > hi) hi = p->w[i].t_end;
    }
    return (hi > lo) ? host_tsc_to_ns(hi - lo) : 0;
}

const uint64_t *rswb_worker_samples(const rswb_worker_t *p, long *n)
{
    if (n) *n = 0;
    if (!p || p->sample_worker < 0 || p->sample_worker >= p->n) return NULL;
    const rswb_wk_t *w = &p->w[p->sample_worker];
    if (!w->samp) return NULL;
    if (n) *n = w->nsamp;
    return w->samp;
}

int rswb_worker_samples_capped(const rswb_worker_t *p)
{
    if (!p || p->sample_worker < 0 || p->sample_worker >= p->n) return 0;
    return p->w[p->sample_worker].samp_capped;
}

int rswb_worker_stat(const rswb_worker_t *p, int i, rswb_wstat_t *out)
{
    if (!p || i < 0 || i >= p->n || !out) return -1;
    const rswb_wk_t *w = &p->w[i];
    memset(out, 0, sizeof(*out));
    out->cpu         = w->cpu;
    out->shard_id    = w->slice.shard_id;
    out->shard_lines = w->slice.sh.n;
    out->ops     = atomic_load_explicit(&w->ops, memory_order_relaxed);
    out->epochs  = atomic_load_explicit(&w->epochs, memory_order_relaxed);
    out->nsample = w->nsamp;
    out->wait_ns = host_tsc_to_ns(w->wait_ticks);
    /* busy = the worker's own span MINUS the credit ballast. Using the span
     * alone would make every worker in a balanced window look equally fast,
     * which is exactly the information the credit removed from `ops`. */
    {
        const uint64_t span = (w->t_end > w->t_start)
                            ? host_tsc_to_ns(w->t_end - w->t_start) : 0;
        out->busy_ns = (span > out->wait_ns) ? span - out->wait_ns : span;
    }
    out->lead_worst = w->lead_worst;
    return 0;
}

int rswb_worker_pin_err(const rswb_worker_t *p)
{
    if (!p) return 1;
    int e = 0;
    for (int i = 0; i < p->n; i++) e += p->w[i].pin_err;
    return e;
}

uint64_t rswb_worker_worst_ramp(const rswb_worker_t *p)
{
    if (!p) return 0;
    uint64_t worst = 0;
    for (int i = 0; i < p->n; i++)
        if (p->w[i].ramp_floor != UINT64_MAX && p->w[i].ramp_floor > worst)
            worst = p->w[i].ramp_floor;
    return worst;
}

void rswb_worker_quit(rswb_worker_t *p)
{
    if (!p) return;
    atomic_store_explicit(&p->go, 0, memory_order_release);
    atomic_store_explicit(&p->stop, 1, memory_order_release);
    /* Nudge both counters so a worker parked on EITHER of them wakes and sees
     * `stop` -- the barrier has two waits, so one nudge is not enough. */
    atomic_fetch_add_explicit(&p->gen, 1, memory_order_release);
    atomic_store_explicit(&p->start,
                          atomic_load_explicit(&p->gen, memory_order_acquire),
                          memory_order_release);
    for (int i = 0; i < p->n; i++) {
        if (p->w[i].th) pthread_join(p->w[i].th, NULL);
        free(p->w[i].samp);
    }
    free(p->grp);
    free(p->w);
    free(p);
}
