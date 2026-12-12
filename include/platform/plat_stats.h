/**
 * File: include/platform/plat_stats.h
 * Author: Peichen Guo
 * Description:
 *   L0 distribution summaries: turn a raw sample array into the
 *   min / p25 / p50 / p75 / max / mean tuple that every probe in this repo
 *   prints. It exists to remove two recurring defects, not to add a feature.
 *
 *   (1) IN-PLACE SORTING. ~21 call sites in this tree call qsort() directly on
 *       the caller's sample buffer to find a median. That silently permutes a
 *       buffer the caller may still need — e.g. a latency array that is also
 *       dumped per-rep to CSV, or one that gets summarised twice with two
 *       different statistics. The functions here COPY first and sort the copy;
 *       the input array is never written.
 *
 *   (2) DISAGREEING PERCENTILE DEFINITIONS. The probes that predate this
 *       module take the median as `sorted[n/2]`; the bandwidth harness
 *       interpolates. Two definitions in one repo means two numbers for the
 *       same samples. This module fixes ONE definition, chosen so that
 *       migrating a probe does not move its published number:
 *
 *         NEAREST-RANK:  idx = floor(q*(n-1) + 0.5), clamped to [0, n-1]
 *
 *       For odd n this reproduces the historical `sorted[n/2]` EXACTLY, which
 *       is why a migrated probe reports the same median it did before the
 *       refactor. (The identity in fact holds for even n too, but odd n is the
 *       case the existing probes rely on, since they use an odd rep count so
 *       that `sorted[n/2]` is a real sample.) Nearest-rank never invents a
 *       value that was not measured — the reported p50 is always one of the
 *       actual samples, which matters when the distribution is multi-modal
 *       (an L1 hit and a DRAM miss are two populations, and their midpoint is
 *       a latency that never occurred).
 *
 *   REPORTING RULE (repo standing convention):
 *       Latency is reported as p50 with a p25-p75 whisker, NEVER as
 *       mean +/- std. Host TSC latency has a heavy right tail — a single
 *       34 us sample can sit in a 4096-sample set whose median is 558 ns —
 *       and as a result `mean` exceeds p75 in about 42 % of the measured
 *       corners, while `std` exceeds `mean`. A mean +/- std bar therefore
 *       describes a distribution this machine does not produce.
 *       `mean` is provided here ONLY for the PMON "mean[min,max]" reporting
 *       shape (per-CHA counter figures over reps), not for latency bars.
 *
 *   EDGE CASES (pinned by tests/unit/plat_stats_test.c):
 *     - n == 0, or a NULL array: every field is set to 0, INCLUDING n.
 *       Never crashes, never leaves *out uninitialised.
 *     - q is clamped to [0,1]; a NaN q is treated as 0.
 *     - Allocation failure for the sort copy: zeroed output, no crash.
 *       Callers can detect it as `out->n == 0` with a non-zero input n.
 *     - NaN samples in a double array: qsort's ordering of NaN is
 *       unspecified, so the result is unspecified. Filter NaN before calling.
 */

#ifndef __PLAT_STATS_H__
#define __PLAT_STATS_H__

#include <stddef.h>
#include <stdint.h>

/* A summarised sample distribution. All six statistics are doubles so that
 * the tick-based (uint64_t) and already-converted (double) call sites share
 * one reporting struct; @n is the number of samples actually summarised. */
typedef struct {
    double min, p25, p50, p75, max, mean;
    size_t n;
} plat_dist_t;

/* Summarise @n samples from @v into *@out. @v is NOT modified — an internal
 * copy is sorted. @out must be non-NULL. Sorting is done on the raw uint64_t
 * values, so ticks above 2^53 are ordered exactly (the conversion to double
 * happens only on the five values actually reported). */
void plat_dist_u64(const uint64_t *v, size_t n, plat_dist_t *out);

/* As plat_dist_u64, for samples already in engineering units (ns, GiB/s, ...). */
void plat_dist_dbl(const double *v, size_t n, plat_dist_t *out);

/* Nearest-rank quantiles of an UNSORTED @v, taken from ONE sorted copy.
 * @q holds @nq quantiles in [0,1] (each clamped exactly as plat_pctile_sorted_dbl
 * clamps); @out receives their values in the same order and the same units as
 * @v. @v is NOT modified.
 *
 * This exists so that a caller needing a quantile OUTSIDE the fixed
 * min/p25/p50/p75/max tuple — a p95/p99 tail, say — does not hand-roll a second
 * comparator and a second sort, which is the exact defect plat_dist_u64 was
 * written to remove. Asking for several quantiles at once is what keeps it to
 * one sort.
 *
 * On bad input (@v or @q or @out NULL, n == 0, absurd n) every @out entry is
 * set to 0 — never left uninitialised. @nq == 0 is a no-op. */
void plat_dist_q_u64(const uint64_t *v, size_t n, const double *q,
                     double *out, size_t nq);

/* Nearest-rank quantile of an ALREADY-SORTED-ASCENDING array. @q in [0,1]
 * (clamped). Returns 0.0 for n == 0 or a NULL array. Exposed because callers
 * that already hold a sorted array (a merge, a cumulative histogram) should
 * not pay a second copy+sort just to ask for one more quantile — and because
 * it is the single definition of "percentile" this repo uses. */
double plat_pctile_sorted_dbl(const double *sorted, size_t n, double q);

#endif /* __PLAT_STATS_H__ */
