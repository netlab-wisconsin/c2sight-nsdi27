/**
 * File: include/experiments/device_admission/da_metrics.h
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   L3 (device_admission), PURE: turn one armed BSTAT window into the device
 *   half of the frozen result.csv row, and turn one WORK-minus-IDLE CHA net
 *   into the host half.
 *
 *   Design authority:
 *     doc/specs/2026-09-08-device-outstanding-window-ds.zh.md section 5.1/5.2
 *     (the formulas, verbatim) and section 7 (the frozen schema);
 *     doc/specs/2026-09-08-device-allocation-replacement-ds.zh.md section 5.1
 *     (what a SHORT batch may and may not claim).
 *
 *   THE THREE UNIT MISTAKES THIS MODULE EXISTS TO PREVENT
 *
 *     1. ip_backpressure_frac has a CONDITIONAL denominator: stall cycles over
 *        VALID cycles, port-cycle weighted. Dividing by the whole window
 *        instead is ip_backpressure_cycles_frac, a different and much smaller
 *        number. Both are in the schema; neither may be printed under the
 *        other's name.
 *     2. outstanding_mean is the INTEGRAL of live occupancy over the window
 *        (RD_INFLIGHT_ACC / BAT_CYCLES), never the watermark and never the
 *        configured cap.
 *     3. host_tor_mean_entries (an entry COUNT) and host_tor_residency_ns (ns
 *        per insert) are different quantities from the same two counters. A
 *        mean entry count needs a window whose length is known on the HOST
 *        side; when the batch is microseconds long that window does not exist,
 *        so the entry count is left NA and the residency ratio -- which is
 *        window-length free -- is what gets reported. da_host_reduce() enforces
 *        that split rather than leaving it to the call site.
 */
#ifndef __DA_METRICS_H__
#define __DA_METRICS_H__

#include <stddef.h>
#include <stdint.h>

#include "device/traffic_generator.h"

/* NA in the CSV is an EMPTY FIELD, never 0. Every double below carries this
 * value when the counters could not produce it. */
#define DA_NA (-1.0)

typedef struct {
    int      ports;               /* active ports in the window                */
    double   axi_hz;
    uint64_t measure_cycles;      /* the batch's own cycles (see da_dev_reduce)*/
    uint64_t armed_cycles;        /* BAT_CYCLES -- the armed window, which is
                                   * LONGER whenever the host did anything
                                   * between the last completion and the
                                   * shutter                                   */
    uint64_t issued_ops;          /* BAT_OPS_ISSUED                            */
    uint64_t completed_ops;       /* BAT_OPS_DONE                              */
    uint64_t outstanding_acc;     /* RD_INFLIGHT_ACC + WR_INFLIGHT_ACC         */
    uint64_t outstanding_max;
    uint64_t req_valid[2];        /* [port] AR (reads) or AW (writes) VALID     */
    uint64_t req_stall[2];
    uint64_t req_fire[2];
    uint64_t w_valid[2], w_stall[2], w_fire[2];
    double   outstanding_mean;
    double   request_valid_duty;
    double   ip_backpressure_frac;
    double   ip_backpressure_cycles_frac;
    double   ip_backpressure_ns_per_req;
    double   accepted_gb_s;
    double   achieved_mops;
    double   achieved_gb_s;
    double   completion_latency_mean_ns;
    int      underflow;           /* the sticky BSTAT flag; nonzero invalidates */
} da_dev_t;

/* Reduce one snapshot. @is_write picks the request channel (AW instead of AR)
 * and the write inflight accumulator.
 *
 * @batch_cycles: the batch's OWN length in PLD cycles, or 0 to use the armed
 *      window's BAT_CYCLES. They are not the same number and the difference is
 *      not small.
 *
 *      BAT_CYCLES FREE-RUNS. traffic_generator.h says so ("every armed+counting
 *      cycle; free-runs across task gaps and across tasks"): it keeps counting
 *      from the launch until the shutter, so anything the host does between the
 *      last completion and tgen_bstat_snapshot() lands inside it. MEASURED
 *      2026-09-08: putting one iMC counter read (~60 us of perf syscalls)
 *      between the two took BAT_CYCLES from 10335 to 34582 on a batch whose
 *      outstanding integral was unchanged at 9.9e6 -- a 3.3x understatement of
 *      throughput with every other counter still perfect.
 *
 *      The hardware's own per-task cycle count (TGEN_LAST_TASK_DONE[63:32],
 *      latched at the task's DONE transition, max over the two ports) has no
 *      such tail, which is what the caller should pass.
 *
 * Returns 0, or -1 when the window is empty (zero cycles) -- the caller must
 * then mark the cell invalid rather than publish zeros. */
int da_dev_reduce(const tgen_bstat_t *b, int active_ports, int is_write,
                  double axi_hz, uint64_t batch_cycles, da_dev_t *o);

/* Per-port cycle identity: VALID == STALL + FIRE on the request channel.
 * Returns 0 when it holds for every active port. */
int da_dev_identities(const da_dev_t *d, char *why, size_t why_len);

/* ---- host half ------------------------------------------------------------ */

typedef struct {
    double tor_occupancy;   /* net TOR_OCCUPANCY.PRQ_NON_IOSF, CHA-clock entry-cycles */
    double tor_inserts;     /* net TOR_INSERTS.PRQ_NON_IOSF                    */
    double clockticks;      /* raw CLOCKTICKS summed over the same CHAs       */
    int    ncha;            /* CHAs that contributed to clockticks            */
    double cha_hz;          /* pass 0 to DERIVE it from clockticks/ncha/window */
    uint64_t completed_ops; /* the device cohort this window brackets          */
    double device_window_ns;/* the batch's own length, from the FPGA clock     */
    double host_window_ns;  /* the PMON envelope; 0 when not measured          */
} da_host_in_t;

typedef struct {
    double tor_mean_entries;   /* DA_NA unless the frame gate passes           */
    double tor_residency_ns;
    double prq_inserts_per_op;
    double cha_hz;             /* the clock actually used, measured or given   */
    int    frame_limited;      /* 1 when the host envelope is not the batch    */
    double frame_ratio;        /* host_window_ns / device_window_ns, 0 if unknown */
} da_host_t;

/* G_FRAME for a SHORT batch (replacement ds section 5.1). The host envelope is
 * accepted as the batch's own window only when it is within
 * DA_FRAME_TOL of the device-measured batch length. Otherwise
 * tor_mean_entries stays DA_NA and frame_limited is set -- the ratio metrics
 * (residency, inserts/op) are still produced, because neither depends on the
 * window's length. */
#define DA_FRAME_TOL 0.01

int da_host_reduce(const da_host_in_t *in, da_host_t *o);

#endif /* __DA_METRICS_H__ */
