/**
 * File: src/experiments/cha_imc_bottleneck/gd_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The timed probe of cha_imc_bottleneck. gd_probe.h is the contract; this file
 *   is the six decisions the contract does not spell out.
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.2.
 *   Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §3, §5.
 *
 *   (1) THE WALK MUST NOT REACH THE RING WRAP, SO A WALK THAT WOULD IS
 *       REFUSED AT BUILD TIME. hi_chain_build_list() produces a WRAPPING ring
 *       (its header says so, and ldir_sf_busy wants that). This experiment
 *       does not: ds §3.2 says every line is read AT MOST ONCE per cell, and
 *       ds §10 item 5 says the x axis is a transient service rate over fresh
 *       lines, not a steady state manufactured by re-reading a resident ring.
 *       A second visit to a line is an LLC hit, which is a different path
 *       entirely -- it never reaches the home CHA, so G_COLD_PROBE's
 *       DIR_LOOKUP/op would sag and the cell would be thrown away anyway,
 *       AFTER the rig time was spent. So gd_probe_build() refuses
 *       @samples * @hops > @s->n up front rather than letting the walk wrap
 *       and calling the result a measurement. gd_probe_res_t.wrapped is the
 *       belt to that braces: it re-checks the same fact against the ADDRESSES
 *       the walk actually visited, so an arithmetic slip anywhere upstream
 *       shows up as a flag on the row instead of as a quietly fast p50.
 *
 *   (2) ONE SAMPLE IS A MEAN OF @hops LOADS. The bracket (two rdtscp's, three
 *       fences and an mfence) costs ~25-30 ns on this host, which is the same
 *       order as the thing being measured, so a one-load sample would be
 *       mostly frame. @hops dependent loads amortise the frame, but they also
 *       AVERAGE: a sample containing one 1500 ns line and fifteen 300 ns lines
 *       reports 375 ns/hop, and no percentile of the sample array can ever
 *       recover the two populations. THE REPORTED p25/p75 IS THEREFORE THE
 *       SPREAD BETWEEN GROUPS OF @hops LINES, NOT THE PER-LINE DISTRIBUTION,
 *       and the figure's I-bar (ds §7.3) is across reps, which is a third
 *       thing again. Anyone reading a tail out of these numbers has to say
 *       which of the three they mean.
 *
 *   (3) THE OUTPUT ARRAY IS PRE-TOUCHED, AND THAT IS NOT DEFENSIVE PADDING.
 *       On this rig an untouched sample array produced a ~6 % fake "DRAM band"
 *       floor at ZERO pressure in every host cell of log/sf_ed_td (found
 *       2026-08-18): the store that records sample i lands on a cold line of
 *       the probe's own output buffer and stalls the load that was just timed.
 *       It decayed as a coupon-collector over the first ~1500 of 4096 visits
 *       (6.27 % over the whole window, 0.000 % past visit 1536) and it looked
 *       exactly like a physical effect, because it was the same size in every
 *       variant. calloc() alone does NOT fix it -- fresh anonymous pages are
 *       the shared zero page, so the first write to each is a fault AND a cold
 *       line. The pre-touch loop writes through a volatile pointer so the
 *       compiler cannot delete it as dead (every element is overwritten later
 *       in the walk, which is precisely the shape dead-store elimination
 *       removes).
 *
 *   (4) THE FRAME IS THE MINIMUM OF GD_NOP_CAL BRACKETS, NOT THE MEAN. The
 *       bracket cost is a FLOOR: any bracket that came in above the minimum
 *       paid for an interrupt, a frequency excursion or an OoO hiccup, and
 *       that cost is exactly the kind of noise the samples themselves also
 *       carry. Subtracting a mean frame would remove part of the noise from
 *       every sample and bias the whole distribution low, which matters here
 *       because the published quantity is a DIFFERENCE of two windows
 *       (delta_p50_ns, ds §2) and a bias that is not identical in the two
 *       windows does not cancel. 64 calls is ~2 us of wall time.
 *
 *   (5) THE RAMP-FLOOR REFUSAL. plat_cpu_pin_and_ramp() returns the core's
 *       measured bracket; PLAT_CPU_TURBO_FLOOR_NS (26 ns) is what this host
 *       reads when the core is in its top turbo bin. A downclocked core
 *       produces a chase latency that is a perfectly plausible number for a
 *       DIFFERENT machine state, and the S-state work already lost time to
 *       exactly that (a 44 ns "hot floor" that should have been 22). So a
 *       ramp floor above @cfg->freq_floor_ns is refused rather than recorded.
 *       The same test also catches an uncalibrated TSC for free: with no
 *       host_timer_calibrate() the caller's host_tsc_to_ns() returns 0, its
 *       ramp_floor_ns is 0, and `<= 0` refuses -- but a caller that hard-codes
 *       the floor would slip through, so the calibration is checked directly
 *       too. An uncalibrated run would otherwise report 0 ns for everything,
 *       which is the "a failure is not a measured zero" rule.
 *
 *   (6) NOTHING HERE SORTS, AND NOTHING HERE COMPUTES A PERCENTILE.
 *       plat_dist_q_u64() owns the definition (nearest rank) and copies before
 *       sorting; plat_dist_u64() owns the mean. Calling both means the sample
 *       sink captures this window TWICE under one label (plat_stats.c hooks
 *       the sorted copy) -- the two records are the same distribution and the
 *       reducer must not add them. That is the price of needing p95/p99, which
 *       plat_dist_t does not carry, and a mean, which plat_dist_q_u64 does not
 *       carry.
 *
 *   TICKS -> ns. host_tsc_to_ns() is integer ns, so each reported statistic is
 *   truncated once before the division by @hops: at ~10 us per 16-hop sample
 *   that is under 0.1 ns per hop. This is the same conversion order the other
 *   chase probes use (host_bw_lat_probe.c:892), deliberately, so the numbers
 *   stay comparable across experiments.
 */

#include <stdlib.h>

#include "platform/plat_ops.h"
#include "platform/plat_samples.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#include "../home_interference/hi_chain.h"

#include "gd_probe.h"

/* Defaults for the two chain knobs, per gd_probe.h. 16 hops amortises the
 * ~26 ns bracket to under 3 % of a cold remote read; 512 entries is 32 KiB of
 * ADDRESSES spread over the pool's scattered lines -- it bounds how far the
 * permutation can reorder, it is not a contiguous extent. */
#define GD_HOPS_DEFAULT   16u
#define GD_BLOCK_DEFAULT  512L

/* Bracket calibrations whose minimum becomes the frame (decision 4). */
#define GD_NOP_CAL        64

static unsigned gd_hops_of(const gd_probe_cfg_t *cfg)
{
    return cfg->hops ? cfg->hops : GD_HOPS_DEFAULT;
}

volatile uint64_t *gd_probe_build(const gd_probe_cfg_t *cfg, const gd_slice_t *s)
{
    if (!cfg || !s || !s->lines || s->n <= 0)
        return NULL;

    unsigned hops  = gd_hops_of(cfg);
    long     block = cfg->block ? cfg->block : GD_BLOCK_DEFAULT;

    if (block <= 0 || s->n < block || s->n % block)
        return NULL;                     /* hi_chain_build_list's own rule    */
    if (cfg->samples <= 0)
        return NULL;

    /* AT MOST ONCE (decision 1). Written as a division so the product cannot
     * overflow for an absurd @samples: samples > floor(n/hops) is exactly
     * samples*hops > n for positive integers. */
    if ((uint64_t)cfg->samples > (uint64_t)s->n / (uint64_t)hops)
        return NULL;

    /* MUTATES the slice: offset 0 of every line becomes the next line's VA.
     * The caller runs this with the PMON shutter closed and flushes afterwards
     * (gd_pool_flush_slice) -- the flush is what makes the first read cold. */
    return (volatile uint64_t *)hi_chain_build_list(s->lines, (uint64_t)s->n,
                                                    (uint64_t)block, cfg->seed);
}

int gd_probe_run(const gd_probe_cfg_t *cfg, volatile uint64_t *head,
                 const char *label, gd_probe_res_t *out)
{
    if (!cfg || !head || !out)
        return -1;

    *out = (gd_probe_res_t){ 0 };

    if (cfg->samples <= 0)
        return -1;

    /* Decision 5: a downclocked core, or a TSC nobody calibrated. */
    if (cfg->ramp_floor_ns <= 0.0)
        return -1;
    if (cfg->freq_floor_ns > 0.0 && cfg->ramp_floor_ns > cfg->freq_floor_ns)
        return -1;
    if (host_timer_tsc_per_ns() <= 0.0)
        return -1;

    unsigned hops    = gd_hops_of(cfg);
    long     samples = cfg->samples;

    uint64_t *ticks = calloc((size_t)samples, sizeof *ticks);
    if (!ticks)
        return -1;

    /* Decision 3: fault in AND warm every line of the output array before the
     * first timed load. Volatile so this loop survives -O2. */
    {
        volatile uint64_t *warm = ticks;
        for (long i = 0; i < samples; i++)
            warm[i] = 0;
    }

    /* Decision 4: the frame, as a floor. */
    uint64_t frame = UINT64_MAX;
    for (int i = 0; i < GD_NOP_CAL; i++) {
        host_op_result_t nr;
        host_nop_bracket(&nr);
        if (nr.latency_ticks < frame)
            frame = nr.latency_ticks;
    }

    volatile uint64_t *p = head;
    int wrapped = 0;

    uint64_t t_walk = host_tsc_begin();
    for (long i = 0; i < samples; i++) {
        host_op_result_t r;

        /* One sample: @hops dependent loads inside one bracket. The chase
         * consumes @hops entries and leaves the cursor on entry i*hops+hops,
         * so the next sample starts where this one stopped -- that, and the
         * build-time refusal, is what "each line once" means. */
        host_load_chase((void *const *)p, hops, &r);
        p = (volatile uint64_t *)(uintptr_t)r.value_observed;

        /* Clamp: a sample below the frame is measurement noise, never a
         * negative latency. It is rare (the frame is a minimum over 64) and it
         * must not be allowed to wrap the unsigned subtraction. */
        ticks[i] = (r.latency_ticks > frame) ? (r.latency_ticks - frame) : 0;

        /* Coming back to the head before the last sample means the ring wrapped
         * and some line was read twice (decision 1). Landing on it exactly as
         * the walk ends is the boundary case samples*hops == n and is fine. */
        if (p == head && i + 1 < samples)
            wrapped = 1;
    }
    uint64_t walk_ticks = host_tsc_end(t_walk);

    /* Name the records BEFORE the plat_dist_* calls: the sink captures inside
     * them (plat_stats.c hooks the sorted copy) and the label stays in force
     * until the next call, so it must be set per window, not per call. */
    if (label)
        plat_samples_label("%s", label);

    const double q[5] = { 0.25, 0.50, 0.75, 0.95, 0.99 };
    double       qt[5];
    plat_dist_t  ds;

    plat_dist_q_u64(ticks, (size_t)samples, q, qt, 5);
    plat_dist_u64(ticks, (size_t)samples, &ds);

    const double h = (double)hops;
    out->p25  = (double)host_tsc_to_ns((uint64_t)qt[0]) / h;
    out->p50  = (double)host_tsc_to_ns((uint64_t)qt[1]) / h;
    out->p75  = (double)host_tsc_to_ns((uint64_t)qt[2]) / h;
    out->p95  = (double)host_tsc_to_ns((uint64_t)qt[3]) / h;
    out->p99  = (double)host_tsc_to_ns((uint64_t)qt[4]) / h;
    out->mean = (double)host_tsc_to_ns((uint64_t)ds.mean) / h;

    out->n                 = samples;
    out->hops_done         = (uint64_t)samples * (uint64_t)hops;
    out->elapsed_ns        = host_tsc_to_ns(walk_ticks);
    out->nop_bracket_ticks = frame;
    out->wrapped           = wrapped;

    free(ticks);
    return 0;
}
