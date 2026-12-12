/**
 * File: src/experiments/hitme_bwlat/hb_actor.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The far-socket actor declared in hb_actor.h.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <immintrin.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"

#include "hb_actor.h"

#define HB_LINE 64u

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* THE SILENT EVICTOR. A plain linear sweep does not work on this part: SPR's
 * DRRIP inserts a streaming line at distant re-reference, so the evictor's own
 * lines die first and the target survives in the LLC -- the "evicted" line
 * then answers the probe at ~50 ns and never reaches the home CHA at all.
 * Look REUSABLE instead: three passes over each 8 MiB chunk, visited in a
 * prime-strided order so no stream detector classifies it. The victim is
 * clean, so it still leaves SILENTLY -- the property the stale entry depends
 * on. Shape taken from hitme_warm_cold_probe.c's evict_hard(). */
static uint64_t g_evict_sink;
static void hb_evict_hard(void *buf, size_t bytes)
{
    const size_t CHUNK = 8u << 20, N = CHUNK / HB_LINE;
    const size_t STRIDE = 131071;                 /* prime, ~N */
    uint64_t sink = 0;
    for (size_t base = 0; base + CHUNK <= bytes; base += CHUNK) {
        const volatile uint8_t *b = (const volatile uint8_t *)buf + base;
        for (int rep = 0; rep < 3; rep++)
            for (size_t i = 0; i < N; i++)
                sink += *(const volatile uint64_t *)
                        (b + ((i * STRIDE) % N) * HB_LINE);
    }
    _mm_mfence();
    g_evict_sink += sink;
}

typedef enum { HB_JOB_NONE = 0, HB_JOB_BUILD, HB_JOB_PROBE, HB_JOB_QUIT } hb_job_t;

struct hb_actor {
    hb_actor_cfg_t cfg;

    pthread_t       thr;
    int             have_thr;
    pthread_mutex_t mx;
    pthread_cond_t  cv;
    volatile int    gen, done, ready;
    volatile hb_job_t job;

    /* the ticket: home side owns phases 0 and 2, the far side phase 1. */
    volatile long   tick;   char p0[64 - sizeof(long)];
    volatile long   total;  char p1[64 - sizeof(long)];

    void  **lines;
    size_t  n;
    uint64_t gap_ns;
    uint64_t *ticks, *at_ns;

    plat_buf_t evict;
    uint64_t   built_ns;
    uint64_t   probe_sink;
    int        pending;
};

static void hb_ticket_side(struct hb_actor *a, int side)
{
    host_op_result_t r;
    for (;;) {
        long k = a->tick;
        if (k >= a->total) return;
        int phase = (int)(k % 3);
        int owner = (phase == 1) ? 1 : 0;
        if (owner != side) { _mm_pause(); continue; }

        size_t off = (size_t)(k / 3) * (size_t)a->cfg.chunk;
        size_t c   = a->n - off < (size_t)a->cfg.chunk
                   ? a->n - off : (size_t)a->cfg.chunk;

        if (phase == 0) {
            for (size_t i = 0; i < c; i++)
                host_store_cacheable((volatile uint64_t *)a->lines[off + i],
                                     0xB1A5ull << 32 | (uint64_t)(off + i + 1), &r);
        } else if (phase == 1) {
            for (size_t i = 0; i < c; i++)
                host_load_cacheable((volatile uint64_t *)a->lines[off + i], &r);
        } else if (a->cfg.cons == HB_CONS_FLUSH) {
            for (size_t i = 0; i < c; i++)
                _mm_clflush((void *)a->lines[off + i]);
        }
        _mm_mfence();
        a->tick = k + 1;
    }
}

static void hb_spin_ns(uint64_t ns)
{
    if (!ns) return;
    uint64_t t0 = now_ns();
    while (now_ns() - t0 < ns) _mm_pause();
}

static void *hb_actor_thread(void *argp)
{
    struct hb_actor *a = (struct hb_actor *)argp;
    /* plat_cpu_pin_and_ramp returns 0 on a PIN FAILURE. An unpinned far side
     * is not remote: the forward never crosses a socket and nothing
     * allocates. Fatal, and reported as such. */
    int pinned = (plat_cpu_pin_and_ramp(a->cfg.req_cpu) != 0);

    pthread_mutex_lock(&a->mx);
    a->ready = pinned ? 1 : -1;
    pthread_cond_broadcast(&a->cv);
    int seen = 0;
    for (;;) {
        while (a->gen == seen) pthread_cond_wait(&a->cv, &a->mx);
        seen = a->gen;
        hb_job_t job = a->job;
        pthread_mutex_unlock(&a->mx);

        if (job == HB_JOB_QUIT) return NULL;

        if (job == HB_JOB_BUILD) {
            hb_ticket_side(a, 1);
            /* The far side also owns the silent evict: the copy being dropped
             * is ITS OWN, and host_evict_self's contract is that the caller is
             * pinned to the cpu whose cache is thrashed. One call per bank,
             * never per line. */
            if (a->cfg.cons == HB_CONS_EVICT && a->evict.base)
                hb_evict_hard(a->evict.base, a->evict.bytes);
        } else if (job == HB_JOB_PROBE) {
            /* RE-RAMP BEFORE EVERY BURST, not only at open.
             * This thread BLOCKS on a condition variable between jobs -- it
             * has to, an idle spinner on the core the probe measures on turns
             * a one-load window into ambient -- and a core that has been
             * blocked drops to a low P-state. MEASURED on the first formal
             * matrix: windows whose APERF/MPERF came back at 0.86 read their
             * probe median 50-100 ns slower than windows at 1.48, on the same
             * bank construction, and those windows are exactly the ones that
             * put a -60 ns "effect" into a PARKED cell. The frequency is not
             * noise here, it is a second independent variable, and the ramp is
             * how it stops being one. plat_cpu_freq_pin() on this core (the
             * caller does it) holds the governor; this drags the core back to
             * its turbo bin before the first timed load. ALU and TSC only --
             * it reaches no cache line and so adds nothing to the counter
             * bracket it sits inside. */
            (void)plat_cpu_ramp();
            host_op_result_t r;
            uint64_t sink = 0;
            for (size_t i = 0; i < a->n; i++) {
                a->at_ns[i] = now_ns();
                host_load_cacheable((volatile uint64_t *)a->lines[i], &r);
                a->ticks[i] = r.latency_ticks;
                sink ^= r.value_observed;
                hb_spin_ns(a->gap_ns);
            }
            a->probe_sink ^= sink;
        }

        pthread_mutex_lock(&a->mx);
        a->done = seen;
        pthread_cond_broadcast(&a->cv);
    }
}

/* Post @job and BLOCK until the far side retires it. The main thread must
 * block rather than spin: it is the home-socket core, and a spinner there
 * lands ambient traffic on the very CHAs being read. */
static int hb_post_async(struct hb_actor *a, hb_job_t job)
{
    pthread_mutex_lock(&a->mx);
    int gen = a->gen + 1;
    a->job = job;
    a->gen = gen;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mx);
    return gen;
}

static void hb_wait(struct hb_actor *a, int gen)
{
    pthread_mutex_lock(&a->mx);
    while (a->done != gen) pthread_cond_wait(&a->cv, &a->mx);
    pthread_mutex_unlock(&a->mx);
}

static int hb_post(struct hb_actor *a, hb_job_t job, int run_home_side)
{
    int gen = hb_post_async(a, job);

    /* QUIT is the one job the far side does not acknowledge -- it returns
     * instead. Waiting on `done` here would deadlock the close path. */
    if (job == HB_JOB_QUIT) return 0;

    if (run_home_side) hb_ticket_side(a, 0);
    hb_wait(a, gen);
    return 0;
}

hb_actor_t *hb_actor_open(const hb_actor_cfg_t *cfg)
{
    if (!cfg) return NULL;
    struct hb_actor *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->cfg = *cfg;
    if (a->cfg.chunk <= 0) a->cfg.chunk = 8;
    pthread_mutex_init(&a->mx, NULL);
    pthread_cond_init(&a->cv, NULL);

    if (cfg->cons == HB_CONS_EVICT) {
        size_t mb = cfg->evict_mb > 0 ? (size_t)cfg->evict_mb : 256;
        if (plat_buf_alloc(&a->evict, mb << 20, cfg->req_node, PLAT_PAGE_2M) != 0) {
            fprintf(stderr, "REFUSED: could not allocate the %zu MiB evict buffer "
                    "on node %d\n", mb, cfg->req_node);
            free(a);
            return NULL;
        }
    }
    if (plat_cpu_pin_and_ramp(cfg->home_cpu) == 0) {
        fprintf(stderr, "REFUSED: could not pin the home side to cpu %d\n",
                cfg->home_cpu);
        plat_buf_free(&a->evict); free(a);
        return NULL;
    }
    if (pthread_create(&a->thr, NULL, hb_actor_thread, a) != 0) {
        fprintf(stderr, "REFUSED: actor pthread_create failed\n");
        plat_buf_free(&a->evict); free(a);
        return NULL;
    }
    a->have_thr = 1;
    pthread_mutex_lock(&a->mx);
    while (a->ready == 0) pthread_cond_wait(&a->cv, &a->mx);
    int ok = (a->ready == 1);
    pthread_mutex_unlock(&a->mx);
    if (!ok) {
        fprintf(stderr, "REFUSED: the far-socket actor could not pin to cpu %d\n",
                cfg->req_cpu);
        hb_actor_close(a);
        return NULL;
    }
    return a;
}

int hb_actor_build(hb_actor_t *a, void **lines, size_t n)
{
    if (!a || !lines || n == 0) return -1;
    a->lines = lines;
    a->n     = n;
    a->tick  = 0;
    a->total = 3 * (long)((n + (size_t)a->cfg.chunk - 1) / (size_t)a->cfg.chunk);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    hb_post(a, HB_JOB_BUILD, 1);
    _mm_mfence();
    a->built_ns = now_ns();
    return 0;
}

int hb_actor_probe_start(hb_actor_t *a, void **lines, size_t n, uint64_t gap_ns,
                         uint64_t *ticks, uint64_t *at_ns)
{
    if (!a || !lines || !ticks || !at_ns || n == 0) return -1;
    a->lines  = lines;
    a->n      = n;
    a->gap_ns = gap_ns;
    a->ticks  = ticks;
    a->at_ns  = at_ns;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    a->pending = hb_post_async(a, HB_JOB_PROBE);
    return 0;
}

int hb_actor_probe_busy(hb_actor_t *a)
{
    if (!a || !a->pending) return 0;
    pthread_mutex_lock(&a->mx);
    int busy = (a->done != a->pending);
    pthread_mutex_unlock(&a->mx);
    return busy;
}

int hb_actor_probe_wait(hb_actor_t *a)
{
    if (!a || !a->pending) return -1;
    hb_wait(a, a->pending);
    a->pending = 0;
    return 0;
}

int hb_actor_probe(hb_actor_t *a, void **lines, size_t n, uint64_t gap_ns,
                   uint64_t *ticks, uint64_t *at_ns)
{
    if (hb_actor_probe_start(a, lines, n, gap_ns, ticks, at_ns) != 0) return -1;
    return hb_actor_probe_wait(a);
}

uint64_t hb_actor_built_ns(const hb_actor_t *a) { return a ? a->built_ns : 0; }
hb_cons_t hb_actor_cons(const hb_actor_t *a) { return a ? a->cfg.cons : HB_CONS_FLUSH; }
size_t hb_actor_evict_bytes(const hb_actor_t *a) { return a ? a->evict.bytes : 0; }

void hb_actor_close(hb_actor_t *a)
{
    if (!a) return;
    if (a->have_thr) {
        hb_post(a, HB_JOB_QUIT, 0);
        pthread_join(a->thr, NULL);
    }
    pthread_cond_destroy(&a->cv);
    pthread_mutex_destroy(&a->mx);
    plat_buf_free(&a->evict);
    free(a);
}
