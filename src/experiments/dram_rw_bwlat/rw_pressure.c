/**
 * File: src/experiments/dram_rw_bwlat/rw_pressure.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The host pressure pool. See rw_pressure.h for the contract and for why
 *   this is a second actor rather than a mode added to gd_press.c.
 *
 *   THE WORKER LOOP SITS INSIDE ITS OWN AVX2 REGION. gcc will not inline a
 *   target("avx2") function into a caller without the attribute, so without
 *   the pragma every NT line would become a real call with an __m256i on the
 *   stack -- a large, silent slowdown that shifts the whole x axis down with
 *   nothing reporting it. That is also why there is no -mavx2 in module.mk:
 *   a directory-wide flag changes codegen for every file in the directory.
 */

#include "rw_pressure.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <immintrin.h>

#include "platform/plat_cpu.h"
#include "platform/plat_pace.h"
#include "platform/plat_timer.h"

#include "../home_interference/hi_chain.h"
#include "../home_interference/hi_flush.h"
#include "rw_nt.h"

#define RW_LINE 64L

/* A dependent splitmix64 step measures ~1.5 ns on this box, so 4096 of them is
 * ~6 us: short enough that the park budget never notices, long enough that the
 * `go` load is nowhere near the loop's critical path. */
#define RW_BALLAST_BATCH 4096

/* Wall-clock ceiling on rw_press_end(). Same value as gd_press / hi_interf. */
#define RW_PARK_TIMEOUT_S 5.0

static double rw_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void rw_sleepf(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

const char *rw_press_mode_name(rw_press_mode_t m)
{
    switch (m) {
    case RW_PRESS_BALLAST:  return "ballast";
    case RW_PRESS_READ:     return "read";
    case RW_PRESS_WRITE_NT: return "write_nt";
    default:                return "?";
    }
}

/* ---- control block and workers ------------------------------------------ */

/* One cache line per field: `go` is loaded by every worker on every token and
 * `stop` once per park iteration, so sharing a line would put the two into a
 * ping-pong between the workers and the conductor. */
struct rw_press_ctl {
    volatile uint64_t go;
    char pad0[64 - sizeof(uint64_t)];
    volatile uint64_t stop;
    char pad1[64 - sizeof(uint64_t)];
} __attribute__((aligned(64)));

struct rw_press_worker {
    struct rw_press_ctl *ctl;
    pthread_t            thr;
    int                  cpu;
    int                  tid;
    int                  pin_freq;
    int                  prefetch_off;
    uint64_t             wr_pattern;

    /* Set by arm() while parked; read after the worker sees go == 1, which
     * the release fence in rw_press_go() orders behind them. */
    volatile int         mode;
    /* The POINTER is volatile, not just its target: the worker re-reads it
     * once per window across a park spin, and a compiler allowed to cache it
     * in a register would run the next window over the PREVIOUS window's
     * lines -- a wrap wearing another name. */
    volatile uint64_t ** volatile lines;
    volatile long        n;
    volatile long        group;
    volatile uint64_t    tok_q;
    volatile double      ticks_per_op;

    volatile long        cursor;
    volatile uint64_t    lines_done;
    volatile uint64_t    wraps;
    volatile int         no_wrap;
    volatile uint64_t    t0, t1;
    volatile int         starved;

    volatile int         ready;
    volatile int         parked;
    volatile int         pin_err;

    /* THIS worker's sink. A file-scope sink RMW'd by every worker is one
     * cache line hit once per swept line; that landed 34 M inserts/s on a
     * control CHA on this rig once already and no gate fired. */
    volatile uint64_t    sink;
} __attribute__((aligned(64)));

struct rw_press {
    struct rw_press_ctl    *ctl;
    struct rw_press_worker *w;
    int                     nworker;
    int                     group;
    int                     align_err;
    int                     running;
};

/* ---- the inner loops ---------------------------------------------------- */

/* Issue @g INDEPENDENT loads and fold them into @sink.
 *
 * Four accumulators, not one: a single accumulator makes every load depend on
 * the previous add, which serialises the token into ONE outstanding miss and
 * caps a worker at a line per memory round trip -- ~0.6 GB/s, below most of
 * the ladder. The memory-level parallelism inside a token is the whole point
 * of a token bigger than one line. This mirrors gd_press_issue() exactly so
 * the read panel stays comparable with the predecessor's.
 *
 * The loads are volatile, so nothing may drop, reorder or coalesce them; the
 * sink keeps the ARITHMETIC live, not the loads. */
static inline void rw_press_issue(volatile uint64_t **lines, long c, long g,
                                  volatile uint64_t *sink)
{
    uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    long i = 0;

    for (; i + 4 <= g; i += 4) {
        a0 += *lines[c + i + 0];
        a1 += *lines[c + i + 1];
        a2 += *lines[c + i + 2];
        a3 += *lines[c + i + 3];
    }
    for (; i < g; i++)
        a0 += *lines[c + i];

    *sink += a0 + a1 + a2 + a3;
}

/* Hold the core busy without touching memory. @acc is folded into the sink
 * ONCE, on exit: a per-iteration store would put an L1 access in a loop whose
 * entire purpose is that it has none. */
static void rw_press_ballast(struct rw_press_worker *w)
{
    struct rw_press_ctl *ctl = w->ctl;
    uint64_t s   = 0x9E3779B97F4A7C15ull * (uint64_t)(w->tid + 1);
    uint64_t acc = 0;

    while (ctl->go) {
        for (int i = 0; i < RW_BALLAST_BATCH; i++)
            acc ^= hi_mix64(&s);
    }
    w->sink += acc;
}

/* One traffic window. Returns 1 when the worker ran off the end of its slice.
 *
 * The AVX2 region covers the WHOLE loop so rw_nt_group() inlines into it. */
#pragma GCC push_options
#pragma GCC target("avx2")
static int rw_press_traffic_window(struct rw_press_worker *w)
{
    struct rw_press_ctl *ctl   = w->ctl;
    volatile uint64_t  **lines = w->lines;
    const long           n     = w->n;
    const long           g     = w->group;
    const int            wr    = (w->mode == RW_PRESS_WRITE_NT);
    const __m256i        v     = _mm256_set1_epi64x((long long)w->wr_pattern);

    plat_pace_t pace;
    plat_pace_init(&pace, w->tok_q);

    long c = 0, done = 0;
    int  starved = 0;
    uint64_t wraps = 0;

    w->t0 = host_tsc_begin();
    while (ctl->go) {
        /* Never leave the cursor mid-token: a partial token would make the
         * per-token byte accounting the pacer relies on untrue. Wrap on a
         * token boundary instead. */
        if (c + g > n) {
            if (w->no_wrap) { starved = 1; break; }
            c = 0;
            wraps++;
        }
        if (plat_pace_wait(&pace, &ctl->go)) break;

        if (wr) rw_nt_group(lines, c, g, v);       /* g stores, then sfence */
        else    rw_press_issue(lines, c, g, &w->sink);

        c    += g;
        done += g;
    }
    /* The last token's write-combining buffers must retire INSIDE [t0, t1).
     * Without this the tail bytes land after the window closes; the error is
     * bounded by one token per worker, which is negligible over a long window
     * and material over the short solo/ambient ones the subtraction depends
     * on. Harmless in READ mode. */
    _mm_sfence();
    w->t1 = host_tsc_end(w->t0) + w->t0;

    w->cursor     = c;
    w->lines_done = (uint64_t)done;
    w->wraps      = wraps;
    return starved;
}
#pragma GCC pop_options

/* ---- the worker thread -------------------------------------------------- */

static void *rw_press_thread(void *arg)
{
    struct rw_press_worker *w   = arg;
    struct rw_press_ctl    *ctl = w->ctl;

    /* plat_cpu_pin_and_ramp() returns the achieved bracket floor, and 0 on
     * FAILURE -- the convention is inverted relative to plat_cpu_pin(). */
    if (w->pin_freq) {
        if (plat_cpu_pin_and_ramp(w->cpu) == 0) w->pin_err = 1;
    } else {
        if (plat_cpu_pin(w->cpu) != 0) w->pin_err = 1;
    }
    if (w->prefetch_off) plat_cpu_prefetch_off(w->cpu);

    w->ready = 1;

    for (;;) {
        w->parked = 1;
        while (!ctl->go) {
            if (ctl->stop) return NULL;
            _mm_pause();
        }
        w->parked = 0;
        /* Acquire: everything arm() wrote must be visible before we read it. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);

        if (w->mode == RW_PRESS_BALLAST) {
            w->t0 = host_tsc_begin();
            rw_press_ballast(w);
            w->t1 = host_tsc_end(w->t0) + w->t0;
        } else {
            w->starved = rw_press_traffic_window(w);
            /* Ran out of slice: hold the core busy for the rest of the window
             * so the awake-core count stays constant, and let the gate void
             * the cell. Going idle here would change the turbo bin mid-window. */
            if (w->starved) rw_press_ballast(w);
        }
    }
}

/* ---- lifecycle ---------------------------------------------------------- */

int rw_press_start(rw_press_t **out, const rw_press_cfg_t *cfg)
{
    if (!out || !cfg || cfg->nworker <= 0 || !cfg->cpus) return -1;
    *out = NULL;

    rw_press_t *p = calloc(1, sizeof *p);
    if (!p) return -1;

    if (posix_memalign((void **)&p->ctl, 64, sizeof *p->ctl) != 0 || !p->ctl) {
        free(p);
        return -1;
    }
    memset(p->ctl, 0, sizeof *p->ctl);

    if (posix_memalign((void **)&p->w, 64,
                       (size_t)cfg->nworker * sizeof *p->w) != 0 || !p->w) {
        free(p->ctl);
        free(p);
        return -1;
    }
    memset(p->w, 0, (size_t)cfg->nworker * sizeof *p->w);

    p->nworker = cfg->nworker;
    p->group   = cfg->group > 0 ? cfg->group : RW_PRESS_GROUP_DEF;

    hi_flush_init();

    for (int i = 0; i < cfg->nworker; i++) {
        struct rw_press_worker *w = &p->w[i];
        w->ctl          = p->ctl;
        w->cpu          = cfg->cpus[i];
        w->tid          = i;
        w->pin_freq     = cfg->pin_freq;
        w->prefetch_off = cfg->prefetch_off;
        w->wr_pattern   = cfg->wr_pattern;
        w->no_wrap      = cfg->no_wrap;
        w->mode         = RW_PRESS_BALLAST;
        if (pthread_create(&w->thr, NULL, rw_press_thread, w) != 0) {
            fprintf(stderr, "[rw_press] worker %d: pthread_create: %s\n",
                    i, strerror(errno));
            p->nworker = i;      /* only the ones that exist */
            p->running = 1;
            rw_press_quit(p);
            return -1;
        }
    }
    p->running = 1;

    /* Wait for every worker to be pinned and in its loop, so the first arm()
     * cannot race a thread that has not read its cpu yet. */
    double t0 = rw_now_s();
    for (;;) {
        int ready = 0;
        for (int i = 0; i < p->nworker; i++) ready += p->w[i].ready ? 1 : 0;
        if (ready == p->nworker) break;
        if (rw_now_s() - t0 > 30.0) {
            fprintf(stderr, "[rw_press] only %d of %d workers came up\n",
                    ready, p->nworker);
            rw_press_quit(p);
            return -1;
        }
        rw_sleepf(0.005);
    }

    *out = p;
    return 0;
}

int rw_press_prepare(const rw_slice_t *whole, uint64_t wr_pattern)
{
    if (!whole || !whole->lines || whole->n <= 0) return -1;

    if (!rw_nt_slice_aligned(whole->lines, whole->n)) {
        fprintf(stderr, "[rw_press] prepare: slice has a line that is not "
                        "64 B aligned; refusing (a rounded address is a "
                        "different line than the pool classified)\n");
        return -1;
    }

    /* Fault and pattern every line. Ordinary stores here on purpose: this is
     * setup, and it must leave the lines in a known state. */
    for (long i = 0; i < whole->n; i++) {
        volatile uint64_t *l = whole->lines[i];
        for (long k = 0; k < RW_LINE / (long)sizeof(uint64_t); k++)
            l[k] = wr_pattern;
    }

    /* FLUSH LAST. An NT store to a line dirty in some cache does not bypass
     * coherence -- it forces a writeback, which would put read traffic in a
     * window whose x axis is a direction. */
    for (long i = 0; i < whole->n; i++)
        hi_flush_line(whole->lines[i]);
    _mm_mfence();

    return 0;
}

int rw_press_arm(rw_press_t *p, const rw_slice_t *per_worker,
                 rw_press_mode_t mode, double target_bps)
{
    if (!p) return -1;

    long g = p->group;
    uint64_t tok_q = 0;
    double tpo = 0.0;

    p->align_err = 0;

    if (mode != RW_PRESS_BALLAST) {
        if (mode == RW_PRESS_WRITE_NT && g > RW_PRESS_GROUP_WR_MAX) {
            fprintf(stderr, "[rw_press] arm: write group %ld exceeds %d "
                            "write-combining buffers; the per-token byte "
                            "accounting would stop being exact\n",
                    g, RW_PRESS_GROUP_WR_MAX);
            return -1;
        }
        if (target_bps == 0.0) {
            fprintf(stderr, "[rw_press] arm: target 0 in %s mode -- use "
                            "RW_PRESS_BALLAST for the matched-solo window\n",
                    rw_press_mode_name(mode));
            return -1;
        }
        if (!per_worker) return -1;

        for (int i = 0; i < p->nworker; i++) {
            if (!per_worker[i].lines || per_worker[i].n < g) {
                fprintf(stderr, "[rw_press] arm: worker %d slice is %ld lines, "
                                "below one %ld-line token\n",
                        i, per_worker[i].n, g);
                return -1;
            }
            if (mode == RW_PRESS_WRITE_NT &&
                !rw_nt_slice_aligned(per_worker[i].lines, per_worker[i].n)) {
                fprintf(stderr, "[rw_press] arm: worker %d has a line that is "
                                "not 64 B aligned; _mm256_stream_si256 would "
                                "fault inside a pinned worker\n", i);
                p->align_err = 1;
                return -1;
            }
        }

        if (target_bps > 0.0) {
            double tpn = host_timer_tsc_per_ns();
            if (!(tpn > 0.0)) {
                fprintf(stderr, "[rw_press] arm: host_timer_calibrate() has "
                                "not run; cannot pace\n");
                return -1;
            }
            tok_q = plat_pace_token_q16(target_bps, p->nworker, RW_LINE, g, tpn);
            if (!tok_q) {
                fprintf(stderr, "[rw_press] arm: pacer refused %.3g B/s over "
                                "%d workers\n", target_bps, p->nworker);
                return -1;
            }
            tpo = (double)tok_q / (double)g / (double)(1u << PLAT_PACE_QBITS);
        }
        /* target_bps < 0: unpaced, tok_q stays 0. */
    }

    for (int i = 0; i < p->nworker; i++) {
        struct rw_press_worker *w = &p->w[i];
        w->mode         = (int)mode;
        w->group        = g;
        w->tok_q        = tok_q;
        w->ticks_per_op = tpo;
        if (mode == RW_PRESS_BALLAST) {
            /* NULL so a mis-set mode faults instead of silently re-reading a
             * stale window's lines. */
            w->lines = NULL;
            w->n     = 0;
        } else {
            w->lines = per_worker[i].lines;
            w->n     = per_worker[i].n;
        }
        w->cursor     = 0;
        w->lines_done = 0;
        w->wraps      = 0;
        w->t0 = w->t1 = 0;
        w->starved    = 0;
    }
    return 0;
}

void rw_press_go(rw_press_t *p)
{
    if (!p) return;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p->ctl->go = 1;
}

int rw_press_end(rw_press_t *p)
{
    if (!p) return -1;
    p->ctl->go = 0;

    double t0 = rw_now_s();
    for (;;) {
        int parked = 0;
        for (int i = 0; i < p->nworker; i++) parked += p->w[i].parked ? 1 : 0;
        if (parked == p->nworker) break;
        if (rw_now_s() - t0 > RW_PARK_TIMEOUT_S) {
            fprintf(stderr, "[rw_press] end: only %d of %d workers parked in "
                            "%.0f s; the counters are NOT stable\n",
                    parked, p->nworker, RW_PARK_TIMEOUT_S);
            return -1;
        }
        _mm_pause();
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return 0;
}

/* ---- counters ----------------------------------------------------------- */

uint64_t rw_press_lines(const rw_press_t *p)
{
    if (!p) return 0;
    uint64_t s = 0;
    for (int i = 0; i < p->nworker; i++) s += p->w[i].lines_done;
    return s;
}

uint64_t rw_press_bytes(const rw_press_t *p)
{
    return rw_press_lines(p) * (uint64_t)RW_LINE;
}

uint64_t rw_press_ns(const rw_press_t *p)
{
    if (!p) return 0;
    uint64_t widest = 0;
    for (int i = 0; i < p->nworker; i++) {
        uint64_t t0 = p->w[i].t0, t1 = p->w[i].t1;
        if (t1 > t0 && t1 - t0 > widest) widest = t1 - t0;
    }
    return host_tsc_to_ns(widest);
}

int rw_press_starved(const rw_press_t *p)
{
    if (!p) return 0;
    for (int i = 0; i < p->nworker; i++) if (p->w[i].starved) return 1;
    return 0;
}

uint64_t rw_press_wraps(const rw_press_t *p)
{
    if (!p) return 0;
    uint64_t mx = 0;
    for (int i = 0; i < p->nworker; i++) if (p->w[i].wraps > mx) mx = p->w[i].wraps;
    return mx;
}

int rw_press_align_err(const rw_press_t *p) { return p ? p->align_err : 0; }

int rw_press_pin_err(const rw_press_t *p)
{
    if (!p) return 0;
    for (int i = 0; i < p->nworker; i++) if (p->w[i].pin_err) return 1;
    return 0;
}

rw_press_mode_t rw_press_mode(const rw_press_t *p)
{
    return p && p->nworker ? (rw_press_mode_t)p->w[0].mode : RW_PRESS_BALLAST;
}

int rw_press_group(const rw_press_t *p) { return p ? p->group : 0; }

double rw_press_ticks_per_op(const rw_press_t *p)
{
    return (p && p->nworker) ? p->w[0].ticks_per_op : 0.0;
}

void rw_press_quit(rw_press_t *p)
{
    if (!p) return;
    if (p->running) {
        /* go = 0 FIRST: a worker only tests stop from its park spin, so
         * setting stop while go is 1 hangs the join. */
        p->ctl->go   = 0;
        p->ctl->stop = 1;
        for (int i = 0; i < p->nworker; i++)
            pthread_join(p->w[i].thr, NULL);
        p->running = 0;
    }
    free(p->w);
    free(p->ctl);
    free(p);
}
