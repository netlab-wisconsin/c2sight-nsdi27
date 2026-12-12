/**
 * File: src/experiments/osb_upi_bwlat/ou_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Implementation of ou_probe.h -- the three-station GDir / HitMe probe.
 *   See the header for the two constructions, the front-flush rule and why
 *   the handshake line is the caller's to place.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ou_probe.h"

#include <errno.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

/* The two construction patterns. They MUST differ: the timed read observing
 * pre_pat instead of m_pat is a stale forward, and without two patterns it
 * would be indistinguishable from a correct read. */
static inline uint64_t m_pat(uint64_t i)   { return 0xA5A50000ull | (i & 0xffff); }
static inline uint64_t pre_pat(uint64_t i) { return 0x3C3C0000ull | (i & 0xffff); }

enum { ST_PRE = 0, ST_HOLD = 1, ST_REQ = 2, ST_N = 3 };

struct ou_probe {
    ou_probe_cfg_t cfg;

    /* THE TOKEN. Station k of sample i runs when *token == i * ST_N + k. It
     * is a caller-placed line so the cross-socket spin does not land on the
     * CHA under measurement. */
    volatile uint64_t *token;
    uint64_t           own_ctl[16] __attribute__((aligned(64)));

    volatile int       run;          /* 1 while a burst is live            */
    volatile int       stop_req;
    volatile int       exiting;
    volatile ou_regime_t regime;
    volatile uint64_t  gap_ns;
    volatile uint64_t  epoch;

    pthread_t          th[2 + OU_PROBE_MAX_HOLDERS];
    struct ou_st      *st;           /* one per thread; outlives them      */
    int                nth;

    /* per-station bookkeeping */
    uint64_t           setup_ops;
    uint64_t           mismatches;

    double            *lat;
    double            *hot;
    size_t             n, cap;

    pthread_mutex_t    mu;
    pthread_cond_t     cv;
    volatile int       parked;       /* stations that have acked the stop  */
};

int ou_probe_setup_ops_per_sample(ou_regime_t r)
{ return (r == OU_REG_HITME) ? 2 : 1; }

/* ---- the stations ------------------------------------------------------- */

struct ou_st {
    ou_probe_t *p;
    int         station;    /* ST_*                                        */
    int         slot;       /* holder index, 0 for the single-thread ones  */
    int         nslot;
    int         cpu;
};
typedef struct ou_st ou_st_t;

static void spin_ns(uint64_t ns)
{
    if (!ns) return;
    uint64_t t0 = host_tsc_begin();
    while (host_tsc_to_ns(host_tsc_end(t0)) < ns) _mm_pause();
}

static void *station_main(void *arg)
{
    ou_st_t   *s = (ou_st_t *)arg;
    ou_probe_t *p = s->p;

    if (p->cfg.pin_freq) plat_cpu_pin_and_ramp(s->cpu);
    else                 plat_cpu_pin(s->cpu);

    host_op_result_t r;
    for (;;) {
        if (p->exiting) break;
        if (!p->run) { _mm_pause(); continue; }

        uint64_t t = __atomic_load_n(p->token, __ATOMIC_ACQUIRE);
        uint64_t i = t / ST_N;
        int      k = (int)(t % ST_N);

        if (k != s->station) { _mm_pause(); continue; }
        if (s->station == ST_HOLD && (int)(i % (uint64_t)s->nslot) != s->slot) {
            _mm_pause(); continue;
        }

        /* The requester alone may end the burst, and only at a sample
         * BOUNDARY (k == ST_REQ has just finished the previous sample). A
         * stop taken mid-sample would leave a victim in a half-built state
         * for the next window to inherit. */
        if (s->station == ST_PRE && p->stop_req) {
            p->run = 0;
            __atomic_fetch_add(&p->parked, 1, __ATOMIC_RELEASE);
            continue;
        }

        size_t li = (size_t)(i % (uint64_t)p->cfg.nlines);
        volatile uint64_t *V = (volatile uint64_t *)p->cfg.lines[li];
        ou_regime_t reg = p->regime;

        switch (s->station) {
        case ST_PRE:
            spin_ns(p->gap_ns);
            /* THE FRONT FLUSH. It normalises the previous sample's state --
             * the holder's M copy, the requester's fill, and any HitMe entry
             * the last sample left. It is the only flush in the sequence. */
            _mm_clflush((const void *)V);
            _mm_mfence();
            if (reg == OU_REG_HITME) {
                host_store_cacheable(V, pre_pat(i), &r);
                _mm_mfence();
                p->setup_ops++;
            }
            break;

        case ST_HOLD:
            /* The S0 store. In GDir it is served from memory and leaves
             * dir = A with no HitMe entry; in HitMe it is served by the
             * forward from S1 that allocates one. Same instruction, and the
             * difference is entirely upstream. */
            host_store_cacheable(V, m_pat(i), &r);
            _mm_mfence();
            p->setup_ops++;
            break;

        case ST_REQ: {
            host_load_cacheable(V, &r);
            uint64_t ticks = r.latency_ticks;
            uint64_t got   = r.value_observed;
            /* IMMEDIATE RE-READ of the same line: it is now guaranteed hot in
             * L1, so this is the in-situ bracket floor at the actual core
             * clock. lat ~ hot means the construction had already been
             * evicted; lat >> hot is the real corner. */
            host_op_result_t r2;
            host_load_cacheable(V, &r2);

            if (got != m_pat(i)) p->mismatches++;
            if (p->n < p->cap) {
                p->lat[p->n] = (double)host_tsc_to_ns(ticks);
                p->hot[p->n] = (double)host_tsc_to_ns(r2.latency_ticks);
                p->n++;
            }
            break;
        }
        default: break;
        }

        __atomic_store_n(p->token, t + 1, __ATOMIC_RELEASE);
    }

    __atomic_fetch_add(&p->parked, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* ---- open / close ------------------------------------------------------- */

ou_probe_t *ou_probe_open(const ou_probe_cfg_t *cfg)
{
    if (!cfg || !cfg->lines || cfg->nlines == 0 ||
        cfg->nholder < 1 || cfg->nholder > OU_PROBE_MAX_HOLDERS) {
        errno = EINVAL; return NULL;
    }
    ou_probe_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->cfg = *cfg;
    p->cap = OU_PROBE_MAX_SAMPLES;
    p->lat = calloc(p->cap, sizeof *p->lat);
    p->hot = calloc(p->cap, sizeof *p->hot);
    if (!p->lat || !p->hot) { free(p->lat); free(p->hot); free(p); return NULL; }

    p->token = cfg->ctl_line ? (volatile uint64_t *)cfg->ctl_line
                             : (volatile uint64_t *)p->own_ctl;
    *p->token = 0;

    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);

    /* The station descriptors must OUTLIVE the threads that hold pointers
     * into them, so they belong to the handle -- not to this function's
     * frame, and not to a file-scope array that a second probe would share. */
    p->st = calloc(2 + OU_PROBE_MAX_HOLDERS, sizeof *p->st);
    if (!p->st) { free(p->lat); free(p->hot); free(p); return NULL; }
    ou_st_t *st = p->st;
    int i = 0;
    st[i] = (ou_st_t){ p, ST_PRE, 0, 1, cfg->cpu_pre };  i++;
    for (int h = 0; h < cfg->nholder; h++, i++)
        st[i] = (ou_st_t){ p, ST_HOLD, h, cfg->nholder, cfg->cpu_holder[h] };
    st[i] = (ou_st_t){ p, ST_REQ, 0, 1, cfg->cpu_req };  i++;
    p->nth = i;

    for (int k = 0; k < p->nth; k++)
        if (pthread_create(&p->th[k], NULL, station_main, &st[k]) != 0) {
            p->exiting = 1;
            for (int j = 0; j < k; j++) pthread_join(p->th[j], NULL);
            free(p->st); free(p->lat); free(p->hot); free(p);
            return NULL;
        }
    return p;
}

void ou_probe_close(ou_probe_t *p)
{
    if (!p) return;
    p->stop_req = 1;
    p->run = 0;
    p->exiting = 1;
    for (int k = 0; k < p->nth; k++) pthread_join(p->th[k], NULL);
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv);
    free(p->st);
    free(p->lat);
    free(p->hot);
    free(p);
}

/* ---- the burst ---------------------------------------------------------- */

int ou_probe_start(ou_probe_t *p, ou_regime_t regime, uint64_t gap_ns)
{
    if (!p || p->run) return -1;
    p->regime   = regime;
    p->gap_ns   = gap_ns;
    p->stop_req = 0;
    p->parked   = 0;
    /* The token restarts at a MULTIPLE OF ST_N so the next sample begins at
     * station 0. Restarting mid-sequence would run a holder store with no
     * front flush in front of it. */
    __atomic_store_n(p->token, 0ull, __ATOMIC_RELEASE);
    p->run = 1;
    return 0;
}

void ou_probe_stop(ou_probe_t *p) { if (p) p->stop_req = 1; }

static int cmp_d(const void *a, const void *b)
{ double x = *(const double *)a, y = *(const double *)b; return (x>y)-(x<y); }

int ou_probe_wait(ou_probe_t *p, ou_probe_res_t *out)
{
    if (!p) return -1;
    p->stop_req = 1;
    /* One station acks the stop; the others simply see run == 0 next poll.
     * The bounded spin is what keeps a wedged station from hanging the run. */
    for (int spins = 0; p->run && spins < 200000000; spins++) _mm_pause();
    p->run = 0;

    if (!out) return 0;
    memset(out, 0, sizeof *out);
    out->n          = p->n;
    out->setup_ops  = p->setup_ops;
    out->mismatches = p->mismatches;
    out->lat_ns     = p->lat;
    out->hot_ns     = p->hot;
    out->p25 = out->p50 = out->p75 = out->p95 = -1.0;
    out->hot_p50 = -1.0;
    if (p->n) {
        double *tmp = malloc(p->n * sizeof *tmp);
        if (tmp) {
            memcpy(tmp, p->lat, p->n * sizeof *tmp);
            qsort(tmp, p->n, sizeof *tmp, cmp_d);
            out->p25 = plat_pctile_sorted_dbl(tmp, p->n, 0.25);
            out->p50 = plat_pctile_sorted_dbl(tmp, p->n, 0.50);
            out->p75 = plat_pctile_sorted_dbl(tmp, p->n, 0.75);
            out->p95 = plat_pctile_sorted_dbl(tmp, p->n, 0.95);
            memcpy(tmp, p->hot, p->n * sizeof *tmp);
            qsort(tmp, p->n, sizeof *tmp, cmp_d);
            out->hot_p50 = plat_pctile_sorted_dbl(tmp, p->n, 0.50);
            free(tmp);
        }
    }
    return 0;
}

void ou_probe_window_reset(ou_probe_t *p)
{
    if (!p) return;
    p->n = 0;
    p->setup_ops = 0;
    p->mismatches = 0;
}
