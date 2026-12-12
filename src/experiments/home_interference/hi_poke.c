/**
 * File: src/experiments/home_interference/hi_poke.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description: see hi_poke.h.  The store + CLFLUSH thread.
 */
#include "hi_poke.h"

#include <immintrin.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "platform/plat_cpu.h"
#include "hi_chain.h"            /* HI_STORE_OFF: where every host store lands */

static double now_s(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
static uint64_t now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- pure ------------------------------------------------------------------ */

long hi_poke_index(uint64_t count, long n)
{
    return n > 0 ? (long)(count % (uint64_t)n) : 0;
}

int hi_poke_rate_ok(uint64_t n, double elapsed_s, unsigned period_us)
{
    if (period_us == 0 || elapsed_s <= 0.0) return 0;
    double want = elapsed_s * 1e6 / (double)period_us;
    return (double)n >= 0.8 * want && (double)n <= 1.2 * want;
}

/* ---- the thread ------------------------------------------------------------ */

static void *poke_fn(void *arg)
{
    hi_poke_t *p = arg;
    if (plat_cpu_pin(p->cpu) != 0) {
        atomic_store_explicit(&p->started, 2, memory_order_release);
        return NULL;
    }
    const uint64_t period_ns = (uint64_t)p->period_us * 1000ull;
    uint64_t next = now_ns();
    p->t_start = now_s();
    atomic_store_explicit(&p->started, 1, memory_order_release);
    while (!atomic_load_explicit(&p->stop, memory_order_acquire)) {
        uint64_t c = atomic_load_explicit(&p->count, memory_order_relaxed);
        volatile uint8_t *line =
            (volatile uint8_t *)(uintptr_t)p->lines[hi_poke_index(c, p->n)];
        line[HI_STORE_OFF] = 0xA5;          /* the RFO: the home must invalidate every other holder first */
        _mm_mfence();
        _mm_clflush((const void *)line);    /* hand the line back (header: why) */
        _mm_mfence();
        atomic_store_explicit(&p->count, c + 1, memory_order_release);
        next += period_ns;
        /* Spin to the deadline: 200 us is too short for a sleep to be exact,
         * and the core is nobody else's. */
        while (now_ns() < next && !atomic_load_explicit(&p->stop, memory_order_acquire))
            _mm_pause();
    }
    p->t_stop = now_s();
    return NULL;
}

int hi_poke_start(hi_poke_t *p, volatile uint64_t **lines, long n, int cpu,
                  unsigned period_us)
{
    if (!p || !lines || n <= 0 || cpu < 0 || period_us == 0) return -1;
    memset(p, 0, sizeof *p);
    p->lines = lines; p->n = n; p->cpu = cpu; p->period_us = period_us;
    if (pthread_create(&p->thr, NULL, poke_fn, p) != 0) return -1;
    double t0 = now_s();
    for (;;) {
        int st = atomic_load_explicit(&p->started, memory_order_acquire);
        if (st == 1) return 0;
        if (st == 2) { pthread_join(p->thr, NULL); fprintf(stderr, "[hi_poke] pin to cpu %d failed\n", cpu); return -1; }
        if (now_s() - t0 > HI_POKE_READY_S) {
            atomic_store_explicit(&p->stop, 1, memory_order_release);
            pthread_join(p->thr, NULL);
            fprintf(stderr, "[hi_poke] thread did not start inside %.0f s\n", HI_POKE_READY_S);
            return -1;
        }
        struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL);
    }
}

uint64_t hi_poke_stop(hi_poke_t *p, double *elapsed_s)
{
    if (!p || atomic_load_explicit(&p->started, memory_order_acquire) != 1) {
        if (elapsed_s) *elapsed_s = 0.0;
        return 0;
    }
    atomic_store_explicit(&p->stop, 1, memory_order_release);
    pthread_join(p->thr, NULL);
    if (elapsed_s) *elapsed_s = p->t_stop - p->t_start;
    return atomic_load_explicit(&p->count, memory_order_acquire);
}
