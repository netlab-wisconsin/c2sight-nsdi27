/**
 * File: src/experiments/hitme_s1_batch/hs_batch.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The two barriered worker pools behind hs_batch.h.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hs_batch.h"
#include "platform/plat_cpu.h"

#define HS_LINE 64ULL

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void spin_until(uint64_t deadline)
{
    while (now_ns() < deadline) _mm_pause();
}

/* One worker. `side` is 0 for the socket-0 pool and 1 for the socket-1 pool.
 * Everything it touches inside a pass is its own: its index list, its own
 * counter, its own cache-line-aligned control block. */
typedef struct {
    pthread_t       th;
    struct hs_batch *b;
    int             slot;
    int             side;
    int             cpu;
    uint32_t       *idx;        /* indices into the pool                     */
    size_t          nidx;
    /* Published state: ONE cache line in the caller's control arena, holding
     * all four words. One line per worker, so the controller's polls neither
     * false-share between workers nor land on the measured CHA. */
    _Atomic uint64_t *pub;     /* [0]=ready_gen [1]=done_gen [2]=completed
                                * [3]=finished_full                          */
    _Alignas(64) _Atomic int      up;      /* pinned and ramped              */
} hs_worker_t;

#define W_READY 0
#define W_DONE  1
#define W_COMP  2
#define W_FULL  3

struct hs_batch {
    hs_worker_t     w[2 * HS_BATCH_MAX_WORKERS];
    int             nw;
    int             n_s1, n_s0;
    const hs_pool_t *pool;

    pthread_mutex_t mtx;
    pthread_cond_t  cv;
    _Atomic uint64_t job_gen;       /* bumped by arm()                       */
    _Atomic int      job_side;      /* which pool the job is for             */
    _Atomic int      stop;

    _Atomic uint64_t *go_gen;               /* released by go(); in the arena */
    void *const     *ctl_lines;
    void            *ctl_owned;
    _Atomic uint64_t pace_ns;
    _Atomic uint64_t deadline_ns;

    hs_state_t      state;
    hs_phase_t      cur_phase;
    uint64_t        t_go;
    _Atomic int      running;
};

/* ---- the hot loop ------------------------------------------------------- */

static void run_pass(struct hs_batch *b, hs_worker_t *w)
{
    void * const *virt = b->pool->virt;
    uint64_t pace     = atomic_load_explicit(&b->pace_ns, memory_order_relaxed);
    uint64_t deadline = atomic_load_explicit(&b->deadline_ns, memory_order_relaxed);
    uint64_t t0 = now_ns();
    uint64_t n  = 0;
    uint64_t chunks = 0;
    int full = 1;

    for (size_t i = 0; i < w->nidx; ) {
        size_t end = i + HS_BATCH_CHUNK;
        if (end > w->nidx) end = w->nidx;
        for (; i < end; i++) {
            _Atomic uint64_t *p = (_Atomic uint64_t *)virt[w->idx[i]];
            /* THE OWNERSHIP WRITE. Relaxed so it is a plain store at the ISA
             * level -- the RFO is the event, not a lock prefix. */
            atomic_store_explicit(p, (uint64_t)i + 1, memory_order_relaxed);
        }
        _mm_mfence();
        n = i;
        chunks++;
        atomic_store_explicit(&w->pub[W_COMP], n, memory_order_relaxed);
        if (pace) spin_until(t0 + chunks * pace);
        if (deadline && now_ns() >= deadline) { full = 0; break; }
    }
    atomic_store_explicit(&w->pub[W_COMP], n, memory_order_relaxed);
    atomic_store_explicit(&w->pub[W_FULL], (uint64_t)full, memory_order_relaxed);
}

static void *worker_main(void *arg)
{
    hs_worker_t *w = arg;
    struct hs_batch *b = w->b;
    uint64_t seen = 0;

    /* plat_cpu_ramp() spins until the PCU grants the top P-state, up to SIX
     * SECONDS. Publishing `up` only after it lets hs_batch_start() hold the
     * caller until every worker is really at speed -- otherwise the first
     * arm() times out waiting for a worker that is still ramping, which is
     * what the 2026-08-28 smoke hit. */
    plat_cpu_pin_and_ramp(w->cpu);
    atomic_store(&w->up, 1);

    for (;;) {
        pthread_mutex_lock(&b->mtx);
        while (!atomic_load(&b->stop) &&
               atomic_load(&b->job_gen) == seen)
            pthread_cond_wait(&b->cv, &b->mtx);
        int stop = atomic_load(&b->stop);
        uint64_t gen = atomic_load(&b->job_gen);
        int side = atomic_load(&b->job_side);
        pthread_mutex_unlock(&b->mtx);
        if (stop) break;
        seen = gen;
        if (side != w->side) continue;     /* not our phase: back to sleep   */

        atomic_store_explicit(&w->pub[W_COMP], 0, memory_order_relaxed);
        atomic_store_explicit(&w->pub[W_FULL], 0, memory_order_relaxed);
        /* READY: awake, pinned, and spinning on ONE local flag. Everything
         * expensive about waking up has already happened. */
        atomic_store(&w->pub[W_READY], gen);
        while (atomic_load_explicit(b->go_gen, memory_order_acquire) != gen) {
            if (atomic_load_explicit(&b->stop, memory_order_relaxed)) return NULL;
            _mm_pause();
        }
        run_pass(b, w);
        atomic_store(&w->pub[W_DONE], gen);
    }
    return NULL;
}

/* ---- lifecycle ---------------------------------------------------------- */

hs_batch_t *hs_batch_start(const hs_batch_cfg_t *cfg)
{
    if (!cfg || !cfg->pool || cfg->pool->n == 0) return NULL;
    if (cfg->ncore_s1 <= 0 || cfg->ncore_s0 <= 0) return NULL;
    if (cfg->ncore_s1 > HS_BATCH_MAX_WORKERS ||
        cfg->ncore_s0 > HS_BATCH_MAX_WORKERS) return NULL;
    if (!atomic_is_lock_free((_Atomic uint64_t *)0) &&
        sizeof(_Atomic uint64_t) != 8) return NULL;

    struct hs_batch *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->pool = cfg->pool;
    b->n_s1 = cfg->ncore_s1;
    b->n_s0 = cfg->ncore_s0;
    b->nw   = b->n_s1 + b->n_s0;
    b->state = HS_ST_UNBUILT;
    pthread_mutex_init(&b->mtx, NULL);
    pthread_cond_init(&b->cv, NULL);

    void *fallback[HS_BATCH_CTL_LINES];
    void *const *cl = cfg->ctl_lines;
    if (!cl) {
        if (posix_memalign(&b->ctl_owned, 64,
                           (size_t)HS_BATCH_CTL_LINES * 64) != 0) {
            free(b);
            return NULL;
        }
        for (int i = 0; i < HS_BATCH_CTL_LINES; i++)
            fallback[i] = (char *)b->ctl_owned + (size_t)i * 64;
        cl = fallback;
    }
    b->ctl_lines = cl;
    memset(cl[0], 0, 64);
    b->go_gen = (_Atomic uint64_t *)cl[0];

    /* The SAME slot on both sides owns the same lines. That is deliberate:
     * a set's line k is written by S1 slot k and by S0 slot k, so both sides
     * carry an identical, small footprint and neither side's private-cache
     * pressure is an accident of a different partition. It is also why the
     * two sides must have the SAME core count: the pool was sharded over one
     * number, and a side driven with a different one would leave some slots
     * with no lines and some lines with no owner. */
    if (cfg->ncore_s1 != cfg->ncore_s0) {
        fprintf(stderr, "REFUSED: --cpu-s1 has %d cores and --cpu-s0 has %d; "
                "the batch shards each visible set over ONE core count and "
                "slot k of both sides must own the same lines\n",
                cfg->ncore_s1, cfg->ncore_s0);
        free(b);
        return NULL;
    }
    int ncore = cfg->ncore_s1;
    for (int i = 0; i < b->nw; i++) {
        hs_worker_t *w = &b->w[i];
        w->b    = b;
        w->side = (i < b->n_s1) ? 1 : 0;
        w->slot = (i < b->n_s1) ? i : i - b->n_s1;
        w->cpu  = (w->side == 1) ? cfg->cpu_s1[w->slot] : cfg->cpu_s0[w->slot];
        w->pub  = (_Atomic uint64_t *)cl[i + 1];
        memset(w->pub, 0, 64);
        size_t cap = cfg->pool->n;
        w->idx = calloc(cap ? cap : 1, sizeof *w->idx);
        if (!w->idx) { hs_batch_stop(b); return NULL; }
        w->nidx = hs_pool_core_lines(cfg->pool, w->slot % ncore, w->idx, cap);
        if (w->nidx == 0) {
            fprintf(stderr, "REFUSED: batch worker slot %d (cpu %d) has an "
                    "empty shard -- the pool was sharded over a different "
                    "core count than the pool is being driven with\n",
                    w->slot, w->cpu);
            hs_batch_stop(b);
            return NULL;
        }
    }
    for (int i = 0; i < b->nw; i++) {
        if (pthread_create(&b->w[i].th, NULL, worker_main, &b->w[i]) != 0) {
            hs_batch_stop(b);
            return NULL;
        }
    }
    /* Hold until every worker is pinned and at its ramped frequency. */
    for (int i = 0; i < b->nw; i++) {
        uint64_t t0 = now_ns();
        while (!atomic_load(&b->w[i].up)) {
            if (now_ns() - t0 > 20000000000ULL) {
                fprintf(stderr, "REFUSED: batch worker %d (cpu %d) never came "
                        "up\n", i, b->w[i].cpu);
                hs_batch_stop(b);
                return NULL;
            }
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
    }
    return b;
}

void hs_batch_stop(hs_batch_t *b)
{
    if (!b) return;
    pthread_mutex_lock(&b->mtx);
    atomic_store(&b->stop, 1);
    atomic_fetch_add(&b->job_gen, 1);
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mtx);
    for (int i = 0; i < b->nw; i++)
        if (b->w[i].th) pthread_join(b->w[i].th, NULL);
    for (int i = 0; i < b->nw; i++) free(b->w[i].idx);
    free(b->ctl_owned);
    pthread_mutex_destroy(&b->mtx);
    pthread_cond_destroy(&b->cv);
    free(b);
}

hs_state_t hs_batch_state(const hs_batch_t *b) { return b ? b->state : HS_ST_UNBUILT; }
void hs_batch_set_state(hs_batch_t *b, hs_state_t st) { if (b) b->state = st; }

/* ---- the three steps ---------------------------------------------------- */

int hs_batch_arm(hs_batch_t *b, hs_phase_t ph, char *why, size_t nwhy)
{
    if (!b) return -1;
    hs_state_t next;
    if (!hs_fsm_ok(b->state, ph, &next)) {
        if (why) snprintf(why, nwhy,
            "illegal transition: batch is %s, phase %s needs %s",
            hs_state_name(b->state), hs_phase_name(ph),
            ph == HS_PH_ALLOC_S0 ? hs_state_name(HS_ST_M_S1)
                                 : hs_state_name(HS_ST_M_S0));
        return -1;
    }
    int side = (ph == HS_PH_ALLOC_S0) ? 0 : 1;
    int nt   = side ? b->n_s1 : b->n_s0;
    int base = side ? 0 : b->n_s1;

    b->cur_phase = ph;
    atomic_store(b->go_gen, 0);
    pthread_mutex_lock(&b->mtx);
    atomic_store(&b->job_side, side);
    uint64_t gen = atomic_fetch_add(&b->job_gen, 1) + 1;
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mtx);

    uint64_t t0 = now_ns();
    for (int i = 0; i < nt; i++) {
        while (atomic_load(&b->w[base + i].pub[W_READY]) != gen) {
            if (now_ns() - t0 > 10000000000ULL) {
                if (why) snprintf(why, nwhy,
                    "worker %d (cpu %d) never reached READY",
                    i, b->w[base + i].cpu);
                return -1;
            }
            struct timespec ts = { 0, 10000 };
            nanosleep(&ts, NULL);
        }
    }
    atomic_store(&b->running, 1);
    return 0;
}

int hs_batch_go(hs_batch_t *b, uint64_t pace_ns_per_chunk, uint64_t deadline_ns)
{
    if (!b) return -1;
    atomic_store(&b->pace_ns, pace_ns_per_chunk);
    atomic_store(&b->deadline_ns, deadline_ns);
    b->t_go = now_ns();
    atomic_store_explicit(b->go_gen, atomic_load(&b->job_gen),
                          memory_order_release);
    return 0;
}

int hs_batch_busy(const hs_batch_t *b)
{
    if (!b) return 0;
    struct hs_batch *nb = (struct hs_batch *)b;
    if (!atomic_load(&nb->running)) return 0;
    uint64_t gen = atomic_load(&nb->job_gen);
    int side = atomic_load(&nb->job_side);
    int nt   = side ? nb->n_s1 : nb->n_s0;
    int base = side ? 0 : nb->n_s1;
    for (int i = 0; i < nt; i++)
        if (atomic_load(&nb->w[base + i].pub[W_DONE]) != gen) return 1;
    return 0;
}

double hs_batch_progress(const hs_batch_t *b)
{
    if (!b) return 0.0;
    struct hs_batch *nb = (struct hs_batch *)b;
    if (!atomic_load(&nb->running)) return 0.0;
    int side = atomic_load(&nb->job_side);
    int nt   = side ? nb->n_s1 : nb->n_s0;
    int base = side ? 0 : nb->n_s1;
    uint64_t done = 0, plan = 0;
    for (int i = 0; i < nt; i++) {
        done += atomic_load_explicit(&nb->w[base + i].pub[W_COMP],
                                     memory_order_relaxed);
        plan += nb->w[base + i].nidx;
    }
    if (!plan) return 0.0;
    double f = (double)done / (double)plan;
    return f > 1.0 ? 1.0 : f;
}

int hs_batch_done(hs_batch_t *b, hs_batch_counts_t *out)
{
    if (!b) return -1;
    uint64_t gen = atomic_load(&b->job_gen);
    int side = atomic_load(&b->job_side);
    int nt   = side ? b->n_s1 : b->n_s0;
    int base = side ? 0 : b->n_s1;

    uint64_t t0 = now_ns();
    for (int i = 0; i < nt; i++) {
        while (atomic_load(&b->w[base + i].pub[W_DONE]) != gen) {
            if (now_ns() - t0 > 60000000000ULL) return -1;
            struct timespec ts = { 0, 20000 };
            nanosleep(&ts, NULL);
        }
    }
    uint64_t t1 = now_ns();
    atomic_store(&b->running, 0);

    if (out) {
        memset(out, 0, sizeof *out);
        out->nworkers = nt;
        out->elapsed_ns = t1 - b->t_go;
        for (int i = 0; i < nt; i++) {
            out->completed_writes += atomic_load(&b->w[base + i].pub[W_COMP]);
            out->nfinished += (int)atomic_load(&b->w[base + i].pub[W_FULL]);
            out->lines_planned += b->w[base + i].nidx;
        }
        uint64_t pace = atomic_load(&b->pace_ns);
        if (pace && out->elapsed_ns) {
            double target = (double)nt * (double)HS_BATCH_CHUNK * 1e9 / (double)pace;
            double got    = (double)out->completed_writes * 1e9 / (double)out->elapsed_ns;
            out->pace_err = target > 0 ? (got - target) / target : 0.0;
            if (out->pace_err < 0) out->pace_err = -out->pace_err;
        }
    }

    /* Advance the FSM only when EVERY worker finished a full pass. A phase cut
     * short by a deadline leaves the batch mixed, and the next phase would
     * then start from a state that is neither M@S1 nor M@S0. */
    int all_full = 1;
    for (int i = 0; i < nt; i++)
        if (!atomic_load(&b->w[base + i].pub[W_FULL])) all_full = 0;
    if (all_full) {
        hs_state_t next;
        if (hs_fsm_ok(b->state, b->cur_phase, &next)) b->state = next;
    } else {
        b->state = HS_ST_UNBUILT;
    }
    return 0;
}

int hs_batch_run(hs_batch_t *b, hs_phase_t ph, uint64_t pace_ns_per_chunk,
                 hs_batch_counts_t *out, char *why, size_t nwhy)
{
    if (hs_batch_arm(b, ph, why, nwhy) != 0) return -1;
    if (hs_batch_go(b, pace_ns_per_chunk, 0) != 0) return -1;
    return hs_batch_done(b, out);
}

/* ---- structural evidence ------------------------------------------------ */

int hs_batch_contract_ok(const hs_batch_t *b, char *why, size_t n)
{
    if (!b) { if (why) snprintf(why, n, "no pool"); return 0; }

    for (int i = 0; i < b->nw; i++) {
        if (b->w[i].nidx == 0) {
            if (why) snprintf(why, n, "worker %d has an empty shard", i);
            return 0;
        }
        int pkg = plat_cpu_pkg(b->w[i].cpu);
        int want = b->w[i].side;           /* side 1 -> package 1            */
        if (pkg >= 0 && pkg != want) {
            if (why) snprintf(why, n,
                "worker %d cpu %d is on package %d, side %d expects package %d",
                i, b->w[i].cpu, pkg, b->w[i].side, want);
            return 0;
        }
        for (int j = i + 1; j < b->nw; j++)
            if (b->w[i].cpu == b->w[j].cpu) {
                if (why) snprintf(why, n, "cpu %d used by two workers",
                                  b->w[i].cpu);
                return 0;
            }
    }
    /* No line may be claimed by two slots of one side. */
    for (int side = 0; side < 2; side++) {
        int nt = side ? b->n_s1 : b->n_s0;
        int base = side ? 0 : b->n_s1;
        size_t tot = 0;
        for (int i = 0; i < nt; i++) tot += b->w[base + i].nidx;
        if (tot != b->pool->n) {
            if (why) snprintf(why, n,
                "side %d shards cover %zu of %zu pool lines", side, tot,
                b->pool->n);
            return 0;
        }
    }
    if (why) snprintf(why, n, "%s", "");
    return 1;
}

size_t hs_batch_worker_bytes(const hs_batch_t *b, int slot)
{
    if (!b || slot < 0 || slot >= b->nw) return 0;
    return b->w[slot].nidx * (size_t)HS_LINE;
}
