/**
 * File: src/platform/plat_timer.c
 * Author: Peichen Guo
 * Description: Implementation of host_timer.h.
 */

#include <time.h>
#include <unistd.h>
#include "platform/plat_timer.h"

static double g_tsc_per_ns = 0.0;

double host_timer_tsc_per_ns(void) { return g_tsc_per_ns; }

void host_timer_calibrate(void)
{
    /* 100 ms window is enough to average out ~25 ns clock_gettime jitter
     * while staying short enough that the calibrate phase doesn't bloat
     * test startup. Two pairs of (clock, tsc) reads bracket the sleep so
     * we can compute (delta tsc) / (delta ns). */
    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    uint64_t t0 = host_tsc_begin();
    usleep(100 * 1000);
    uint64_t t1 = host_tsc_end(0);
    clock_gettime(CLOCK_MONOTONIC, &ts1);

    uint64_t ns = (uint64_t)(ts1.tv_sec - ts0.tv_sec) * 1000000000ull
                + (uint64_t)(ts1.tv_nsec - ts0.tv_nsec);
    uint64_t ticks = t1 - t0;
    g_tsc_per_ns = (ns > 0) ? ((double)ticks / (double)ns) : 0.0;
}

uint64_t host_tsc_to_ns(uint64_t ticks)
{
    if (g_tsc_per_ns <= 0.0) return 0;
    return (uint64_t)((double)ticks / g_tsc_per_ns);
}
