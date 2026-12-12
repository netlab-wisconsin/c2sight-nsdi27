/**
 * File: tests/unit/da_metrics_test.c
 * Pins da_metrics (spec 2026-09-08-device-outstanding-window-ds §5.1/§5.2,
 * 2026-09-08-device-allocation-replacement-ds §5.1).  The fixtures are the
 * unit/denominator/time-window errors the two specs name by hand:
 *
 *   - a two-port weighted stall, where median-of-ports and stall/cycles both
 *     give a DIFFERENT and wrong answer than stall/valid;
 *   - occupancy ENTRIES vs residency NS from the same two counters;
 *   - a host envelope 40x wider than the batch: entries must go NA and the
 *     ratio metrics must survive;
 *   - a missing counter must be NA, never 0;
 *   - the per-port VALID == STALL + FIRE identity, and the sticky underflow.
 * No hardware.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "experiments/device_admission/da_metrics.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) {                                                     \
            fails++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)
#define NEAR(a, b, tol) (fabs((a) - (b)) <= (tol))

#define AXI 400000000.0

static void set_ch(tgen_bstat_t *b, int port, tgen_bstat_ch_t ch,
                   uint64_t v, uint64_t s, uint64_t f)
{
    b->c[tgen_bstat_idx(port, ch, TGEN_BSTAT_VALID)] = v;
    b->c[tgen_bstat_idx(port, ch, TGEN_BSTAT_STALL)] = s;
    b->c[tgen_bstat_idx(port, ch, TGEN_BSTAT_FIRE)]  = f;
}

/* Two ports whose stall FRACTIONS differ a lot and whose VALID cycles differ a
 * lot. The port-cycle weighted answer is the only correct one. */
static void t_weighted_stall(void)
{
    tgen_bstat_t b; da_dev_t d;
    memset(&b, 0, sizeof b);
    b.c[TGEN_BSTAT_BAT_CYCLES]     = 10000;
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED] = 4096;
    b.c[TGEN_BSTAT_BAT_OPS_DONE]   = 4096;
    b.c[TGEN_BSTAT_RD_INFLIGHT_ACC] = 640000;   /* mean 64 outstanding        */
    b.c[TGEN_BSTAT_RD_INFLIGHT_MAX] = 96;
    set_ch(&b, 1, TGEN_BSTAT_CH_AR, 9000, 6952, 2048);  /* port 1: 77 % stall */
    set_ch(&b, 0, TGEN_BSTAT_CH_AR, 3000,  952, 2048);  /* port 0: 32 % stall */

    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &d) == 0, "reduce");
    /* stall / valid, both ports summed */
    CHECK(NEAR(d.ip_backpressure_frac, 7904.0 / 12000.0, 1e-12),
          "ip_backpressure_frac %.6f", d.ip_backpressure_frac);
    /* the WRONG answers this test exists to separate it from */
    CHECK(!NEAR(d.ip_backpressure_frac, (0.7724 + 0.3173) / 2.0, 1e-3), "mean of per-port fractions");
    CHECK(!NEAR(d.ip_backpressure_frac, d.ip_backpressure_cycles_frac, 1e-6), "stall/valid == stall/cycles");
    CHECK(NEAR(d.ip_backpressure_cycles_frac, 7904.0 / 20000.0, 1e-12),
          "cycles_frac %.6f", d.ip_backpressure_cycles_frac);
    CHECK(NEAR(d.request_valid_duty, 12000.0 / 20000.0, 1e-12), "duty %.6f", d.request_valid_duty);
    /* outstanding_mean is the INTEGRAL, not the watermark */
    CHECK(NEAR(d.outstanding_mean, 64.0, 1e-9), "outstanding_mean %.3f", d.outstanding_mean);
    CHECK(d.outstanding_max == 96, "outstanding_max %llu", (unsigned long long)d.outstanding_max);
    CHECK(!NEAR(d.outstanding_mean, (double)d.outstanding_max, 1.0), "mean == max");
    /* 4096 ops in 10000 cycles at 400 MHz = 163.84 Gop/s * 64 B */
    CHECK(NEAR(d.achieved_gb_s, 64.0 * 4096.0 / 10000.0 * AXI / 1e9, 1e-9),
          "achieved_gb_s %.4f", d.achieved_gb_s);
    CHECK(NEAR(d.achieved_mops, 4096.0 * 400.0 / 10000.0, 1e-9), "mops %.4f", d.achieved_mops);
    /* Little's law: acc / done / f */
    CHECK(NEAR(d.completion_latency_mean_ns, 640000.0 / 4096.0 / AXI * 1e9, 1e-6),
          "latency %.3f", d.completion_latency_mean_ns);
    CHECK(NEAR(d.ip_backpressure_ns_per_req, 7904.0 / 4096.0 / AXI * 1e9, 1e-6),
          "stall ns/req %.4f", d.ip_backpressure_ns_per_req);
}

static void t_na_not_zero(void)
{
    tgen_bstat_t b; da_dev_t d; char why[128] = "";
    memset(&b, 0, sizeof b);
    b.c[TGEN_BSTAT_BAT_CYCLES] = 1000;
    /* no VALID cycles at all: the conditional fraction has no denominator */
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &d) == 0, "reduce");
    CHECK(d.ip_backpressure_frac == DA_NA, "empty denominator must be NA, got %g", d.ip_backpressure_frac);
    CHECK(d.ip_backpressure_ns_per_req == DA_NA, "no fires must be NA");
    CHECK(d.completion_latency_mean_ns == DA_NA, "no completions must be NA");
    /* a zero-cycle window is not a measurement */
    memset(&b, 0, sizeof b);
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &d) == -1, "zero-cycle window must fail");
    /* bad arguments */
    CHECK(da_dev_reduce(&b, 0, 0, AXI, 0, &d) == -1, "0 ports must fail");
    CHECK(da_dev_reduce(&b, 2, 0, 0.0, 0, &d) == -1, "0 Hz must fail");
    (void)why;
}

static void t_identities(void)
{
    tgen_bstat_t b; da_dev_t d; char why[192];
    memset(&b, 0, sizeof b);
    b.c[TGEN_BSTAT_BAT_CYCLES] = 1000;
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED] = 100;
    b.c[TGEN_BSTAT_BAT_OPS_DONE]   = 100;
    set_ch(&b, 1, TGEN_BSTAT_CH_AR, 100, 50, 50);
    set_ch(&b, 0, TGEN_BSTAT_CH_AR, 100, 50, 50);
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &d) == 0, "reduce");
    why[0] = 0;
    CHECK(da_dev_identities(&d, why, sizeof why) == 0, "clean identities: %s", why);

    set_ch(&b, 0, TGEN_BSTAT_CH_AR, 100, 50, 49);   /* VALID != STALL + FIRE */
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &d) == 0, "reduce");
    why[0] = 0;
    CHECK(da_dev_identities(&d, why, sizeof why) != 0, "broken identity must fail");
    CHECK(strstr(why, "G_COUNTS") != NULL, "why: %s", why);

    set_ch(&b, 0, TGEN_BSTAT_CH_AR, 100, 50, 50);
    b.c[TGEN_BSTAT_BAT_OPS_DONE] = 99;              /* not drained */
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &d) == 0, "reduce");
    why[0] = 0;
    CHECK(da_dev_identities(&d, why, sizeof why) != 0, "issued != completed must fail");
    CHECK(strstr(why, "R_COHORT") != NULL, "why: %s", why);

    b.c[TGEN_BSTAT_BAT_OPS_DONE] = 100;
    b.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] = 1;
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &d) == 0, "reduce");
    why[0] = 0;
    CHECK(da_dev_identities(&d, why, sizeof why) != 0, "underflow must fail");
}

/* A write batch counts AW, not AR: the same snapshot must give different
 * numbers for is_write 0 and 1, or a write row silently reports the read
 * channel's idle counters. */
static void t_write_channel(void)
{
    tgen_bstat_t b; da_dev_t r, w;
    memset(&b, 0, sizeof b);
    b.c[TGEN_BSTAT_BAT_CYCLES] = 1000;
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED] = b.c[TGEN_BSTAT_BAT_OPS_DONE] = 200;
    b.c[TGEN_BSTAT_WR_INFLIGHT_ACC] = 20000;
    b.c[TGEN_BSTAT_WR_INFLIGHT_MAX] = 32;
    set_ch(&b, 1, TGEN_BSTAT_CH_AR, 0, 0, 0);
    set_ch(&b, 0, TGEN_BSTAT_CH_AR, 0, 0, 0);
    set_ch(&b, 1, TGEN_BSTAT_CH_AW, 400, 300, 100);
    set_ch(&b, 0, TGEN_BSTAT_CH_AW, 400, 300, 100);
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &r) == 0, "read reduce");
    CHECK(da_dev_reduce(&b, 2, 1, AXI, 0, &w) == 0, "write reduce");
    CHECK(r.ip_backpressure_frac == DA_NA, "read channel is idle -> NA");
    CHECK(NEAR(w.ip_backpressure_frac, 600.0 / 800.0, 1e-12), "write stall %.4f", w.ip_backpressure_frac);
    CHECK(w.outstanding_max == 32, "write watermark");
}

/* The replacement experiment's short-batch host frame. */
static void t_host_frame(void)
{
    da_host_in_t in; da_host_t o;
    memset(&in, 0, sizeof in);
    in.tor_occupancy = 2.4e6;      /* CHA-clock entry-cycles                  */
    in.tor_inserts   = 4096.0;
    in.cha_hz        = 2.3e9;      /* the pinned uncore clock                 */
    in.completed_ops = 4096;
    in.device_window_ns = 13000.0; /* 13 us of device batch                   */

    /* No host window measured at all: entries NA, ratios still produced. */
    CHECK(da_host_reduce(&in, &o) == 0, "reduce");
    CHECK(o.tor_mean_entries == DA_NA, "no envelope -> entries NA");
    CHECK(o.frame_limited == 1, "no envelope -> frame_limited");
    CHECK(NEAR(o.tor_residency_ns, 2.4e6 / 4096.0 / 2.3e9 * 1e9, 1e-9),
          "residency %.4f", o.tor_residency_ns);
    CHECK(NEAR(o.prq_inserts_per_op, 1.0, 1e-12), "inserts/op %.4f", o.prq_inserts_per_op);

    /* A 40x wider envelope: dividing the SAME occupancy by the SHORT device
     * time would give a 40x inflated entry count. It must stay NA. */
    in.host_window_ns = 520000.0;
    CHECK(da_host_reduce(&in, &o) == 0, "reduce");
    CHECK(o.frame_limited == 1, "40x envelope -> frame_limited");
    CHECK(o.tor_mean_entries == DA_NA, "40x envelope must not publish entries, got %g", o.tor_mean_entries);
    CHECK(NEAR(o.frame_ratio, 40.0, 1e-9), "frame_ratio %.3f", o.frame_ratio);
    /* the ratio metrics do not depend on the window length, so they survive */
    CHECK(NEAR(o.tor_residency_ns, 2.4e6 / 4096.0 / 2.3e9 * 1e9, 1e-9), "residency survives");

    /* A matched envelope: now the entry count is meaningful. */
    in.host_window_ns = 13000.0 * 1.005;
    CHECK(da_host_reduce(&in, &o) == 0, "reduce");
    CHECK(o.frame_limited == 0, "matched envelope");
    CHECK(NEAR(o.tor_mean_entries, (2.4e6 / 2.3e9 * 1e9) / (13000.0 * 1.005), 1e-6),
          "entries %.4f", o.tor_mean_entries);
    /* entries and residency are DIFFERENT numbers from the same counters */
    CHECK(!NEAR(o.tor_mean_entries, o.tor_residency_ns, 1.0), "entries == residency");

    /* No uncore clock: a cycle count cannot become nanoseconds. */
    in.cha_hz = 0.0;
    CHECK(da_host_reduce(&in, &o) == 0, "reduce");
    CHECK(o.tor_residency_ns == DA_NA && o.tor_mean_entries == DA_NA, "no clock -> NA");
    CHECK(NEAR(o.prq_inserts_per_op, 1.0, 1e-12), "inserts/op needs no clock");
}

/* The armed window is not the batch. A caller that passes the batch's own
 * cycle count must get the batch's rate, and the armed window must still be
 * reported beside it -- the difference is this process's MMIO tail, not
 * device time. MEASURED 2026-09-08: one iMC read between the last completion
 * and the shutter took BAT_CYCLES from 10335 to 34582. */
static void t_batch_vs_armed(void)
{
    tgen_bstat_t b; da_dev_t armed, batch;
    memset(&b, 0, sizeof b);
    b.c[TGEN_BSTAT_BAT_CYCLES]     = 34582;      /* armed window, with the tail */
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED] = 4096;
    b.c[TGEN_BSTAT_BAT_OPS_DONE]   = 4096;
    b.c[TGEN_BSTAT_RD_INFLIGHT_ACC] = 9900000;
    set_ch(&b, 1, TGEN_BSTAT_CH_AR, 2048, 0, 2048);
    set_ch(&b, 0, TGEN_BSTAT_CH_AR, 2048, 0, 2048);

    CHECK(da_dev_reduce(&b, 2, 0, AXI, 0, &armed) == 0, "armed reduce");
    CHECK(da_dev_reduce(&b, 2, 0, AXI, 10335, &batch) == 0, "batch reduce");
    CHECK(armed.measure_cycles == 34582 && armed.armed_cycles == 34582, "armed cycles");
    CHECK(batch.measure_cycles == 10335 && batch.armed_cycles == 34582,
          "batch %llu armed %llu", (unsigned long long)batch.measure_cycles,
          (unsigned long long)batch.armed_cycles);
    /* the whole point: the rate is 3.3x different, and every other counter is
     * identical, so nothing else would have flagged it */
    CHECK(batch.achieved_gb_s > 3.0 * armed.achieved_gb_s, "rate %.3f vs %.3f",
          batch.achieved_gb_s, armed.achieved_gb_s);
    CHECK(batch.outstanding_mean > 3.0 * armed.outstanding_mean, "mean O");
    CHECK(NEAR(batch.completion_latency_mean_ns, armed.completion_latency_mean_ns, 1e-9),
          "Little's law does not use the window length");
}

int main(void)
{
    t_batch_vs_armed();
    t_weighted_stall();
    t_na_not_zero();
    t_identities();
    t_write_channel();
    t_host_frame();
    if (fails) { fprintf(stderr, "da_metrics_test: %d FAILURES\n", fails); return 1; }
    printf("da_metrics_test: PASS\n");
    return 0;
}
