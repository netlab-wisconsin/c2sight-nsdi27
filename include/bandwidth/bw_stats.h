/**
 * File: include/bandwidth/bw_stats.h
 * Author: Peichen Guo
 * Description:
 *   Pure-logic helpers for the bandwidth harness: pairing TGEN trace beats
 *   into per-op latencies, and percentiles over those latencies. No I/O, no
 *   hardware — unit-tested by src/bandwidth/bw_stats_test.c without root.
 *
 *   The traffic generator self-reports two beats per device op: ISSUE (AR/AW
 *   accepted) and DONE (R-last / B), both stamped from the shared 48-bit
 *   400 MHz timer and tagged with the 12-bit AXI op_id. Under an open-loop
 *   (pipelined) run many ops are in flight at once, so DONE beats arrive out
 *   of order relative to ISSUE beats and must be matched by op_id.
 */
#ifndef __BW_STATS_H__
#define __BW_STATS_H__

#include <stddef.h>
#include <stdint.h>

#define BW_BEAT_ISSUE 0
#define BW_BEAT_DONE  1

typedef struct {
    uint64_t ts;      /* 48-bit shared timestamp, 400 MHz ticks */
    uint16_t op_id;   /* 12-bit AXI id                          */
    uint8_t  kind;    /* BW_BEAT_ISSUE / BW_BEAT_DONE           */
} bw_beat_t;

/**
 * bw_pair_latencies - match DONE beats to their ISSUE beats by op_id.
 *
 * Walks @beats in order. An ISSUE records the timestamp for its op_id
 * (replacing any earlier unmatched ISSUE with the same id — ids wrap every
 * 4096 ops). A DONE with a recorded ISSUE emits (ts_done - ts_issue) and
 * clears the slot. A DONE with no recorded ISSUE is dropped, as is any
 * ISSUE never followed by a DONE (trace ring truncation).
 *
 * @lat_ticks: output, caller-allocated, at least @max_pairs entries.
 * Returns the number of pairs written.
 */
size_t bw_pair_latencies(const bw_beat_t *beats, size_t n,
                         uint64_t *lat_ticks, size_t max_pairs);

/**
 * bw_percentile - @p-th percentile (0..100) of @v.
 * SORTS @v IN PLACE. Linear interpolation between adjacent ranks.
 * Returns 0.0 when n == 0; returns v[0] when n == 1.
 */
double bw_percentile(uint64_t *v, size_t n, double p);

/* Mean of @v (0.0 when n == 0). Does not modify @v. */
double bw_mean(const uint64_t *v, size_t n);

/* 400 MHz shared-timer ticks -> nanoseconds. */
static inline double bw_ticks_to_ns(double ticks) { return ticks * 2.5; }

#endif /* __BW_STATS_H__ */
