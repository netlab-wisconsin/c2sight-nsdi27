/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_state.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See ccr_state.h.
 */

#include "ccr_state.h"

#include <stdio.h>
#include <string.h>

#include "coherence/line_state.h"
#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "ccr_pool.h"

int ccr_state_build(const ccr_state_cfg_t *c, volatile uint64_t *const *w,
                    const uint64_t *mval, int n)
{
    if (!c || !w || n <= 0) return -1;

    switch (c->state) {
    case CCR_ST_M: {
        if (!mval) return -1;
        /* `fwd` needs a DIFFERENT pre-store pattern from the final one, so a
         * read-back can tell a stale forward of the pre-store copy from the
         * real value. `dram` ignores it. */
        uint64_t pre[CCR_POOL_LINES];
        int np = n > CCR_POOL_LINES ? CCR_POOL_LINES : n;
        for (int i = 0; i < np; i++) pre[i] = 0x9E3D0000ull + (uint64_t)i;
        return ls_remote_m_batch((ls_m_mode_t)c->m_mode, c->home_cpu,
                                 c->keeper_cpu, 1, w, pre, mval, (size_t)n);
    }
    case CCR_ST_E:
        return ls_clean_e_batch(c->keeper_cpu, 1, w, (size_t)n);

    case CCR_ST_S: {
        /* two_core: the keeper takes E, then a SECOND core of the SAME socket
         * loads. That downgrades the keeper E->S(F) and leaves the co-sharer
         * in S, with BOTH copies kept -- which is why the second load must not
         * be preceded by another flush. */
        if (ls_clean_e_batch(c->keeper_cpu, 1, w, (size_t)n) != 0) return -1;
        return ls_clean_e_batch(c->cosharer_cpu, 0, w, (size_t)n);
    }
    case CCR_ST_I: {
        if (plat_cpu_pin(c->ctor_cpu) != 0) return -1;
        for (int i = 0; i < n; i++) ls_seed_line_i(w[i], c->i_mode, 0);
        return 0;
    }
    default:
        return -1;
    }
}

int ccr_state_witness(const ccr_state_cfg_t *c, volatile uint64_t *const *w,
                      int n, double e_ref_ns, ccr_witness_t *out)
{
    if (!c || !w || n <= 0 || !out) return -1;
    memset(out, 0, sizeof(*out));

    uint64_t mval[CCR_POOL_LINES];
    if (n > CCR_POOL_LINES) n = CCR_POOL_LINES;
    for (int i = 0; i < n; i++) mval[i] = 0xC0FFEE00ull + (uint64_t)i;

    if (ccr_state_build(c, w, mval, n) != 0) return -1;

    /*
     * S GETS TWO SACRIFICIAL BUILDS, AND THE ORDER INSIDE EACH IS THE POINT.
     *
     * Build 1 answers "did the co-sharer keep a copy": one load from the
     * co-sharer core, then nothing else touches the line before the keeper
     * store below.
     * Build 2 answers "did the keeper keep a copy": a fresh build, then one
     * load from the KEEPER.
     *
     * They cannot share a build. A keeper load taken before the keeper store
     * FETCHES the line, and the store that follows then measures a warm local
     * hit instead of the S upgrade -- which is exactly the reading this code
     * produced on 2026-09-08 before the split (RS store 24 ns, ratio 1.00,
     * from a keeper load of 52 ns two microseconds earlier).
     */
    if (c->state == CCR_ST_S && c->cosharer_cpu >= 0) {
        if (plat_cpu_pin(c->cosharer_cpu) != 0) return -1;
        uint64_t cns[CCR_POOL_LINES];
        for (int i = 0; i < n; i++) {
            host_op_result_t r;
            host_load_cacheable(w[i], &r);
            cns[i] = host_tsc_to_ns(r.latency_ticks);
        }
        plat_dist_t cd;
        plat_dist_u64(cns, (size_t)n, &cd);
        out->cosharer_load_ns = cd.p50;
        /* A local hit on this part is tens of nanoseconds; a fetch that has to
         * leave the core is hundreds. 60 ns sits between the two and is not
         * borrowed from the store discriminator. */
        out->sharers = (cd.p50 > 0.0 && cd.p50 < 60.0);

        /* Build 2, on its own, for the keeper's side of the same question. */
        if (ccr_state_build(c, w, mval, n) != 0) return -1;
        if (plat_cpu_pin(c->keeper_cpu) != 0) return -1;
        uint64_t kns[CCR_POOL_LINES];
        for (int i = 0; i < n; i++) {
            host_op_result_t r;
            host_load_cacheable(w[i], &r);
            kns[i] = host_tsc_to_ns(r.latency_ticks);
        }
        plat_dist_t kd;
        plat_dist_u64(kns, (size_t)n, &kd);
        out->keeper_load_ns = kd.p50;

        /* Build 3: the store discriminator gets a clean state of its own. */
        if (ccr_state_build(c, w, mval, n) != 0) return -1;
    }

    if (plat_cpu_pin(c->keeper_cpu) != 0) return -1;

    uint64_t ns[CCR_POOL_LINES];
    for (int i = 0; i < n; i++) {
        host_op_result_t r;
        host_store_cacheable(w[i], 0xA5A5A5A5ull + (uint64_t)i, &r);
        ns[i] = host_tsc_to_ns(r.latency_ticks);
    }
    plat_dist_t d;
    plat_dist_u64(ns, (size_t)n, &d);
    out->keeper_store_ns = d.p50;

    if (e_ref_ns > 0.0) {
        out->ratio_vs_e = out->keeper_store_ns / e_ref_ns;
        switch (c->state) {
        case CCR_ST_S:
            /* BOTH must hold. The ratio says the store paid an upgrade; the
             * co-sharer load says there was a second sharer to upgrade past.
             * Reporting only the ratio cannot tell a cheap upgrade from a lost
             * co-sharer, and those are a finding and a bug. */
            out->ok = (out->ratio_vs_e > 3.0) && out->sharers;
            snprintf(out->note, sizeof(out->note),
                     "S store/E = %.2f (need > 3), loads keeper %.0f / "
                     "cosharer %.0f ns (sharers=%d)", out->ratio_vs_e,
                     out->keeper_load_ns, out->cosharer_load_ns, out->sharers);
            break;
        case CCR_ST_E:
        case CCR_ST_M:
            /* Both are exclusive on the keeper: the store is a local hit. */
            out->ok = out->ratio_vs_e < 2.0;
            snprintf(out->note, sizeof(out->note),
                     "%s store/E store = %.2f (need < 2)",
                     ccr_state_name(c->state), out->ratio_vs_e);
            break;
        case CCR_ST_I:
            /* Nobody holds it: the store misses everywhere and pays memory. */
            out->ok = out->ratio_vs_e > 3.0;
            snprintf(out->note, sizeof(out->note),
                     "I store/E store = %.2f (need > 3)", out->ratio_vs_e);
            break;
        default:
            out->ok = 0;
            break;
        }
    } else {
        out->ok = 1;
        snprintf(out->note, sizeof(out->note), "reference pass, no ratio");
    }
    return 0;
}
