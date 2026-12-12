/**
 * File: src/experiments/hitme_bwlat/hb_press.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The turnover-pressure worker pool declared in hb_press.h. See that header
 *   for the no-sync contract, which is the part of this file that is a
 *   MEASUREMENT PROPERTY rather than an implementation detail.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <immintrin.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/plat_cpu.h"
#include "platform/plat_timer.h"

#include "hb_press.h"

#define HB_READY_TIMEOUT_S 30.0
#define HB_PARK_TIMEOUT_S  10.0

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static double now_s(void) { return (double)now_ns() / 1e9; }

static void sleep_s(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

/* splitmix64 -- one call, no state, so a worker's stream is a pure function of
 * (run seed, pair, side). Deterministic across reps is the point: the manifest
 * records the seed and the run replays. */
static uint64_t mix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

/* A FULL-CYCLE affine permutation of [0, n): idx(k) = (a*k + b) mod n with
 * gcd(a, n) = 1. Full cycle is the property the shard footprint depends on --
 * a stream that revisits a subset would make the shard effectively smaller
 * than the manifest says, and the turnover rate would be attributed to the
 * wrong number of lines. tests/unit/hb_press_test.c proves it exhaustively. */
static uint64_t gcd64(uint64_t a, uint64_t b)
{
    while (b) { uint64_t t = a % b; a = b; b = t; }
    return a;
}

size_t hb_press_perm_at(uint64_t stream_seed, size_t n, size_t k)
{
    if (n == 0) return 0;
    if (n == 1) return 0;
    uint64_t a = (mix64(stream_seed) % (uint64_t)n) | 1ULL;
    while (gcd64(a, (uint64_t)n) != 1) { a += 2; if (a >= (uint64_t)n) a = 1; }
    uint64_t b = mix64(stream_seed ^ 0xA5A5A5A5A5A5A5A5ULL) % (uint64_t)n;
    return (size_t)((a * (uint64_t)k + b) % (uint64_t)n);
}

typedef struct {
    /* --- set once, read by the worker at wake, then only locals --------- */
    void            **line;        /* this pair's shard                     */
    size_t            nlines;
    uint64_t          stream;      /* permutation stream seed               */
    int               cpu;
    int               pkg;
    int               side;        /* 0 = home socket, 1 = far socket       */

    /* --- the handshake -------------------------------------------------- */
    pthread_t         thr;
    volatile int      ready, pin_err, parked, quit;
    volatile uint64_t gen_seen;    /* worker -> main: the gen it last ran   */

    /* --- published accounting; the worker's OWN line, never shared ------ */
    volatile uint64_t completed;   /* attempted writes retired              */
    volatile uint64_t chunks;
    volatile uint64_t sink;        /* PER-WORKER. A file-scope sink would put
                                    * every worker's RMW on ONE line and aim
                                    * a coherence storm at whatever CHA that
                                    * line homed on -- measured 2026-08-27,
                                    * 34.1 M ins/s on a control CHA. */
    struct hb_press  *pool;
} __attribute__((aligned(64))) hb_worker_t;

struct hb_press {
    hb_press_cfg_t cfg;
    hb_worker_t   *w;
    int            nw;

    /* The ONLY shared line, and the workers read it exclusively from the
     * PARK SPIN -- i.e. outside every measurement window (see the header's
     * no-sync contract). */
    struct {
        volatile uint64_t gen;         char p0[64 - sizeof(uint64_t)];
        volatile uint64_t run_until;   char p1[64 - sizeof(uint64_t)];
        volatile uint64_t period_ns;   char p2[64 - sizeof(uint64_t)];
        volatile uint64_t start_ns;    char p3[64 - sizeof(uint64_t)];
    } __attribute__((aligned(64))) ctl;

    /* release/join state; main-thread only, never read by a worker. */
    double   win_ms, win_target;
    uint64_t win_t0;
    int      win_open;
};

static void *hb_worker_fn(void *argp)
{
    hb_worker_t *w = (hb_worker_t *)argp;
    struct hb_press *p = w->pool;

    /* plat_cpu_pin_and_ramp returns 0 on a PIN FAILURE. An unpinned writer
     * floats across sockets: it stops being "the S1 half of pair i" and the
     * turnover it is supposed to create silently stops happening. Fatal. */
    w->pin_err = (plat_cpu_pin_and_ramp(w->cpu) == 0);
    w->ready   = 1;

    uint64_t seen = 0;
    for (;;) {
        /* ---- PARK SPIN: the one place a shared line is read ------------ */
        w->parked = 1;
        while (p->ctl.gen == seen && !w->quit) _mm_pause();
        if (w->quit) break;
        seen = p->ctl.gen;
        w->parked = 0;

        /* Copy every control value into locals ONCE. Nothing below this line
         * touches p->ctl again -- that is the no-sync contract. */
        const uint64_t run_until = p->ctl.run_until;
        const uint64_t period    = p->ctl.period_ns;   /* per chunk, 0=free  */
        const uint64_t t0        = p->ctl.start_ns;
        void *const   *line      = w->line;
        const size_t   nlines    = w->nlines;
        const uint64_t stream    = w->stream;

        if (nlines == 0 || run_until == 0) { w->gen_seen = seen; continue; }

        uint64_t k = 0, done = 0, nchunk = 0, acc = 0;
        for (;;) {
            for (unsigned i = 0; i < HB_PRESS_CHUNK; i++) {
                size_t idx = hb_press_perm_at(stream, nlines, k++);
                _Atomic uint64_t *q = (_Atomic uint64_t *)line[idx];
                atomic_store_explicit(q, (stream ^ k), memory_order_relaxed);
            }
            /* One LOCAL fence per chunk. It defines this worker's completion
             * and accounting boundary; it carries no token to the other
             * socket and is not a communication (ds section 3.4). */
            _mm_mfence();
            done   += HB_PRESS_CHUNK;
            nchunk += 1;
            acc    ^= (uint64_t)line[0];

            uint64_t now = now_ns();
            if (now >= run_until) break;
            if (period) {
                uint64_t dl = t0 + nchunk * period;
                while (now < dl && now < run_until) {
                    if (dl - now > 200000ULL) {
                        struct timespec ts = { 0, (long)(dl - now - 50000ULL) };
                        nanosleep(&ts, NULL);
                    } else {
                        _mm_pause();
                    }
                    now = now_ns();
                }
                if (now >= run_until) break;
            }
        }
        _mm_mfence();                  /* the final publish boundary        */
        w->completed = done;
        w->chunks    = nchunk;
        w->sink     ^= acc;
        w->gen_seen  = seen;
    }
    w->parked = 1;
    return NULL;
}

hb_press_t *hb_press_start(const hb_press_cfg_t *cfg)
{
    if (!cfg || cfg->npairs <= 0 || cfg->npairs > HB_PRESS_MAX_PAIRS ||
        !cfg->shard_virt || cfg->shard_lines == 0)
        return NULL;
    /* A locked fallback would change the opcode and the serialisation, which
     * is the very thing under measurement (ds section 9). ATOMIC_LLONG_LOCK_FREE
     * is the compile-time half; the alignment check is the runtime half, since
     * an unaligned _Atomic uint64_t is what would make the implementation take
     * the lock path at all. */
    if (ATOMIC_LLONG_LOCK_FREE != 2 ||
        ((uintptr_t)cfg->shard_virt[0] & 7u) != 0) {
        fprintf(stderr, "REFUSED: 64-bit atomics are not lock free here (or the "
                "shard is misaligned); a locked fallback would change the very "
                "opcode under test\n");
        return NULL;
    }

    hb_press_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->cfg = *cfg;
    p->nw  = cfg->npairs * 2;
    if (posix_memalign((void **)&p->w, 64, (size_t)p->nw * sizeof *p->w) != 0) {
        free(p); return NULL;
    }
    memset(p->w, 0, (size_t)p->nw * sizeof *p->w);

    for (int i = 0; i < cfg->npairs; i++) {
        for (int side = 0; side < 2; side++) {
            hb_worker_t *w = &p->w[i * 2 + side];
            w->pool   = p;
            w->line   = cfg->shard_virt + (size_t)i * cfg->shard_lines;
            w->nlines = cfg->shard_lines;
            w->side   = side;
            w->cpu    = side ? cfg->cpu_s1[i] : cfg->cpu_s0[i];
            w->pkg    = plat_cpu_pkg(w->cpu);
            w->parked = 1;
            /* Distinct stream per (seed, pair, side): the two halves of a
             * pair MUST NOT walk the same order at the same speed or they
             * lock step and one side owns the shard for long stretches
             * (ds section 9). */
            w->stream = mix64(cfg->seed ^ ((uint64_t)i << 8) ^ (uint64_t)side
                              ^ (side ? 0xD1B54A32D192ED03ULL : 0x2545F4914F6CDD1DULL));
        }
    }

    for (int i = 0; i < p->nw; i++) {
        if (pthread_create(&p->w[i].thr, NULL, hb_worker_fn, &p->w[i]) != 0) {
            fprintf(stderr, "REFUSED: pressure pthread_create failed\n");
            for (int j = 0; j < i; j++) { p->w[j].quit = 1; }
            for (int j = 0; j < i; j++) pthread_join(p->w[j].thr, NULL);
            free(p->w); free(p);
            return NULL;
        }
    }
    /* Bounded on BOTH failure shapes: never-ready, and ready-but-unpinned. */
    for (int i = 0; i < p->nw; i++) {
        double t0 = now_s();
        while (!p->w[i].ready && now_s() - t0 < HB_READY_TIMEOUT_S) sleep_s(0.001);
        if (!p->w[i].ready || p->w[i].pin_err) {
            fprintf(stderr, "REFUSED: pressure worker on cpu %d %s\n", p->w[i].cpu,
                    p->w[i].ready ? "could not pin" : "never became ready");
            hb_press_stop(p);
            return NULL;
        }
    }
    return p;
}

int hb_press_release(hb_press_t *p, double ms, double target_attempt_mops)
{
    if (!p || ms <= 0.0) return -1;
    p->win_ms      = ms;
    p->win_target  = target_attempt_mops;
    p->win_t0      = now_ns();

    if (target_attempt_mops == 0.0) {
        /* PARKED: the matched-solo window. The workers exist, are pinned and
         * are ramped -- the topology is identical -- they simply do not run,
         * which is what makes this a matched control rather than a different
         * machine. */
        p->win_open = 1;
        return 0;
    }

    for (int i = 0; i < p->nw; i++) { p->w[i].completed = 0; p->w[i].chunks = 0; }

    uint64_t period = 0;
    if (target_attempt_mops > 0.0) {
        /* Per-worker chunk period. Each worker paces ITSELF against its own
         * clock; nothing is shared, so the pacing cannot become a channel. */
        double per_worker_mops = target_attempt_mops / (double)p->nw;
        if (per_worker_mops > 0.0)
            period = (uint64_t)((double)HB_PRESS_CHUNK * 1e3 / per_worker_mops);
        if (period < 1) period = 1;
    }

    p->ctl.start_ns  = p->win_t0;
    p->ctl.run_until = p->win_t0 + (uint64_t)(ms * 1e6);
    p->ctl.period_ns = period;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    p->ctl.gen += 1;                                 /* THE SHUTTER OPENS   */
    p->win_open = 1;
    return 0;
}

int hb_press_join(hb_press_t *p, hb_press_counts_t *out)
{
    if (!p || !p->win_open) return -1;
    p->win_open = 0;
    if (out) memset(out, 0, sizeof *out);

    if (p->win_target == 0.0) {
        double left = p->win_ms / 1000.0
                    - (double)(now_ns() - p->win_t0) / 1e9;
        if (left > 0.0) sleep_s(left);
        if (out) {
            out->elapsed_ns = now_ns() - p->win_t0;
            out->nworkers   = p->nw;
        }
        return 0;
    }

    double deadline = now_s() + p->win_ms / 1000.0 + HB_PARK_TIMEOUT_S;
    uint64_t gen = p->ctl.gen;
    for (;;) {
        int all = 1;
        for (int i = 0; i < p->nw; i++)
            if (p->w[i].gen_seen != gen || !p->w[i].parked) { all = 0; break; }
        if (all) break;
        if (now_s() > deadline) {
            fprintf(stderr, "[hb_press] window park timeout -- abandoning run\n");
            return -1;
        }
        sleep_s(0.0005);
    }
    uint64_t t1 = now_ns();

    if (out) {
        out->elapsed_ns = t1 - p->win_t0;
        out->nworkers   = p->nw;
        for (int i = 0; i < p->nw; i++) {
            uint64_t c = p->w[i].completed;
            if (c) out->alive_workers++;
            if (p->w[i].side == 0) out->s0_completed_writes += c;
            else                   out->s1_completed_writes += c;
        }
        double el = (double)out->elapsed_ns;
        uint64_t tot = out->s0_completed_writes + out->s1_completed_writes;
        out->attempt_mops = el > 0.0 ? (double)tot * 1e3 / el : 0.0;
        if (p->win_target > 0.0) {
            out->pace_err = (out->attempt_mops - p->win_target) / p->win_target;
            if (out->pace_err < 0) out->pace_err = -out->pace_err;
        }
    }
    return 0;
}

int hb_press_window(hb_press_t *p, double ms, double target_attempt_mops,
                    hb_press_counts_t *out)
{
    if (hb_press_release(p, ms, target_attempt_mops) != 0) return -1;
    return hb_press_join(p, out);
}

int hb_press_rebind(hb_press_t *p, void **shard_virt, uint64_t *shard_phys,
                    size_t shard_lines)
{
    if (!p || !shard_virt || shard_lines == 0) return -1;
    if (p->win_open) return -1;
    for (int i = 0; i < p->nw; i++) if (!p->w[i].parked) return -1;
    p->cfg.shard_virt  = shard_virt;
    p->cfg.shard_phys  = shard_phys;
    p->cfg.shard_lines = shard_lines;
    for (int i = 0; i < p->cfg.npairs; i++)
        for (int side = 0; side < 2; side++) {
            hb_worker_t *w = &p->w[i * 2 + side];
            w->line   = shard_virt + (size_t)i * shard_lines;
            w->nlines = shard_lines;
        }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 0;
}

void hb_press_stop(hb_press_t *p)
{
    if (!p) return;
    if (p->w) {
        for (int i = 0; i < p->nw; i++) p->w[i].quit = 1;
        p->ctl.gen += 1;                    /* wake anything still parked   */
        for (int i = 0; i < p->nw; i++)
            if (p->w[i].thr) pthread_join(p->w[i].thr, NULL);
        free(p->w);
    }
    free(p);
}

int hb_press_contract_ok(const hb_press_t *p, char *why, size_t n)
{
#define FAIL(msg) do { if (why && n) snprintf(why, n, "%s", (msg)); return 0; } while (0)
    if (!p) FAIL("no pool");
    if (ATOMIC_LLONG_LOCK_FREE != 2) FAIL("64-bit atomics not lock free");
    if (((uintptr_t)p->w[0].line[0] & 7u) != 0) FAIL("shard line misaligned");
    for (int i = 0; i < p->cfg.npairs; i++) {
        const hb_worker_t *a = &p->w[i * 2], *b = &p->w[i * 2 + 1];
        if (a->pkg == b->pkg)   FAIL("a pair's two writers are on ONE package");
        if (a->stream == b->stream) FAIL("a pair's two writers share a permutation stream");
        if (a->line != b->line) FAIL("a pair's two writers do not share a shard");
        for (int j = i + 1; j < p->cfg.npairs; j++) {
            const hb_worker_t *c = &p->w[j * 2];
            /* shards are contiguous slices of one array, so a pointer-range
             * overlap test is exact. */
            const void *const *a0 = (const void *const *)a->line;
            const void *const *c0 = (const void *const *)c->line;
            if (a0 < c0 + a->nlines && c0 < a0 + a->nlines)
                FAIL("two pairs share shard lines");
        }
    }
    return 1;
#undef FAIL
}
