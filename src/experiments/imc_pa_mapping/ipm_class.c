/**
 * File: src/experiments/imc_pa_mapping/ipm_class.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The two classifier actors and the WORK-IDLE window -- see ipm_class.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ipm_class.h"

#include <immintrin.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* CAS_COUNT.RD is the label. CAS_COUNT.WR and RPQ_INSERTS ride along as
 * corroboration (ds §5.1) and cost nothing: three events on four counters, so
 * perf never multiplexes. */
static const plat_imc_evt_t IPM_IMC_EVT[IPM_EV_N] = {
    { "cas_rd",  PLAT_IMC_EV_CAS,         PLAT_IMC_UM_CAS_RD      },
    { "cas_wr",  PLAT_IMC_EV_CAS,         PLAT_IMC_UM_CAS_WR      },
    { "rpq_ins", PLAT_IMC_EV_RPQ_INSERTS, PLAT_IMC_UM_RPQ_INSERTS },
};

/* One event: the box-group cross-check, nothing else. */
static const plat_imc_evt_t IPM_M2M_EVT[1] = {
    { "m2m_rd", PLAT_M2M_EV_IMC_READS, PLAT_M2M_UM_IMC_READS_ALL },
};

const plat_imc_evt_t *ipm_imc_evt(int *n) { if (n) *n = IPM_EV_N; return IPM_IMC_EVT; }
const plat_imc_evt_t *ipm_m2m_evt(int *n) { if (n) *n = 1;        return IPM_M2M_EVT; }

const char *ipm_actor_name(ipm_actor_t a)
{
    return a == IPM_ACT_DEV ? "dev" : "host";
}

/* ------------------------------------------------------------------ clock -- */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Busy-wait. Deliberately NOT nanosleep: the IDLE window has to be the same
 * KIND of wall time as the WORK one, and a sleeping thread lets the core drop
 * to a deeper C-state, which changes the ambient traffic it is supposed to
 * measure. */
static void spin_ns(uint64_t ns)
{
    uint64_t t0 = now_ns();
    while (now_ns() - t0 < ns) _mm_pause();
}

/* ----------------------------------------------------------------- actors -- */

static volatile uint64_t g_sink;    /* keeps the host actor's loads alive */

static uint64_t host_actor(volatile uint64_t *va, uint32_t ops)
{
    uint64_t acc = 0;
    for (uint32_t i = 0; i < ops; i++) {
        _mm_clflush((const void *)va);
        _mm_mfence();
        acc += *va;
    }
    g_sink += acc;
    return ops;
}

static uint64_t dev_actor(ipm_class_t *c, uint64_t pa, uint32_t *cycles, int *rc)
{
    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t cyc = 0;
    /* stride 0: every one of the @ops reads lands on the SAME line, which is
     * the whole point -- one candidate, one target. SERIALIZE (inside
     * tgen_run_read_batch_timed) keeps at most one outstanding, so the DCOH
     * cannot merge two of them into one D2H request. */
    *rc = tgen_run_read_batch_timed(c->tg, pa, c->ops, 0, c->dev_hint,
                                    0 /* target_hdm: host DRAM only */,
                                    &st, &cyc);
    if (cycles) *cycles = cyc;
    /* A task that came back anything but SUCCESS still had a window; report
     * the ops it was given as 0 so G_SIGNAL fails rather than the caller
     * inventing a completion count. */
    return (*rc == 0 && st == TGEN_STATUS_SUCCESS) ? c->ops : 0;
}

/* ------------------------------------------------------------------- cell -- */

int ipm_class_run(ipm_class_t *c, volatile uint64_t *va, uint64_t pa,
                  ipm_cell_t *out)
{
    if (!c || !out || !c->imc) return -1;
    if (c->actor == IPM_ACT_DEV && !c->tg) return -1;
    if (c->actor == IPM_ACT_HOST && !va) return -1;
    memset(out, 0, sizeof(*out));
    out->m2m_dom = -1;

    /* The line must not be answerable from a host cache -- see ipm_class.h. */
    if (va) { _mm_clflush((const void *)va); _mm_mfence(); }
    if (c->settle_us > 0) spin_ns((uint64_t)c->settle_us * 1000ULL);

    plat_imc_snap_t a, b, ma, mb;
    if (plat_imc_snap(c->imc, &a) != 0) return -1;
    if (c->m2m && plat_imc_snap(c->m2m, &ma) != 0) return -1;

    uint64_t t0 = now_ns();
    if (c->actor == IPM_ACT_DEV) out->completed_ops = dev_actor(c, pa, &out->dev_cycles, &out->rc);
    else                         out->completed_ops = host_actor(va, c->ops);
    uint64_t t1 = now_ns();

    if (plat_imc_snap(c->imc, &b) != 0) return -1;
    if (c->m2m && plat_imc_snap(c->m2m, &mb) != 0) return -1;
    out->elapsed_ns = t1 - t0;

    plat_imc_delta_t dw, mdw;
    plat_imc_delta(&a, &b, &dw);
    if (c->m2m) plat_imc_delta(&ma, &mb, &mdw); else memset(&mdw, 0, sizeof(mdw));

    /* IDLE: the same wall time, the same handles, nothing driving. */
    plat_imc_snap_t c0, c1, mc0, mc1;
    if (plat_imc_snap(c->imc, &c0) != 0) return -1;
    if (c->m2m && plat_imc_snap(c->m2m, &mc0) != 0) return -1;
    spin_ns(out->elapsed_ns);
    if (plat_imc_snap(c->imc, &c1) != 0) return -1;
    if (c->m2m && plat_imc_snap(c->m2m, &mc1) != 0) return -1;

    plat_imc_delta_t di, mdi;
    plat_imc_delta(&c0, &c1, &di);
    if (c->m2m) plat_imc_delta(&mc0, &mc1, &mdi); else memset(&mdi, 0, sizeof(mdi));

    out->vec.nbox = dw.nbox;
    for (int i = 0; i < dw.nbox && i < IPM_MAX_BOX; i++) {
        out->vec.work[i]     = dw.d[i][IPM_EV_CAS_RD];
        out->vec.work_wr[i]  = dw.d[i][IPM_EV_CAS_WR];
        out->vec.work_rpq[i] = dw.d[i][IPM_EV_RPQ_INS];
        out->vec.idle[i]     = di.d[i][IPM_EV_CAS_RD];
        out->vec.idle_wr[i]  = di.d[i][IPM_EV_CAS_WR];
    }
    ipm_vec_net(&out->vec);

    if (c->m2m) {
        out->m2m_nbox = mdw.nbox;
        int best = -1; int64_t bv = 0;
        for (int i = 0; i < mdw.nbox && i < IPM_MAX_BOX; i++) {
            out->m2m_work[i] = mdw.d[i][0];
            out->m2m_idle[i] = mdi.d[i][0];
            int64_t n = out->m2m_work[i] - out->m2m_idle[i];
            out->m2m_net[i] = n > 0 ? n : 0;
            if (out->m2m_net[i] > bv) { bv = out->m2m_net[i]; best = i; }
        }
        out->m2m_dom = best;
    }
    return 0;
}
