/**
 * File: src/experiments/device_admission/da_metrics.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description: see da_metrics.h.
 */
#include <stdio.h>
#include <string.h>

#include "experiments/device_admission/da_metrics.h"

int da_dev_reduce(const tgen_bstat_t *b, int active_ports, int is_write,
                  double axi_hz, uint64_t batch_cycles, da_dev_t *o)
{
    tgen_bstat_ch_t req_ch = is_write ? TGEN_BSTAT_CH_AW : TGEN_BSTAT_CH_AR;
    uint64_t sum_v = 0, sum_s = 0, sum_f = 0;
    double cycles, port_cycles;

    if (!b || !o || active_ports <= 0 || active_ports > 2 || axi_hz <= 0.0) return -1;
    memset(o, 0, sizeof *o);
    o->ports = active_ports;
    o->axi_hz = axi_hz;
    o->armed_cycles   = b->c[TGEN_BSTAT_BAT_CYCLES];
    o->measure_cycles = batch_cycles ? batch_cycles : o->armed_cycles;
    o->issued_ops     = b->c[TGEN_BSTAT_BAT_OPS_ISSUED];
    o->completed_ops  = b->c[TGEN_BSTAT_BAT_OPS_DONE];
    o->outstanding_acc = b->c[TGEN_BSTAT_RD_INFLIGHT_ACC] + b->c[TGEN_BSTAT_WR_INFLIGHT_ACC];
    o->outstanding_max = is_write ? b->c[TGEN_BSTAT_WR_INFLIGHT_MAX]
                                  : b->c[TGEN_BSTAT_RD_INFLIGHT_MAX];
    o->underflow = (int)b->c[TGEN_BSTAT_INFLIGHT_UNDERFLOW];

    /* Port index 0 of the arrays is engine port 1 (the legacy engine), index 1
     * is engine port 0 -- the same order the runner arms them and the same
     * order the p1 / p0 CSV columns use. */
    for (int i = 0; i < 2; i++) {
        int port = (i == 0) ? 1 : 0;
        o->req_valid[i] = tgen_bstat_ch(b, port, req_ch, TGEN_BSTAT_VALID);
        o->req_stall[i] = tgen_bstat_ch(b, port, req_ch, TGEN_BSTAT_STALL);
        o->req_fire[i]  = tgen_bstat_ch(b, port, req_ch, TGEN_BSTAT_FIRE);
        o->w_valid[i]   = tgen_bstat_ch(b, port, TGEN_BSTAT_CH_W, TGEN_BSTAT_VALID);
        o->w_stall[i]   = tgen_bstat_ch(b, port, TGEN_BSTAT_CH_W, TGEN_BSTAT_STALL);
        o->w_fire[i]    = tgen_bstat_ch(b, port, TGEN_BSTAT_CH_W, TGEN_BSTAT_FIRE);
        sum_v += o->req_valid[i];
        sum_s += o->req_stall[i];
        sum_f += o->req_fire[i];
    }
    if (o->measure_cycles == 0) return -1;
    cycles = (double)o->measure_cycles;
    port_cycles = cycles * (double)active_ports;

    o->outstanding_mean = (double)o->outstanding_acc / cycles;
    o->request_valid_duty = (double)sum_v / port_cycles;
    /* CONDITIONAL denominator -- see the header. NA, not 0, when the request
     * channel never asserted VALID at all. */
    o->ip_backpressure_frac = sum_v ? (double)sum_s / (double)sum_v : DA_NA;
    o->ip_backpressure_cycles_frac = (double)sum_s / port_cycles;
    o->ip_backpressure_ns_per_req = sum_f ? (double)sum_s / (double)sum_f / axi_hz * 1e9 : DA_NA;
    o->accepted_gb_s = 64.0 * (double)sum_f / cycles * axi_hz / 1e9;
    o->achieved_mops = (double)o->completed_ops * (axi_hz / 1e6) / cycles;
    o->achieved_gb_s = 64.0 * (double)o->completed_ops / cycles * axi_hz / 1e9;
    /* Little's law over the armed window. Only a cohort that starts and ends
     * drained may read this as a mean AXI latency -- the runner's R_COHORT
     * gate is what establishes that, not this function. */
    o->completion_latency_mean_ns = o->completed_ops
        ? (double)o->outstanding_acc / (double)o->completed_ops / axi_hz * 1e9
        : DA_NA;
    return 0;
}

int da_dev_identities(const da_dev_t *d, char *why, size_t why_len)
{
    if (!d) return -1;
    for (int i = 0; i < 2; i++) {
        if (d->req_valid[i] != d->req_stall[i] + d->req_fire[i]) {
            if (why) snprintf(why, why_len,
                              "G_COUNTS: port %d request VALID %llu != STALL %llu + FIRE %llu",
                              i == 0 ? 1 : 0,
                              (unsigned long long)d->req_valid[i],
                              (unsigned long long)d->req_stall[i],
                              (unsigned long long)d->req_fire[i]);
            return -1;
        }
    }
    if (d->underflow) {
        if (why) snprintf(why, why_len, "G_COUNTS: BSTAT INFLIGHT_UNDERFLOW is set");
        return -1;
    }
    if (d->issued_ops != d->completed_ops) {
        if (why) snprintf(why, why_len, "R_COHORT: issued %llu != completed %llu",
                          (unsigned long long)d->issued_ops,
                          (unsigned long long)d->completed_ops);
        return -1;
    }
    return 0;
}

int da_host_reduce(const da_host_in_t *in, da_host_t *o)
{
    double occ_ns, hz;

    if (!in || !o) return -1;
    memset(o, 0, sizeof *o);
    o->tor_mean_entries = DA_NA;
    o->tor_residency_ns = DA_NA;
    o->prq_inserts_per_op = DA_NA;

    /* The CHA clock, MEASURED from the same window rather than assumed from
     * MSR 0x620: CLOCKTICKS is programmed in the same pass, so clk / ncha over
     * the window's own length is this run's uncore frequency and it cannot
     * disagree with the counters it converts. A caller that pinned the ratio
     * and wants to use it can still pass cha_hz explicitly. */
    hz = in->cha_hz;
    if (hz <= 0.0 && in->ncha > 0 && in->host_window_ns > 0.0 && in->clockticks > 0.0)
        hz = in->clockticks / (double)in->ncha / in->host_window_ns * 1e9;
    o->cha_hz = hz > 0.0 ? hz : DA_NA;

    if (in->completed_ops && in->tor_inserts != 0.0)
        o->prq_inserts_per_op = in->tor_inserts / (double)in->completed_ops;

    if (hz > 0.0 && in->tor_inserts > 0.0) {
        /* occupancy is in CHA-clock entry-cycles; the ratio to inserts is the
         * mean lifetime of one entry and needs no window length at all. */
        o->tor_residency_ns = in->tor_occupancy / in->tor_inserts / hz * 1e9;
    }

    o->frame_ratio = (in->device_window_ns > 0.0 && in->host_window_ns > 0.0)
                   ? in->host_window_ns / in->device_window_ns : 0.0;
    o->frame_limited = !(o->frame_ratio >= 1.0 - DA_FRAME_TOL &&
                         o->frame_ratio <= 1.0 + DA_FRAME_TOL);
    if (!o->frame_limited && hz > 0.0 && in->host_window_ns > 0.0) {
        occ_ns = in->tor_occupancy / hz * 1e9;
        o->tor_mean_entries = occ_ns / in->host_window_ns;
    }
    return 0;
}
