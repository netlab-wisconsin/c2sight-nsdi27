/**
 * File: src/experiments/hitme_s1_batch/hs_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The three-station token relay behind hs_probe.h.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <immintrin.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hs_probe.h"
#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_timer.h"

#define HS_ST_B1  0     /* socket-1 builder write                            */
#define HS_ST_B0  1     /* socket-0 holder write                             */
#define HS_ST_FIN 2     /* the timed final ownership write                   */
#define HS_NSTA   3

static const char *CONS_NAME[HS_CONS_N] = { "normal", "noentry" };
const char *hs_cons_name(hs_cons_t c)
{
    return (c >= 0 && c < HS_CONS_N) ? CONS_NAME[c] : "?";
}

int hs_probe_setup_ops_per_sample(hs_cons_t cons)
{
    /* NORMAL issues two untimed writes; NOENTRY omits the S1 one. The
     * probe-only subtraction window has to reproduce this exactly, or the
     * counters it subtracts describe a different construction. */
    return (cons == HS_CONS_NOENTRY) ? 1 : 2;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct hs_probe {
    pthread_t th[HS_NSTA + 1];      /* b1, b0, probe core, device station    */
    int       nth;
    int       cpu[HS_NSTA + 1];
    tgen_handle_t *tg;
    plat_cha_t *cha;
    int         cha_sock, cha_id;
    _Atomic int census_on;
    uint64_t cen_served;
    uint64_t cen_last_op_ns;   /* duration-matches the floor bracket    */
    _Atomic uint64_t census_n;
    double      census[PLAT_CHA_SLOTS];
    double      census_floor[PLAT_CHA_SLOTS];

    pthread_mutex_t mtx;
    pthread_cond_t  cv;
    _Atomic uint64_t burst_gen;
    _Atomic int      stop;

    /* the current burst */
    void   **lines;
    uint64_t *phys;
    size_t   n;
    uint64_t gap_ns;
    hs_path_t path;
    hs_cons_t cons;

    /* The cross-socket handshake words. They live in the caller's control
     * arena (see hs_probe_cfg_t.ctl), one per cache line, so a spin on any of
     * them never lands on the CHA being measured. */
    _Atomic uint64_t *tok;          /* sample * HS_NSTA + station            */
    _Atomic uint64_t *at_final_p;
    _Atomic uint64_t *final_go_p;
    _Atomic uint64_t *final_done_p;
    _Atomic uint64_t *final_release_p;
    void             *ctl_owned;    /* non-NULL when we had to allocate      */

    _Alignas(64) _Atomic int      live;      /* 1 while a burst is running   */
    _Atomic int up[HS_NSTA + 1];             /* pinned and ramped            */

    uint64_t *ticks;
    uint64_t *at_ns;
    _Atomic uint64_t setup_ops, final_ops, dev_fail, dev_status_last;
};

/* Wait for this station's turn. Returns the sample index, or (size_t)-1 when
 * the burst is over or the probe is stopping. */
static size_t wait_turn(struct hs_probe *p, int station)
{
    for (;;) {
        if (atomic_load_explicit(&p->stop, memory_order_relaxed)) return (size_t)-1;
        uint64_t t = atomic_load_explicit(p->tok, memory_order_acquire);
        size_t i = (size_t)(t / HS_NSTA);
        int st   = (int)(t % HS_NSTA);
        if (i >= p->n) return (size_t)-1;
        if (st == station) return i;
        _mm_pause();
    }
}

static void pass_token(struct hs_probe *p)
{
    atomic_fetch_add_explicit(p->tok, 1, memory_order_release);
}

static void census_read(struct hs_probe *p, uint64_t *dst)
{
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        dst[e] = plat_cha_read_one(p->cha, p->cha_sock, p->cha_id, e);
}

/* 48-bit counters: this part returns garbage above bit 47 on the odd read, so
 * every difference masks first. */
/* THE CENSUS FLOOR, and why the census is meaningless without it.
 *
 * Reading four CHA counters is four pread() syscalls. A syscall touches
 * kernel code and data, and one line in thirty-two of that homes to the CHA
 * being read -- so the bracket has a floor of its own that has nothing to do
 * with the op inside it. The floor is measured with a SECOND, adjacent
 * read-read pair carrying no op at all, and the reported figure is
 * (op bracket) - (empty bracket): the four preads appear on both sides and
 * cancel. Without it the 2026-08-28 run read dir/op = 0.375 on a path whose
 * true directory traffic is a fraction of that. */

void hs_probe_census(hs_probe_t *p, int on)
{
    if (p) atomic_store(&p->census_on, on && p->cha ? 1 : 0);
}

/* Station side: park before the op and wait for the controller. */
static int cen_enter(struct hs_probe *p, size_t i)
{
    if (!atomic_load_explicit(&p->census_on, memory_order_relaxed)) return 0;
    uint64_t k = (uint64_t)i + 1;
    atomic_store(p->at_final_p, k);
    while (atomic_load_explicit(p->final_go_p, memory_order_acquire) != k) {
        if (atomic_load_explicit(&p->stop, memory_order_relaxed)) return 0;
        _mm_pause();
    }
    return 1;
}

/* Station side: publish that the op is done and wait to be released, so the
 * controller's closing read sees the op and nothing after it. */
static void cen_exit(struct hs_probe *p, size_t i, int gated)
{
    if (!gated) return;
    uint64_t k = (uint64_t)i + 1;
    atomic_store(p->final_done_p, k);
    while (atomic_load_explicit(p->final_release_p, memory_order_acquire) != k) {
        if (atomic_load_explicit(&p->stop, memory_order_relaxed)) return;
        _mm_pause();
    }
}

int hs_probe_census_pump(hs_probe_t *p)
{
    if (!p || !atomic_load(&p->census_on)) return 0;
    uint64_t k = atomic_load(p->at_final_p);
    if (!k || k == p->cen_served) return 0;

    /* THE FLOOR IS SCALED TO THE SIGNAL BRACKET'S DURATION.
     *
     * The two brackets hold the same four preads, but the signal bracket also
     * holds the operation -- and for the DEVICE adapter that operation is a
     * whole MMIO task: write the task registers, poll LAST_TASK_DONE,
     * acknowledge. That is tens of microseconds against the floor's five, and
     * the home CHA's background directory traffic accumulates over the
     * difference. MEASURED 2026-08-28: the device arm's dir/op read 0.8, 3.8
     * and 18.8 across three otherwise identical reps while its hit/op held at
     * 1.15-1.21 -- the hit is a real per-op event, the directory lookups were
     * the machine's ambient measured over a longer window and subtracted
     * against a shorter one.
     *
     * Scaling by the measured durations makes the subtraction a rate
     * subtraction rather than a count subtraction, which is what an ambient
     * needs. */
    uint64_t a[PLAT_CHA_SLOTS], f[PLAT_CHA_SLOTS], b[PLAT_CHA_SLOTS];
    uint64_t t0 = now_ns();
    census_read(p, a);
    /* Hold the floor bracket open for as long as the LAST signal bracket ran,
     * so the two are duration-matched without a model of how the ambient
     * scales. Scaling the floor by a duration ratio does not work: four
     * pread()s cost the same whether the bracket is five microseconds or
     * fifty, so the floor is part fixed cost and part rate, and multiplying
     * the whole of it over-subtracts. MEASURED 2026-08-28: scaling took the
     * device arm's hit/op from a steady 1.15-1.21 down to 0.46-0.88 while its
     * true per-op hit is one. The first sample of a burst has no previous
     * duration and its bracket is simply short. */
    if (p->cen_last_op_ns) {
        uint64_t until = t0 + p->cen_last_op_ns;
        while (now_ns() < until) _mm_pause();
    }
    census_read(p, f);
    uint64_t t1 = now_ns();
    atomic_store(p->final_go_p, k);
    while (atomic_load(p->final_done_p) != k) {
        if (atomic_load(&p->stop)) return 0;
        _mm_pause();
    }
    census_read(p, b);
    uint64_t t2 = now_ns();
    p->cen_last_op_ns = (t2 > t1) ? (t2 - t1) : 0;

    const uint64_t m48 = (1ULL << 48) - 1;
    for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
        uint64_t x = a[e] & m48, y = f[e] & m48, z = b[e] & m48;
        p->census_floor[e] += (y >= x) ? (double)(y - x) : 0.0;
        p->census[e]       += (z >= y) ? (double)(z - y) : 0.0;
    }
    atomic_fetch_add_explicit(&p->census_n, 1, memory_order_relaxed);
    p->cen_served = k;
    atomic_store(p->final_release_p, k);
    return 1;
}

/* ---- the stations ------------------------------------------------------- */

static void station_b1(struct hs_probe *p)
{
    for (;;) {
        size_t i = wait_turn(p, HS_ST_B1);
        if (i == (size_t)-1) return;
        if (p->gap_ns) {
            uint64_t d = now_ns() + p->gap_ns;
            while (now_ns() < d) _mm_pause();
        }
        volatile uint64_t *v = (volatile uint64_t *)p->lines[i];
        if (p->cons == HS_CONS_NOENTRY) {
            /* Invalidate BEFORE any construction write, so the S0 write is
             * served from memory and leaves no entry. This is the control's
             * definition, not a shortcut around one. */
            _mm_clflush((const void *)v);
            _mm_mfence();
        } else {
            *v = (uint64_t)i + 0x51;
            _mm_mfence();
            atomic_fetch_add_explicit(&p->setup_ops, 1, memory_order_relaxed);
        }
        pass_token(p);
    }
}

static void station_b0(struct hs_probe *p)
{
    for (;;) {
        size_t i = wait_turn(p, HS_ST_B0);
        if (i == (size_t)-1) return;
        volatile uint64_t *v = (volatile uint64_t *)p->lines[i];
        /* The write that takes ownership to socket 0. For a NORMAL sample the
         * home CHA snoops the socket-1 holder, the forward answers it, and
         * that forward is what leaves the A entry behind. */
        *v = (uint64_t)i + 0x50;
        _mm_mfence();
        atomic_fetch_add_explicit(&p->setup_ops, 1, memory_order_relaxed);
        pass_token(p);
    }
}

static void station_fin_core(struct hs_probe *p)
{
    for (;;) {
        size_t i = wait_turn(p, HS_ST_FIN);
        if (i == (size_t)-1) return;
        if (p->path != HS_PATH_INTRAC) { _mm_pause(); continue; }
        host_op_result_t r;
        int gated = cen_enter(p, i);
        p->at_ns[i] = now_ns();
        host_store_cacheable((volatile uint64_t *)p->lines[i],
                             (uint64_t)i + 0x11, &r);
        cen_exit(p, i, gated);
        p->ticks[i] = r.latency_ticks;
        atomic_fetch_add_explicit(&p->final_ops, 1, memory_order_relaxed);
        pass_token(p);
    }
}

static void station_fin_dev(struct hs_probe *p)
{
    for (;;) {
        size_t i = wait_turn(p, HS_ST_FIN);
        if (i == (size_t)-1) return;
        if (p->path != HS_PATH_INTRACD) { _mm_pause(); continue; }
        tgen_status_t st = TGEN_STATUS_INVALID;
        uint32_t cyc = 0;
        int gated = cen_enter(p, i);
        p->at_ns[i] = now_ns();
        /* WR_OWNED = RdOwnNoData/RdOwn + write. target_hdm = 0: the line is
         * host DRAM, and misdriving that bit wedges the DCOH MSHR until a
         * power cycle. */
        int rc = tgen_run_write_fence_timed(p->tg, p->phys[i],
                                            0x5A5A0000ULL + i, TGEN_HINT_WR_OWNED,
                                            0, &st, &cyc);
        cen_exit(p, i, gated);
        p->ticks[i] = cyc;
        atomic_store_explicit(&p->dev_status_last, (uint64_t)st,
                              memory_order_relaxed);
        if (rc != 0 || st != TGEN_STATUS_SUCCESS)
            atomic_fetch_add_explicit(&p->dev_fail, 1, memory_order_relaxed);
        else
            atomic_fetch_add_explicit(&p->final_ops, 1, memory_order_relaxed);
        /* The device now holds the victim in DCOH M. Drop it HERE, outside
         * the bracket: a stale device copy would answer the next sample's
         * builder write out of the DCOH and the construction would silently
         * stop being the one this file documents. */
        tgen_status_t fst = TGEN_STATUS_INVALID;
        tgen_ext_flush_line(p->tg, p->phys[i], 0, &fst);
        pass_token(p);
    }
}

typedef struct { struct hs_probe *p; int which; } starg_t;

static void *station_main(void *arg)
{
    starg_t *a = arg;
    struct hs_probe *p = a->p;
    int which = a->which;
    free(a);
    uint64_t seen = 0;

    /* Up to six seconds inside plat_cpu_ramp(); hs_probe_open() waits on this
     * so the first burst is not issued by a station that is still ramping. */
    plat_cpu_pin_and_ramp(p->cpu[which]);
    atomic_store(&p->up[which], 1);

    for (;;) {
        pthread_mutex_lock(&p->mtx);
        while (!atomic_load(&p->stop) && atomic_load(&p->burst_gen) == seen)
            pthread_cond_wait(&p->cv, &p->mtx);
        int stop = atomic_load(&p->stop);
        seen = atomic_load(&p->burst_gen);
        pthread_mutex_unlock(&p->mtx);
        if (stop) break;

        switch (which) {
        case 0: station_b1(p); break;
        case 1: station_b0(p); break;
        case 2: station_fin_core(p); break;
        default: station_fin_dev(p); break;
        }
    }
    return NULL;
}

/* ---- lifecycle ---------------------------------------------------------- */

hs_probe_t *hs_probe_open(const hs_probe_cfg_t *cfg)
{
    if (!cfg) return NULL;
    struct hs_probe *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->tg = cfg->tg;
    p->cpu[0] = cfg->cpu_b1;
    p->cpu[1] = cfg->cpu_b0;
    p->cpu[2] = cfg->cpu_p;
    p->cpu[3] = cfg->cpu_dev;
    p->cha = cfg->cha;
    p->cha_sock = cfg->cha_sock;
    p->cha_id = cfg->cha_id;

    /* One handshake word per cache line, all inside the caller's vetted
     * arena. Falling back to our own allocation keeps the module usable in a
     * test, but the run then has no control over which CHA the spins land
     * on -- see hs_probe_cfg_t.ctl. */
    void *fallback[HS_PROBE_CTL_LINES];
    void *const *cl = cfg->ctl_lines;
    if (!cl) {
        if (posix_memalign(&p->ctl_owned, 64,
                           (size_t)HS_PROBE_CTL_LINES * 64) != 0) {
            free(p->ticks); free(p->at_ns); free(p);
            return NULL;
        }
        for (int i = 0; i < HS_PROBE_CTL_LINES; i++)
            fallback[i] = (char *)p->ctl_owned + (size_t)i * 64;
        cl = fallback;
    }
    for (int i = 0; i < 5; i++) memset(cl[i], 0, 64);
    p->tok             = (_Atomic uint64_t *)cl[0];
    p->at_final_p      = (_Atomic uint64_t *)cl[1];
    p->final_go_p      = (_Atomic uint64_t *)cl[2];
    p->final_done_p    = (_Atomic uint64_t *)cl[3];
    p->final_release_p = (_Atomic uint64_t *)cl[4];
    p->nth = cfg->tg ? 4 : 3;
    p->ticks = calloc(HS_PROBE_MAX, sizeof *p->ticks);
    p->at_ns = calloc(HS_PROBE_MAX, sizeof *p->at_ns);
    if (!p->ticks || !p->at_ns) { free(p->ticks); free(p->at_ns); free(p);
                                  return NULL; }
    pthread_mutex_init(&p->mtx, NULL);
    pthread_cond_init(&p->cv, NULL);
    atomic_store(p->tok, 0);

    for (int i = 0; i < p->nth; i++) {
        starg_t *a = calloc(1, sizeof *a);
        if (!a) { hs_probe_close(p); return NULL; }
        a->p = p; a->which = i;
        if (pthread_create(&p->th[i], NULL, station_main, a) != 0) {
            free(a);
            hs_probe_close(p);
            return NULL;
        }
    }
    for (int i = 0; i < p->nth; i++) {
        uint64_t t0 = now_ns();
        while (!atomic_load(&p->up[i])) {
            if (now_ns() - t0 > 20000000000ULL) {
                fprintf(stderr, "REFUSED: probe station %d (cpu %d) never came "
                        "up\n", i, p->cpu[i]);
                hs_probe_close(p);
                return NULL;
            }
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
    }
    return p;
}

void hs_probe_close(hs_probe_t *p)
{
    if (!p) return;
    pthread_mutex_lock(&p->mtx);
    atomic_store(&p->stop, 1);
    atomic_fetch_add(&p->burst_gen, 1);
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mtx);
    for (int i = 0; i < p->nth; i++) if (p->th[i]) pthread_join(p->th[i], NULL);
    pthread_mutex_destroy(&p->mtx);
    pthread_cond_destroy(&p->cv);
    free(p->ticks); free(p->at_ns);
    free(p->ctl_owned);
    free(p);
}

int hs_probe_start(hs_probe_t *p, hs_path_t path, hs_cons_t cons,
                   void **lines, uint64_t *phys, size_t n, uint64_t gap_ns)
{
    if (!p || !lines || n == 0 || n > HS_PROBE_MAX) return -1;
    if (path == HS_PATH_INTRACD && (!p->tg || !phys)) return -1;
    if (atomic_load(&p->live)) return -1;

    p->lines = lines; p->phys = phys; p->n = n;
    p->gap_ns = gap_ns; p->path = path; p->cons = cons;
    memset(p->ticks, 0, HS_PROBE_MAX * sizeof *p->ticks);
    memset(p->at_ns, 0, HS_PROBE_MAX * sizeof *p->at_ns);
    atomic_store(&p->setup_ops, 0);
    atomic_store(&p->final_ops, 0);
    atomic_store(&p->dev_fail, 0);
    atomic_store(&p->census_n, 0);
    memset(p->census, 0, sizeof p->census);
    memset(p->census_floor, 0, sizeof p->census_floor);
    atomic_store(p->at_final_p, 0);
    atomic_store(p->final_go_p, 0);
    atomic_store(p->final_done_p, 0);
    atomic_store(p->final_release_p, 0);
    p->cen_served = 0;
    p->cen_last_op_ns = 0;
    atomic_store(p->tok, 0);
    atomic_store(&p->live, 1);

    pthread_mutex_lock(&p->mtx);
    atomic_fetch_add(&p->burst_gen, 1);
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->mtx);
    return 0;
}

int hs_probe_busy(const hs_probe_t *p)
{
    if (!p) return 0;
    struct hs_probe *np = (struct hs_probe *)p;
    if (!atomic_load(&np->live)) return 0;
    return atomic_load(np->tok) / HS_NSTA < np->n;
}

int hs_probe_wait(hs_probe_t *p, hs_probe_res_t *out)
{
    if (!p) return -1;
    uint64_t t0 = now_ns();
    while (hs_probe_busy(p)) {
        if (now_ns() - t0 > 120000000000ULL) return -1;
        struct timespec ts = { 0, 20000 };
        nanosleep(&ts, NULL);
    }
    atomic_store(&p->live, 0);

    if (out) {
        memset(out, 0, sizeof *out);
        out->n = p->n;
        for (size_t i = 0; i < p->n && i < HS_PROBE_MAX; i++) {
            out->ticks[i] = p->ticks[i];
            out->at_ns[i] = p->at_ns[i];
            out->lat_ns[i] = (p->path == HS_PATH_INTRAC)
                           ? (double)host_tsc_to_ns(p->ticks[i])
                           : (double)tgen_cycles_to_ns((uint32_t)p->ticks[i]);
        }
        out->setup_ops = atomic_load(&p->setup_ops);
        out->final_ops = atomic_load(&p->final_ops);
        out->dev_fail  = atomic_load(&p->dev_fail);
        out->dev_status_last = atomic_load(&p->dev_status_last);
        out->census_n = atomic_load(&p->census_n);
        for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
            out->census[e]       = p->census[e];
            out->census_floor[e] = p->census_floor[e];
        }
    }
    return 0;
}

int hs_probe_run(hs_probe_t *p, hs_path_t path, hs_cons_t cons,
                 void **lines, uint64_t *phys, size_t n, uint64_t gap_ns,
                 hs_probe_res_t *out)
{
    if (hs_probe_start(p, path, cons, lines, phys, n, gap_ns) != 0) return -1;
    return hs_probe_wait(p, out);
}
