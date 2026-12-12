/**
 * File: src/experiments/home_interference/hi_poke.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The FRESHNESS WITNESS of ds 2026-08-25-device-tracked-driver §3.4: a
 *   thread pinned to one spare core that, every @period_us, STORES one byte
 *   to the next line of the device's arena and CLFLUSHes it, inside the
 *   measured window only.
 *
 *   WHY A STORE.  A host RFO on a line the device holds forces the home to
 *   snoop-invalidate the device before it grants the write -- IF the host
 *   tracks the device as a holder.  So one poke asks three counters one
 *   question each: did the device's copy go valid -> I (CLST), did the device
 *   re-fetch it on its next lap (CHA X's PRQ inserts), and is the entry in the
 *   snoop filter at all (SF_EVICTION at P = 22).
 *
 *   WHY THE CLFLUSH.  Without it the poking core keeps the line M; its second
 *   lap over the arena hits its own L1 and generates no coherence traffic, so
 *   the witness would cover the first 128 pokes only.  Flushing hands the line
 *   back: every poke is a fresh RFO, and the pin pool's set accounting sees no
 *   lingering host copy.
 *
 *   L3, uses L0 only (plat_cpu).  One instance per cell; not a singleton.
 */
#ifndef HI_POKE_H
#define HI_POKE_H
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#define HI_POKE_READY_S 30.0     /* the thread must pin and start inside this */

typedef struct {
    volatile uint64_t **lines;   /* the arena's VAs, walker order (e->arena[rel]) */
    long                n;
    int                 cpu;
    unsigned            period_us;
    pthread_t           thr;
    _Atomic int         stop;
    _Atomic int         started;   /* 1 once pinned and about to poke; 2 = pin failed */
    _Atomic uint64_t    count;     /* pokes delivered so far */
    double              t_start, t_stop;   /* CLOCK_MONOTONIC s, first poke .. stop seen */
} hi_poke_t;

/* Spawn the thread, wait until it is pinned and running (HI_POKE_READY_S).
 * @period_us > 0, @n > 0, @cpu >= 0.  0 ok; -1 on a bad argument, a failed
 * pin (the thread exits on its own) or pthread_create. */
int      hi_poke_start(hi_poke_t *p, volatile uint64_t **lines, long n, int cpu,
                       unsigned period_us);
/* Stop and join.  Returns the pokes delivered; *@elapsed_s (may be NULL) gets
 * the seconds from the first poke to the stop.  Safe on a never-started
 * object (returns 0). */
uint64_t hi_poke_stop(hi_poke_t *p, double *elapsed_s);

/* ---- pure helpers, pinned by tests/unit/hi_poke_test.c ------------------- */
/* Which arena line the @count-th poke hits: round robin, never past n. */
long     hi_poke_index(uint64_t count, long n);
/* G19 (ds §5.3): @n pokes over @elapsed_s at @period_us is within 20 % of
 * nominal.  0 when either denominator is empty. */
int      hi_poke_rate_ok(uint64_t n, double elapsed_s, unsigned period_us);
#endif
