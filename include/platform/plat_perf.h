/**
 * File: include/platform/plat_perf.h
 * Author: Peichen Guo
 * Description:
 *   Thin wrapper around perf_event_open(2) for the coherence-test matrix.
 *   Opens a single group of hardware-cache counters (L1d/LL/NODE × R/W ×
 *   access/miss). The whole group is enabled/disabled atomically so the
 *   counts cover exactly the bracketed region.
 *
 *   PERF_TYPE_HW_CACHE is portable across vendors — the kernel maps each
 *   (cache, op, result) triple to the right raw event for the running CPU.
 *
 *   Caveats:
 *     - LL R/W cover the last-level cache from the *core's* point of
 *       view, NOT the uncore CHA counters (those are in cha_monitor).
 *     - NODE R/W measure off-package memory access. On Sapphire Rapids
 *       with a CXL device, accesses to the HDM NUMA node count here.
 *     - Tiny bracket = noisy counts. A single load may report 0 or 1
 *       hits depending on whether the µop made it past speculation.
 *       Use coh_run_cell's --repeat to amortize.
 */

#ifndef __PLAT_PERF_H__
#define __PLAT_PERF_H__

#include <stdint.h>

typedef struct {
    uint64_t l1d_rd_acc, l1d_rd_miss;
    uint64_t l1d_wr_acc, l1d_wr_miss;
    uint64_t ll_rd_acc,  ll_rd_miss;
    uint64_t ll_wr_acc,  ll_wr_miss;
    uint64_t node_rd_acc, node_rd_miss;
} host_perf_result_t;

typedef struct host_perf host_perf_t;

/* Open the counter group. Counters are created disabled — call
 * host_perf_enable() before the region of interest. Returns 0 on success;
 * on failure prints to stderr and returns -1 (the caller can continue
 * without PMU but should treat all counters as zero). */
int  host_perf_open  (host_perf_t **out);

void host_perf_close (host_perf_t  *p);

/* Zero all counters in the group. Safe to call while running. */
void host_perf_reset (host_perf_t  *p);

void host_perf_enable (host_perf_t *p);
void host_perf_disable(host_perf_t *p);

/* Snapshot the current group values into @r. */
void host_perf_read  (host_perf_t  *p, host_perf_result_t *r);

#endif /* __PLAT_PERF_H__ */
