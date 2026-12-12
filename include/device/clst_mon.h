/**
 * File: include/device/clst_mon.h
 * Author: Peichen Guo
 * Description:
 *   Background CLST monitor — wraps clst_monitor_host.c (BAR2 register
 *   access, beat decode, snoop counting) in a pthread that polls all
 *   four AXI-ST channels for the lifetime of the test.
 *
 *   The standalone bin/clst_monitor and the in-process coh_runner both
 *   build on this library. coh_runner uses it to keep a single PA filter
 *   active for the whole cell window — without spawning a subprocess.
 *
 *   Threading: exactly one clst_mon_t instance may be active at a time
 *   in a process (the underlying snoop counters in clst_monitor_host.c
 *   are static globals). The poll thread RMWs those counters; the
 *   creator thread reads them via clst_mon_snapshot_*() — reads/writes
 *   are made atomic in clst_monitor_host.c.
 */
#ifndef __CLST_MON_H__
#define __CLST_MON_H__

#include <stdint.h>
#include <stdio.h>

#define CLST_MON_NUM_CHANNELS 4

typedef struct clst_mon clst_mon_t;

typedef struct {
    uint64_t total_frames;
    uint64_t host_events;
    uint64_t host_s_to_i;
    uint64_t host_valid_to_i;
    uint64_t host_valid_any;
    uint64_t dev_events;
    uint64_t dev_i_to_s;
    uint64_t dev_valid_to_i;
    uint64_t imprecise_ip;
} clst_mon_counts_t;

typedef struct {
    const char *bdf;          /* FPGA PF1 BDF, e.g. "0000:bd:00.1"        */
    uint64_t    filter_addr;  /* byte address (0 + size=0 -> filter off)  */
    uint64_t    filter_size;  /* bytes; programs the HW addr filter too   */
    int         filter_noise; /* nonzero -> enable HW noise filter        */
    FILE       *beat_log;     /* per-beat human-readable log; NULL = none */
    int         trace;        /* nonzero -> also drain the HDM (0x300) +   *
                               * TGEN-trace (0x2C8) frames and mirror CLST *
                               * beats into one unified timestamp-sorted   *
                               * trace, dumped by clst_mon_dump_trace().   */
    /* Optional HDM address-range filter (only meaningful when trace!=0).
     * Window is HDM DEVICE-OFFSET byte space, NOT the CXL PA. Off by default. */
    int         hdm_filter;       /* nonzero -> enable the HDM addr filter   */
    uint64_t    hdm_filter_addr;  /* device-offset byte addr (64B-aligned)   */
    uint32_t    hdm_filter_lines; /* window length in cache lines            */
} clst_mon_cfg_t;

/* Open BAR2, RESET+START all 4 channels, spawn the poll thread.
 * Returns a handle on success; NULL (with errno set) on failure. */
clst_mon_t *clst_mon_start(const clst_mon_cfg_t *cfg);

/* Atomic load of the cumulative H2D snoop count since start. */
uint64_t clst_mon_snoops(clst_mon_t *m);
void     clst_mon_snoops_per_channel(clst_mon_t *m,
                                     uint64_t out[CLST_MON_NUM_CHANNELS]);

/* Atomic snapshot of classified real CLST frames since clst_mon_start().
 * These counters use the same hardware ingress filter as the beat log.
 * Take two snapshots around a phase and subtract fields to get a phase delta. */
void     clst_mon_counts(clst_mon_t *m, clst_mon_counts_t *out);

/* Swap the per-beat log destination on a running monitor. Used by
 * coh_runner to split test-phase and dealloc-phase beats into two files
 * without stopping the FPGA tracking (no monitor gap). Beats are buffered
 * in capture order and flushed sorted by (timestamp, channel); this call
 * flushes everything captured so far to the OLD log before redirecting, so
 * test-phase beats stay in the test file. The OLD FILE* is written only
 * during this call, so it may be closed once this returns. */
void clst_mon_set_beat_log(clst_mon_t *m, FILE *new_log);

/* Dump the unified event trace (CLST + HDM + TGEN) sorted by
 * (timestamp, source, seq) as CSV to `path`:
 *   ts_cycles,ts_ns,source,sub,dir,addr,detail,seq
 * Only meaningful when the monitor was started with cfg->trace != 0.
 * Safe to call while the poll thread runs: it sorts + copies a private
 * snapshot under buf_lock, then formats/writes the file with the lock
 * released (so draining isn't stalled). Call it before clst_mon_stop(),
 * which frees the buffer. Returns 0 on success, -1 on bad args / OOM /
 * file-open failure. Write under log/ only. */
int clst_mon_dump_trace(clst_mon_t *m, const char *path);

/* Signal stop, join the poll thread, STOP all channels, drain residual
 * beats, close BAR2. Returns 0 on success.
 * After return, *m is freed and the handle is invalid. */
int clst_mon_stop(clst_mon_t *m);

#endif /* __CLST_MON_H__ */
