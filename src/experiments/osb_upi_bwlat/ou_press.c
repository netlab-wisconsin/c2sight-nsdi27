/**
 * File: src/experiments/osb_upi_bwlat/ou_press.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Implementation of ou_press.h -- the peer-memory cold-read UPI pressure
 *   actor. See the header for why the traffic class is a cold read of the
 *   PEER socket's memory, what that costs (the target socket's iMC is loaded
 *   by construction, and for `rev` that socket is the one holding the probe's
 *   directory), and why both directions share one shutter.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ou_press.h"

#include <errno.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/plat_cpu.h"
#include "platform/plat_timer.h"
#include <x86intrin.h>

/* ---- pure: the FSM ------------------------------------------------------ */

static const char *ST_NAME[OU_PS_N] = {
    "PARKED", "REARM", "READY", "WARMUP", "COUNTED", "DONE"
};

const char *ou_press_state_name(ou_press_state_t s)
{ return (s >= 0 && s < OU_PS_N) ? ST_NAME[s] : "?"; }

int ou_press_fsm_ok(ou_press_state_t from, ou_press_state_t to)
{
    if (from < 0 || from >= OU_PS_N || to < 0 || to >= OU_PS_N) return 0;
    switch (from) {
    case OU_PS_PARKED:  return to == OU_PS_REARM;
    case OU_PS_REARM:   return to == OU_PS_READY;
    /* READY -> WARMUP -> READY is the frozen warm-up; READY -> COUNTED is the
     * release. A second REARM from READY is allowed (a cell may re-arm before
     * it starts), a REARM from COUNTED is not -- see the header. */
    case OU_PS_READY:   return to == OU_PS_WARMUP || to == OU_PS_COUNTED ||
                               to == OU_PS_REARM;
    case OU_PS_WARMUP:  return to == OU_PS_READY;
    case OU_PS_COUNTED: return to == OU_PS_DONE;
    case OU_PS_DONE:    return to == OU_PS_PARKED;
    default:            return 0;
    }
}

/* ---- pure: placement, walk order, pacing -------------------------------- */

int ou_press_shard_of(size_t k, int ncores)
{
    if (ncores <= 0) return -1;
    return (int)(k % (size_t)ncores);
}

static uint64_t gcd64(uint64_t a, uint64_t b)
{ while (b) { uint64_t t = a % b; a = b; b = t; } return a; }

size_t ou_press_perm_at(size_t i, size_t n, uint64_t seed)
{
    if (n == 0) return 0;
    if (n == 1) return 0;
    /* Any odd-ish multiplier coprime with n gives a full cycle; searching
     * upward from a seeded start keeps it reproducible and cheap. */
    uint64_t a = (seed % (uint64_t)n) | 1ull;
    if (a >= (uint64_t)n) a %= (uint64_t)n;
    if (a == 0) a = 1;
    while (gcd64(a, (uint64_t)n) != 1) { a++; if (a >= (uint64_t)n) a = 1; }
    uint64_t b = (seed >> 32) % (uint64_t)n;
    return (size_t)((a * ((uint64_t)i % (uint64_t)n) + b) % (uint64_t)n);
}

uint64_t ou_press_period_ticks(double frac, double ceiling_ops_s,
                               int nreader, double tsc_per_ns)
{
    if (frac < 0.0) return 0;                     /* unpaced                */
    if (frac <= 0.0 || ceiling_ops_s <= 0.0 ||
        nreader <= 0 || tsc_per_ns <= 0.0) return 0;
    double per_core = frac * ceiling_ops_s / (double)nreader;
    if (per_core <= 0.0) return 0;
    double period_ns = 1e9 / per_core;
    double ticks = period_ns * tsc_per_ns;
    if (ticks < 1.0) return 0;                    /* faster than unpaced    */
    if (ticks > 1e12) ticks = 1e12;
    return (uint64_t)ticks;
}

/* ---- the actor ---------------------------------------------------------- */

#define CMD_EXIT     (-1)

typedef struct ou_worker {
    ou_press_t *p;
    int         grp;
    int         slot;
    int         cpu;
    pthread_t   th;

    /* the worker's private shard: indices into the group's pool */
    uint32_t   *idx;
    size_t      nidx;

    /* counted-phase results */
    uint64_t    completed;
    uint64_t    cursor;          /* next shard position to consume         */
    uint64_t    cursor_begin;
    int         exhausted;
    uint64_t    release_ns, stop_ns, wait_ns;
    uint64_t    sink;
} ou_worker_t;

struct ou_press {
    ou_press_cfg_t   cfg;
    volatile int     exiting;
    ou_press_state_t st;
    int              nw;
    ou_worker_t     *w;

    /* THE CONTROL WORD. One epoch counter for every worker of BOTH groups,
     * so bidir cannot start one direction before the other. */
    volatile uint64_t epoch;
    volatile int      cmd;         /* an OU_PS_* phase, or CMD_EXIT       */
    volatile int      running;
    volatile uint64_t deadline_tsc;
    volatile uint64_t warmup_ops;
    volatile uint64_t period[OU_PG_N];
    volatile int      run_grp[OU_PG_N];
    /* THE RELEASE IS A SPIN FLAG, NOT THE CONDVAR.
     * Waking 32 workers through pthread_cond_broadcast takes tens to hundreds
     * of microseconds, and if that happens INSIDE the counted slice it is
     * dead time with the shutter open -- the pressure is not running for a
     * large fraction of a 400 us window, so the achieved load is diluted and
     * the ambient subtraction is against a window shaped differently from the
     * one it is subtracted from. So the condvar hand-off happens while the
     * counters are still FROZEN (at the end of the rearm), the workers then
     * spin on this flag, and ou_press_start() releases them with one store. */
    volatile int      go;

    volatile int      acked;       /* workers that finished the epoch      */
    pthread_mutex_t   mu;
    pthread_cond_t    cv_go, cv_done;

    uint64_t          flushed_lines[OU_PG_N];
    uint64_t          span_begin_ns, span_end_ns;
};

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- the worker body ---------------------------------------------------- */

/* THE READER'S REARM. Flush this core's OWN shard, MFENCE, and reset the
 * cursor. NOTHING IS LOADED: this actor builds no cache state, so there is no
 * source load and no line_state call.
 *
 * WHY THE OWNER FLUSHES ITS OWN SHARD RATHER THAN ONE CORE FLUSHING THE POOL.
 * CLFLUSH is architecturally global, so either would invalidate every copy --
 * but the shard is also the walk order, and having the reader that will READ
 * a line be the one that FLUSHED it keeps "flushed, then read exactly once,
 * by me" true per core with no cross-core ordering to reason about. It also
 * parallelises the flush over the readers, which matters: a 4 MiB shard is
 * 65536 CLFLUSHes and it happens once per micro-window, INSIDE the frozen
 * gap. A serial flush of both pools would dominate the run's wall time. */
static void reader_rearm(ou_press_t *p, ou_worker_t *w)
{
    ou_press_grp_cfg_t *g = &p->cfg.g[w->grp];
    w->cursor = 0;
    w->completed = 0;
    w->exhausted = 0;
    if (!g->enabled || w->nidx == 0) return;

    for (size_t i = 0; i < w->nidx; i++)
        _mm_clflush(g->lines[w->idx[i]]);
    _mm_mfence();
    __atomic_fetch_add(&p->flushed_lines[w->grp], (uint64_t)w->nidx,
                       __ATOMIC_RELAXED);
}

/* ONE COLD LINE. A plain volatile load, NOT host_load_cacheable(): this is a
 * bandwidth actor, and an rdtscp+mfence bracket around each op would both
 * serialise the walk (killing the memory-level parallelism the load is meant
 * to have) and cost more than the load. Timing lives in the window, not in
 * the op. */
static inline uint64_t consume(ou_worker_t *w, ou_press_grp_cfg_t *g, size_t at)
{
    volatile uint64_t *q = (volatile uint64_t *)g->lines[w->idx[at]];
    return *q;
}

/* THE WARM-UP ADVANCES THE CURSOR, and that is the whole point: it runs while
 * the counters are frozen, so every line it touches is now RESIDENT. The
 * counted slice must start past them or its first ops would be local cache
 * hits producing no link traffic at all. */
static void reader_warmup(ou_press_t *p, ou_worker_t *w)
{
    ou_press_grp_cfg_t *g = &p->cfg.g[w->grp];
    if (!g->enabled || w->nidx == 0) return;
    uint64_t n = p->warmup_ops;
    uint64_t s = 0;
    for (uint64_t i = 0; i < n && w->cursor < w->nidx; i++)
        s += consume(w, g, (size_t)w->cursor++);
    w->sink += s;
}

/* THE PACER'S CLOCK IS A BARE rdtsc, AND THE OPS COME IN BURSTS.
 *
 * host_tsc_begin() is lfence + rdtscp + lfence -- a full serialization, and
 * the right tool for timing ONE operation. It is the wrong tool inside a
 * bandwidth actor's inner loop. Called two to three times per op it costs
 * more than the op:
 *
 *   MEASURED 2026-08-28, formal campaign 20260828_220303: EVERY fractional
 *   rung from 0.100 to 0.900 landed at the same achieved rate -- 1.6e8
 *   ALL_DATA events/s for `fwd`, 2.2e8 for `rev` -- against 2.2e9 and 3.3e9
 *   unpaced. The pacer was not pacing; its own overhead was, and it clamped
 *   the whole ladder to one point. A seven-rung ladder that produces three
 *   distinct x values cannot show a knee.
 *
 * So: a bare __rdtsc() (no fences -- a few tens of nanoseconds of skew does
 * not matter to a rate target), and the timestamp amortised over a BURST of
 * ops. The mean rate is what the rung asks for; the traffic is slightly
 * burstier than a perfectly spaced stream, which is the price of having
 * intermediate rungs at all and is recorded in the run's blind spots. */
static inline uint64_t pace_now(void) { return __rdtsc(); }

static void reader_counted(ou_press_t *p, ou_worker_t *w)
{
    ou_press_grp_cfg_t *g = &p->cfg.g[w->grp];
    w->completed = 0;
    w->exhausted = 0;
    w->cursor_begin = w->cursor;
    w->release_ns = now_ns();
    /* A group the caller did not SELECT does nothing -- see the header on why
     * this is not the same as a zero pacing fraction. */
    if (!g->enabled || !p->run_grp[w->grp] || w->nidx == 0) {
        w->stop_ns = w->release_ns; return;
    }

    uint64_t period = p->period[w->grp];
    uint64_t dl = p->deadline_tsc;
    uint64_t s = 0, done = 0;

    if (period == 0) {
        /* UNPACED: no delay branch at all in the loop. The deadline is only
         * checked every OU_PRESS_BURST ops. */
        while (pace_now() < dl) {
            if (w->cursor + OU_PRESS_BURST > w->nidx) { w->exhausted = 1; break; }
            for (int k = 0; k < OU_PRESS_BURST; k++)
                s += consume(w, g, (size_t)w->cursor++);
            done += OU_PRESS_BURST;
        }
    } else {
        uint64_t next = pace_now();
        for (;;) {
            uint64_t t = pace_now();
            if (t >= dl) break;
            if (w->cursor + OU_PRESS_BURST > w->nidx) { w->exhausted = 1; break; }
            for (int k = 0; k < OU_PRESS_BURST; k++)
                s += consume(w, g, (size_t)w->cursor++);
            done += OU_PRESS_BURST;
            /* DEADLINE pacing, not sleep-per-burst: `next` advances by the
             * burst's worth of period whether or not the burst overran, so
             * the cursor cannot drift away from the target rate over a long
             * window -- and a rung the machine cannot reach degrades to
             * "as fast as possible" instead of to a wrong rate. */
            next += period * OU_PRESS_BURST;
            while ((t = pace_now()) < next) {
                if (t >= dl) break;
                _mm_pause();
            }
        }
    }
    w->stop_ns = now_ns();
    w->completed = done;
    w->sink += s;
}

static void *worker_main(void *arg)
{
    ou_worker_t *w = (ou_worker_t *)arg;
    ou_press_t  *p = w->p;

    if (p->cfg.pin_freq) plat_cpu_pin_and_ramp(w->cpu);
    else                 plat_cpu_pin(w->cpu);

    uint64_t seen = 0;
    for (;;) {
        uint64_t t0 = now_ns();
        pthread_mutex_lock(&p->mu);
        while (p->epoch == seen) pthread_cond_wait(&p->cv_go, &p->mu);
        seen = p->epoch;
        int cmd = p->cmd;
        pthread_mutex_unlock(&p->mu);
        w->wait_ns = now_ns() - t0;

        if (cmd == CMD_EXIT) { p->exiting = 1; break; }

        switch (cmd) {
        case OU_PS_REARM:
            reader_rearm(p, w);
            break;
        case OU_PS_WARMUP:
            reader_warmup(p, w);
            break;
        case OU_PS_COUNTED:
            /* Armed while frozen; the caller's single store releases us. */
            while (!p->go && !p->exiting) _mm_pause();
            reader_counted(p, w);
            break;
        default:
            break;
        }

        /* THE ACK IS LOCK-FREE, AND THAT IS ABOUT THE SHUTTER.
         * Thirty-two workers each taking the mutex and broadcasting costs
         * tens of microseconds, and for the COUNTED phase every one of those
         * microseconds is shutter-open time with no pressure running -- which
         * dilutes counted_ns, the denominator of every rate on the x axis. */
        __atomic_fetch_add(&p->acked, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* ---- open / close ------------------------------------------------------- */

static int build_shards(ou_press_t *p)
{
    for (int g = 0; g < OU_PG_N; g++) {
        ou_press_grp_cfg_t *c = &p->cfg.g[g];
        if (!c->enabled) continue;
        for (int i = 0; i < p->nw; i++) {
            ou_worker_t *w = &p->w[i];
            if (w->grp != g) continue;
            int ncore = c->nreader;
            size_t cap = c->n / (size_t)ncore + 2;
            w->idx = calloc(cap, sizeof *w->idx);
            if (!w->idx) return -1;
            w->nidx = 0;
            for (size_t k = 0; k < c->n; k++) {
                if (ou_press_shard_of(k, ncore) != w->slot) continue;
                if (w->nidx >= cap) break;
                w->idx[w->nidx++] = (uint32_t)k;
            }
            /* THE WALK ORDER IS A FULL-CYCLE PERMUTATION of the shard, so
             * every line is visited exactly once (the "one shot" property)
             * and any prefix is scattered. */
            uint64_t sd = p->cfg.seed ^ (0x9E37ull * (uint64_t)(i + 1))
                                      ^ (0xC2B2ull * (uint64_t)(g + 1));
            uint32_t *tmp = calloc(w->nidx ? w->nidx : 1, sizeof *tmp);
            if (!tmp) return -1;
            for (size_t k = 0; k < w->nidx; k++)
                tmp[k] = w->idx[ou_press_perm_at(k, w->nidx, sd)];
            memcpy(w->idx, tmp, w->nidx * sizeof *tmp);
            free(tmp);
        }
    }
    return 0;
}

ou_press_t *ou_press_open(const ou_press_cfg_t *cfg)
{
    if (!cfg) { errno = EINVAL; return NULL; }
    ou_press_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->cfg = *cfg;
    p->st  = OU_PS_PARKED;

    for (int g = 0; g < OU_PG_N; g++) {
        const ou_press_grp_cfg_t *c = &cfg->g[g];
        if (!c->enabled) continue;
        /* AN ENABLED GROUP WITH NO READER is refused rather than tolerated:
         * it would report `armed`, run its whole five-window bracket, and
         * produce zero pressure -- a cell whose only symptom is a flat x
         * axis. */
        if (c->nreader < 1 || c->nreader > OU_PRESS_MAX_CORES ||
            !c->lines || c->n == 0) { free(p); errno = EINVAL; return NULL; }
        p->nw += c->nreader;
    }
    if (p->nw == 0) return p;              /* fully parked is legal */

    p->w = calloc((size_t)p->nw, sizeof *p->w);
    if (!p->w) { free(p); return NULL; }

    int i = 0;
    for (int g = 0; g < OU_PG_N; g++) {
        const ou_press_grp_cfg_t *c = &cfg->g[g];
        if (!c->enabled) continue;
        for (int k = 0; k < c->nreader; k++, i++) {
            p->w[i] = (ou_worker_t){ .p = p, .grp = g,
                                     .slot = k, .cpu = c->reader_cpu[k] };
        }
    }

    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv_go, NULL);
    pthread_cond_init(&p->cv_done, NULL);

    if (build_shards(p) != 0) { ou_press_close(p); return NULL; }

    for (int k = 0; k < p->nw; k++)
        if (pthread_create(&p->w[k].th, NULL, worker_main, &p->w[k]) != 0) {
            p->nw = k;                     /* only the created ones join */
            ou_press_close(p);
            return NULL;
        }
    p->running = 1;
    return p;
}

void ou_press_close(ou_press_t *p)
{
    if (!p) return;
    if (p->w) {
        if (p->running) {
            p->exiting = 1;
            p->go = 1;                 /* free anyone spinning on the release */
            pthread_mutex_lock(&p->mu);
            p->cmd = CMD_EXIT;
            p->epoch++;
            pthread_cond_broadcast(&p->cv_go);
            pthread_mutex_unlock(&p->mu);
            for (int i = 0; i < p->nw; i++) pthread_join(p->w[i].th, NULL);
        }
        for (int i = 0; i < p->nw; i++) free(p->w[i].idx);
        free(p->w);
    }
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv_go);
    pthread_cond_destroy(&p->cv_done);
    free(p);
}

/* ---- the phase driver --------------------------------------------------- */

/* Release every worker for one phase and block until all have acked. The
 * COUNTED phase is the one exception: it must return immediately so the
 * caller can drive its probe inside the window. */
static int run_phase(ou_press_t *p, int cmd, int wait_for_ack)
{
    pthread_mutex_lock(&p->mu);
    __atomic_store_n(&p->acked, 0, __ATOMIC_RELEASE);
    p->cmd   = cmd;
    p->epoch++;
    pthread_cond_broadcast(&p->cv_go);
    pthread_mutex_unlock(&p->mu);
    if (wait_for_ack) ou_press_join(p);
    return 0;
}

/* Spin until every worker has acked the current phase. */
void ou_press_join(ou_press_t *p)
{
    if (!p || !p->nw) return;
    while (__atomic_load_n(&p->acked, __ATOMIC_ACQUIRE) < p->nw) _mm_pause();
}

static int step(ou_press_t *p, ou_press_state_t to)
{
    if (!ou_press_fsm_ok(p->st, to)) {
        fprintf(stderr, "ou_press: ILLEGAL transition %s -> %s\n",
                ou_press_state_name(p->st), ou_press_state_name(to));
        return -1;
    }
    p->st = to;
    return 0;
}

int ou_press_rearm(ou_press_t *p, uint64_t warmup_ops)
{
    if (!p) return -1;
    if (p->st == OU_PS_DONE && step(p, OU_PS_PARKED) != 0) return -1;
    if (step(p, OU_PS_REARM) != 0) return -1;
    for (int g = 0; g < OU_PG_N; g++) p->flushed_lines[g] = 0;
    if (p->nw) run_phase(p, OU_PS_REARM, 1);
    if (step(p, OU_PS_READY) != 0) return -1;

    if (warmup_ops) {
        if (step(p, OU_PS_WARMUP) != 0) return -1;
        p->warmup_ops = warmup_ops;
        if (p->nw) run_phase(p, OU_PS_WARMUP, 1);
        if (step(p, OU_PS_READY) != 0) return -1;
    }

    /* ARM the counted phase now, while the caller still has the counters
     * frozen: the workers wake through the condvar here and then SPIN on
     * p->go, so ou_press_start() costs one store instead of 32 thread wakes
     * inside the shutter. */
    p->go = 0;
    if (p->nw) run_phase(p, OU_PS_COUNTED, 0);
    return 0;
}

int ou_press_start(ou_press_t *p, const int *run, const double *frac,
                   const double *ceiling_ops_s, uint64_t dur_ns)
{
    if (!p || !run || !frac || !ceiling_ops_s) return -1;
    if (step(p, OU_PS_COUNTED) != 0) return -1;

    double tpn = host_timer_tsc_per_ns();
    for (int g = 0; g < OU_PG_N; g++) {
        p->run_grp[g] = p->cfg.g[g].enabled && run[g];
        p->period[g] = p->run_grp[g]
            ? ou_press_period_ticks(frac[g], ceiling_ops_s[g],
                                    p->cfg.g[g].nreader, tpn)
            : 0;
    }

    p->deadline_tsc = host_tsc_begin() + (uint64_t)((double)dur_ns * tpn);
    p->span_begin_ns = now_ns();
    __atomic_store_n(&p->go, 1, __ATOMIC_RELEASE);   /* the release */
    return 0;
}

int ou_press_wait(ou_press_t *p, ou_press_res_t *out)
{
    if (!p) return -1;
    ou_press_join(p);
    p->span_end_ns = now_ns();
    p->go = 0;
    if (step(p, OU_PS_DONE) != 0) return -1;
    if (step(p, OU_PS_PARKED) != 0) return -1;

    if (out) {
        memset(out, 0, sizeof *out);
        uint64_t first = 0, last = 0, worst_wait = 0;
        for (int i = 0; i < p->nw; i++) {
            ou_worker_t *w = &p->w[i];
            if (w->wait_ns > worst_wait) worst_wait = w->wait_ns;
            out->completed[w->grp]    += w->completed;
            out->cursor_end[w->grp]   += w->cursor;
            out->cursor_begin[w->grp] += w->cursor_begin;
            out->exhausted[w->grp]    += w->exhausted;
            if (!first || (w->release_ns && w->release_ns < first))
                first = w->release_ns;
            if (w->stop_ns > last) last = w->stop_ns;
        }
        for (int g = 0; g < OU_PG_N; g++)
            out->flushed_lines[g] = p->flushed_lines[g];
        out->span_ns = (last > first) ? last - first
                                      : p->span_end_ns - p->span_begin_ns;
        out->barrier_wait_ns = worst_wait;
    }
    return 0;
}

ou_press_state_t ou_press_state(const ou_press_t *p)
{ return p ? p->st : OU_PS_PARKED; }

int ou_press_armed(const ou_press_t *p)
{
    if (!p) return 0;
    for (int g = 0; g < OU_PG_N; g++) if (p->cfg.g[g].enabled) return 1;
    return 0;
}
