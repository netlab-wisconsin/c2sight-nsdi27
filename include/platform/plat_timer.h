/**
 * File: include/platform/plat_timer.h
 * Author: Peichen Guo
 * Description:
 *   Nanosecond-precision host-side timestamping for the coherence-test
 *   matrix. Uses x86 rdtscp with surrounding lfences so we measure exactly
 *   the bracketed region. Calibration against CLOCK_MONOTONIC at startup
 *   converts TSC ticks to nanoseconds.
 *
 *   The caller is responsible for pinning to a single CPU before timing
 *   (sched_setaffinity) — TSC is invariant within a Sapphire Rapids package
 *   but cross-socket offsets aren't guaranteed identical, and migration mid-
 *   measurement can produce negative-looking deltas.
 */

#ifndef __PLAT_TIMER_H__
#define __PLAT_TIMER_H__

#include <stdint.h>
#include <x86intrin.h>

/* Calibrate the ticks-per-nanosecond ratio against CLOCK_MONOTONIC. Run
 * once at startup, before any host_tsc_to_ns() call. ~110 ms of wall time. */
void host_timer_calibrate(void);

/* Cached ticks-per-nanosecond (as double, ~2.4 on SPR). 0.0 until calibrate
 * has been called — host_tsc_to_ns() returns 0 in that case. */
double host_timer_tsc_per_ns(void);

/* lfence + rdtscp — full serialization, then read TSC. Use as the start
 * timestamp; pair with host_tsc_end(). */
static inline uint64_t host_tsc_begin(void)
{
    unsigned aux;
    _mm_lfence();
    uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
}

/* rdtscp + lfence, then subtract @start. Returns elapsed TSC ticks. */
static inline uint64_t host_tsc_end(uint64_t start)
{
    unsigned aux;
    uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t - start;
}

uint64_t host_tsc_to_ns(uint64_t ticks);

#endif /* __PLAT_TIMER_H__ */
