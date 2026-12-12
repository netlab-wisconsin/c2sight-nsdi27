/**
 * File: src/experiments/dram_rw_bwlat/rw_wprobe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: the host CLFLUSH-triggered dirty-writeback probe. Contract,
 *              phase ordering and the two dirty-state witnesses are all in
 *              rw_wprobe.h -- read it first.
 */

#include "rw_wprobe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <immintrin.h>

#include "platform/plat_ops.h"
#include "platform/plat_samples.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

/* Calibration burst for the per-sample frame. Same count and same
 * take-the-minimum rule as gd_probe's GD_NOP_CAL, for the same reason: the
 * frame is an overhead FLOOR, and any single measurement of it that came in
 * high was itself perturbed. */
#define RW_NOP_CAL 64

/*
 * THE FRAME MUST HAVE THE SHAPE OF THE THING IT BRACKETS.
 *
 * plat_ops.h's host_nop_bracket() closes with an MFENCE, because every
 * primitive it was written for closes with an MFENCE. This probe closes with
 * an SFENCE, which is materially cheaper -- so subtracting the MFENCE frame
 * over-subtracts, and a CLFLUSH+SFENCE that really took ~40 ns clamps to
 * ZERO. MEASURED 2026-09-01: the first Phase-0 run reported p50 = 0.0 ns for
 * every one of 256 samples while the payload verified and 32/32 lines were
 * resident, i.e. the flushes plainly happened.
 *
 * So the frame is measured with the SAME fence the timed loop uses. Returns
 * the minimum over RW_NOP_CAL tries, in TSC ticks.
 */
static uint64_t fence_frame(int fence, volatile uint64_t *warm)
{
    uint64_t frame = UINT64_MAX;
    for (int i = 0; i < RW_NOP_CAL; i++) {
        const uint64_t t0 = host_tsc_begin();
        if (fence == RW_FENCE_SFENCE) {
            _mm_sfence();
        } else {
            _mm_mfence();
            /* The RW_FENCE_LOAD frame includes a load of a line that is
             * ALREADY resident, so what the subtraction leaves behind is the
             * extra cost of the flushed line's refill and nothing else. */
            if (fence == RW_FENCE_LOAD && warm) {
                volatile uint64_t v = *warm;
                (void)v;
            }
        }
        const uint64_t t = host_tsc_end(t0);
        if (t < frame) frame = t;
    }
    return frame;
}

/* Words per 64 B line. The seed writes all eight so the line is dirtied in
 * full -- a partial dirty line can make the eventual writeback a read-modify
 * -write at the controller, which would put READ CAS on a write probe. */
#define RW_LINE_WORDS 8

const char *rw_fence_name(int fence)
{
    switch (fence) {
    case RW_FENCE_SFENCE: return "sfence";
    case RW_FENCE_MFENCE: return "mfence";
    case RW_FENCE_LOAD:   return "mfence+load";
    default:              return "?";
    }
}

int rw_fence_parse(const char *s, int *out)
{
    if (!s) return -1;
    if (!strcmp(s, "sfence"))      { if (out) *out = RW_FENCE_SFENCE; return 0; }
    if (!strcmp(s, "mfence"))      { if (out) *out = RW_FENCE_MFENCE; return 0; }
    if (!strcmp(s, "mfence+load") ||
        !strcmp(s, "load"))        { if (out) *out = RW_FENCE_LOAD;   return 0; }
    return -1;
}

void rw_wprobe_cfg_default(rw_wprobe_cfg_t *c)
{
    if (!c) return;
    c->samples       = 256;
    c->fence         = RW_FENCE_MFENCE;
    c->ramp_floor_ns = 0.0;
    c->resident_k    = 32;
    /* Between an L2 hit (~15 ns) and a local DRAM service (~80 ns and up), and
     * deliberately nearer the top of that gap: the question is "did this line
     * survive in a private cache", not "which private level holds it". */
    c->resident_ns   = 40.0;
}

int rw_wprobe_seed(const db_slice_t *s, uint64_t pat_base)
{
    if (!s || !s->lines || s->n <= 0) return -1;

    for (long i = 0; i < s->n; i++) {
        volatile uint64_t *p = s->lines[i];
        if (!p) return -1;
        const uint64_t v = pat_base + (uint64_t)i;
        /* All eight words, so the line is fully dirty and the writeback is a
         * whole-line write rather than a partial one. */
        for (int w = 0; w < RW_LINE_WORDS; w++) p[w] = v;
    }
    /* Drain the store buffer before anything else happens. Without this the
     * "seed is outside the window" claim is only true of the instructions, not
     * of the traffic they generate. */
    _mm_mfence();
    return 0;
}

int rw_wprobe_resident(const rw_wprobe_cfg_t *cfg, const db_slice_t *s,
                       rw_wprobe_res_t *out)
{
    if (!cfg || !s || !s->lines || s->n <= 0 || !out) return -1;

    out->resident_checked = 0;
    out->resident_hits    = 0;
    out->state_ok         = 0;

    /* resident_k == 0 leaves state_ok at 0 on purpose. "The check did not run"
     * and "the check passed" must not share an encoding -- G_PROBE_STATE is
     * supposed to fire when nobody looked. */
    if (cfg->resident_k <= 0) return 0;

    long k = cfg->resident_k;
    if (k > s->n) k = s->n;
    const long step = s->n / k;

    /* The frame, as a floor, so a ~26 ns bracket is not read as a cache hit. */
    uint64_t frame = UINT64_MAX;
    for (int i = 0; i < RW_NOP_CAL; i++) {
        host_op_result_t nr;
        host_nop_bracket(&nr);
        if (nr.latency_ticks < frame) frame = nr.latency_ticks;
    }

    for (long j = 0; j < k; j++) {
        volatile uint64_t *p = s->lines[j * step];
        if (!p) continue;
        host_op_result_t r;
        /* A load HIT on an M line leaves it M. This observes the state without
         * destroying it -- which is why it is a load and not, say, a store. */
        host_load_cacheable(p, &r);
        const uint64_t t = (r.latency_ticks > frame) ? (r.latency_ticks - frame) : 0;
        out->resident_checked++;
        if ((double)host_tsc_to_ns(t) <= cfg->resident_ns) out->resident_hits++;
    }

    /* 90 %: a handful of the sampled lines losing their private copy to
     * ordinary LLC churn is expected and is not what this gate is for. What it
     * is for is the regime where the pressure has back-invalidated most of the
     * slice, at which point the timed CLFLUSH below is flushing nothing and
     * the panel would show a spuriously FAST write probe exactly where the
     * pressure is highest. */
    out->state_ok = (out->resident_checked > 0) &&
                    (out->resident_hits * 10 >= out->resident_checked * 9);
    return 0;
}

int rw_wprobe_run(const rw_wprobe_cfg_t *cfg, const db_slice_t *s,
                  const char *label, rw_wprobe_res_t *out)
{
    if (!cfg || !s || !s->lines || !out) return -1;

    long n = cfg->samples;
    if (n <= 0 || n > s->n) n = s->n;
    if (n <= 0) return -1;

    uint64_t *ticks = calloc((size_t)n, sizeof(*ticks));
    if (!ticks) return -1;
    /* Fault in and warm the output array before the first timed flush: a cold
     * store into it inside the loop would land on the first samples only and
     * lift the low end of the distribution (project_probe_warmup_floor). */
    {
        volatile uint64_t *warm = ticks;
        for (long i = 0; i < n; i++) warm[i] = 0;
    }

    /* The frame is measured against a line the loop is NOT going to flush, so
     * the RW_FENCE_LOAD frame's load is a guaranteed hit. */
    const uint64_t frame = fence_frame(cfg->fence, s->lines[n - 1]);

    const uint64_t t_walk = host_tsc_begin();
    for (long i = 0; i < n; i++) {
        volatile uint64_t *p = s->lines[i];
        const uint64_t t0 = host_tsc_begin();
        _mm_clflush((const void *)p);
        /* THE COMPLETION BOUNDARY THIS PROBE PUBLISHES, chosen by measurement
         * in Phase 0 and recorded in probe_completion. See rw_wprobe.h: change
         * it here, in ds §2.2.3 and in the caption together, or the three stop
         * agreeing. */
        if (cfg->fence == RW_FENCE_SFENCE) {
            _mm_sfence();
        } else {
            _mm_mfence();
            if (cfg->fence == RW_FENCE_LOAD) {
                /* A dependent load of the line just flushed. It cannot retire
                 * until the memory system hands the line back, which is what
                 * makes the interval a MEMORY event rather than a core-ordering
                 * one. The cost is that this times a flush AND a refill. */
                volatile uint64_t v = *p;
                (void)v;
            }
        }
        const uint64_t t = host_tsc_end(t0);
        ticks[i] = (t > frame) ? (t - frame) : 0;
    }
    const uint64_t walk_ticks = host_tsc_end(t_walk);

    /* Label BEFORE the plat_dist_* calls: the sample sink captures inside them
     * and the label stays in force until the next call. */
    if (label) plat_samples_label("%s", label);

    const double q[5] = { 0.25, 0.50, 0.75, 0.95, 0.99 };
    double qt[5] = { 0, 0, 0, 0, 0 };
    plat_dist_t ds;
    plat_dist_q_u64(ticks, (size_t)n, q, qt, 5);
    plat_dist_u64(ticks, (size_t)n, &ds);

    /* NO HOP DIVISOR. One sample is one flush of one line; the read probe's
     * /hops exists because its sample is a chain. */
    out->p25  = (double)host_tsc_to_ns((uint64_t)qt[0]);
    out->p50  = (double)host_tsc_to_ns((uint64_t)qt[1]);
    out->p75  = (double)host_tsc_to_ns((uint64_t)qt[2]);
    out->p95  = (double)host_tsc_to_ns((uint64_t)qt[3]);
    out->p99  = (double)host_tsc_to_ns((uint64_t)qt[4]);
    out->mean = (double)host_tsc_to_ns((uint64_t)ds.mean);

    out->n                 = n;
    out->elapsed_ns        = host_tsc_to_ns(walk_ticks);
    out->nop_bracket_ticks = frame;

    free(ticks);
    return 0;
}

int rw_wprobe_verify(const db_slice_t *s, uint64_t pat_base,
                     rw_wprobe_res_t *out)
{
    if (!s || !s->lines || s->n <= 0 || !out) return -1;

    out->verify_checked = 0;
    out->verify_bad     = 0;

    for (long i = 0; i < s->n; i++) {
        volatile uint64_t *p = s->lines[i];
        if (!p) continue;
        /* Flush first. Without it the timed CLFLUSH above may have been
         * followed by nothing, and a value read out of a copy this loop itself
         * installed would "verify" a write that never reached memory. */
        _mm_clflush((const void *)p);
        _mm_mfence();
        const uint64_t want = pat_base + (uint64_t)i;
        out->verify_checked++;
        for (int w = 0; w < RW_LINE_WORDS; w++) {
            if (p[w] != want) { out->verify_bad++; break; }
        }
    }
    out->data_ok = (out->verify_checked > 0) && (out->verify_bad == 0);
    return 0;
}
