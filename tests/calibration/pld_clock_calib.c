/**
 * File: tests/calibration/pld_clock_calib.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 *
 * Measure the TRUE FPGA PLD/app clock (ip2hdm_clk) frequency on the host's
 * wall-clock timebase, and compare it to the hard-coded TGEN_TIMER_HZ (400 MHz)
 * that converts device latencies (tgen task_cycle_counter) to nanoseconds.
 *
 * Why this exists
 * ---------------
 * Host latencies use host_timer, which calibrates TSC->ns against CLOCK_MONOTONIC
 * at startup -> host numbers are REAL nanoseconds. Device latencies use
 * tgen_cycles_to_ns() = cycles * 1e9 / 400e6, a NOMINAL constant that is never
 * checked. If the real PLD clock != 400 MHz, every device-frame ns is off by a
 * uniform scale, which contaminates any host(TSC)-vs-device(FPGA) comparison
 * (e.g. the UPI "ruler" in doc/opened_issues/latency_breakdown.md Sec 9.2d).
 *
 * Method (same cross-clock trick host_timer_calibrate uses for TSC)
 * -----------------------------------------------------------------
 * The CLST monitor exposes a free-running shared cycle counter, CLST_GLOBAL_TIMER
 * (BAR2 0x0090), that increments every st_clk while the monitor is RUNNING. The
 * top level wires u_clst_monitor.st_clk and u_traffic_gen.axi_clk to the SAME net
 * (axi_clk = ip2hdm_clk) in traffic_monitor.sv -> the CLST counter ticks the exact
 * clock the tgen latency counter ticks. So:
 *
 *   read TSC t0, read CLST c0;  sleep W ms;  read TSC t1, read CLST c1;
 *   f_pld = (c1 - c0) / wall_seconds(t1 - t0)
 *
 * The sleep length need not be precise: the TSC measures the ACTUAL interval, and
 * BOTH counters advance in lockstep through any OS preemption during the window,
 * so preemption does not bias the ratio. The only residual error is the tiny
 * (~MMIO-read-latency) skew between each paired TSC/CLST read; we run many trials
 * and report mean / median / std so a rare scheduling hiccup between a pair is
 * rejected.
 *
 * Output: per-trial f, then mean +/- std, median, min, max over N trials, the
 * implied ns/cycle, the error vs 400 MHz, and the TGEN_TIMER_HZ this run implies.
 *
 * NOTE: this issues a CLST global START (zeros + starts the shared counter) and a
 * STOP on exit. Do not run it concurrently with a CLST capture.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sched.h>
#include <math.h>

#include "device/avmm.h"
#include "util.h"
#include "platform/plat_timer.h"
#include "device/clst_monitor_host.h"

#define DEFAULT_BDF        "0000:bd:00.1"
#define DEFAULT_TRIALS     20
#define DEFAULT_WINDOW_MS  100
#define DEFAULT_CPU        0
#define ASSUMED_PLD_HZ     400000000.0   /* TGEN_TIMER_HZ */

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: sudo %s [--bdf BDF] [--trials N] [--window-ms W] [--cpu C]\n"
        "  --bdf BDF        device BDF (default %s)\n"
        "  --trials N       number of measurement windows (default %d)\n"
        "  --window-ms W    sleep per window in ms (default %d)\n"
        "  --cpu C          pin to this CPU before timing (default %d)\n",
        prog, DEFAULT_BDF, DEFAULT_TRIALS, DEFAULT_WINDOW_MS, DEFAULT_CPU);
}

int main(int argc, char **argv)
{
    const char *bdf = DEFAULT_BDF;
    int trials = DEFAULT_TRIALS;
    int window_ms = DEFAULT_WINDOW_MS;
    int cpu = DEFAULT_CPU;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bdf") && i + 1 < argc)            bdf = argv[++i];
        else if (!strcmp(argv[i], "--trials") && i + 1 < argc)    trials = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--window-ms") && i + 1 < argc) window_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu") && i + 1 < argc)       cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); usage(argv[0]); return 2; }
    }
    if (trials < 1 || window_ms < 1) { usage(argv[0]); return 2; }

    /* Pin: TSC is invariant within a package, but migration mid-window can skew a
     * paired read. Pin before calibrating. */
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        fprintf(stderr, "[warn] sched_setaffinity(cpu=%d) failed; continuing\n", cpu);

    /* BAR must be armed or all MMIO silently fails (CLAUDE.md gotcha). */
    if (check_pcie_command(bdf) != 0) {
        char cmd[160];
        snprintf(cmd, sizeof(cmd), "setpci -s %s COMMAND=0x006", bdf);
        fprintf(stderr, "[bar] COMMAND not armed; running: %s\n", cmd);
        if (system(cmd) != 0 || check_pcie_command(bdf) != 0) {
            fprintf(stderr, "[err] could not arm the BAR; aborting\n");
            return 1;
        }
    }

    host_timer_calibrate();
    double tsc_per_ns = host_timer_tsc_per_ns();
    if (tsc_per_ns <= 0.0) { fprintf(stderr, "[err] TSC calibration failed\n"); return 1; }
    printf("[cal] host TSC = %.6f ticks/ns (%.4f MHz), cpu=%d\n",
           tsc_per_ns, tsc_per_ns * 1000.0, cpu);

    struct avmm_mem m;
    if (avmm_mem_open(&m, bdf, 2, 1) != 0) {
        fprintf(stderr, "[err] avmm_mem_open(%s, BAR2) failed\n", bdf);
        return 1;
    }

    /* Start the free-running shared counter (zeros it, then ticks every st_clk). */
    if (clst_global_start(&m) != 0) {
        fprintf(stderr, "[err] clst_global_start failed\n");
        avmm_mem_close(&m); return 1;
    }
    usleep(2000); /* let the CTRL->st_clk CDC settle and the counter advance */

    /* Sanity: confirm the counter is actually advancing. */
    uint64_t s0 = 0, s1 = 0;
    clst_global_read_timer(&m, &s0);
    usleep(10000);
    clst_global_read_timer(&m, &s1);
    if (((s1 - s0) & 0xFFFFFFFFFFFFULL) == 0) {
        fprintf(stderr, "[err] CLST_GLOBAL_TIMER not advancing (read %llu == %llu). "
                "Is the bitstream loaded / BAR armed?\n",
                (unsigned long long)s0, (unsigned long long)s1);
        clst_global_stop(&m); avmm_mem_close(&m); return 1;
    }

    printf("\n  trial    cycles      wall_ms     f(MHz)    ns/cyc\n");
    printf(  "  -----  ----------  ----------  --------  --------\n");

    double *fhz = calloc((size_t)trials, sizeof(double));
    if (!fhz) { clst_global_stop(&m); avmm_mem_close(&m); return 1; }

    for (int t = 0; t < trials; t++) {
        uint64_t c0 = 0, c1 = 0;
        /* Read TSC then CLST at each end; the ~MMIO offset is the same at both
         * ends and cancels in the ratio. */
        uint64_t ta = host_tsc_begin();
        clst_global_read_timer(&m, &c0);
        usleep((useconds_t)window_ms * 1000);
        uint64_t tb = host_tsc_begin();
        clst_global_read_timer(&m, &c1);

        uint64_t dticks = tb - ta;
        uint64_t dcyc   = (c1 - c0) & 0xFFFFFFFFFFFFULL;   /* 48-bit, no wrap in ms */
        double wall_ns  = (double)dticks / tsc_per_ns;
        double f        = (double)dcyc * 1e9 / wall_ns;    /* Hz */
        fhz[t] = f;

        printf("  %5d  %10llu  %10.3f  %8.3f  %8.4f\n",
               t, (unsigned long long)dcyc, wall_ns / 1e6,
               f / 1e6, 1e9 / f);
    }

    clst_global_stop(&m);
    avmm_mem_close(&m);

    /* Stats over trials. */
    double sum = 0.0;
    for (int t = 0; t < trials; t++) sum += fhz[t];
    double mean = sum / trials;
    double var = 0.0;
    for (int t = 0; t < trials; t++) { double d = fhz[t] - mean; var += d * d; }
    double sd = (trials > 1) ? sqrt(var / (trials - 1)) : 0.0;

    qsort(fhz, (size_t)trials, sizeof(double), cmp_double);
    double med = (trials & 1) ? fhz[trials / 2]
                              : 0.5 * (fhz[trials / 2 - 1] + fhz[trials / 2]);
    double lo = fhz[0], hi = fhz[trials - 1];

    double err_ppm = (mean - ASSUMED_PLD_HZ) / ASSUMED_PLD_HZ * 1e6;

    printf("\n=== PLD clock (ip2hdm_clk) over %d trials x %d ms ===\n", trials, window_ms);
    printf("  mean   = %.4f MHz  (%.5f ns/cycle)\n", mean / 1e6, 1e9 / mean);
    printf("  std    = %.4f MHz  (%.1f ppm, CoV %.2e)\n", sd / 1e6,
           mean > 0 ? sd / mean * 1e6 : 0.0, mean > 0 ? sd / mean : 0.0);
    printf("  median = %.4f MHz\n", med / 1e6);
    printf("  range  = [%.4f, %.4f] MHz\n", lo / 1e6, hi / 1e6);
    printf("\n  assumed TGEN_TIMER_HZ = %.4f MHz (%.4f ns/cycle)\n",
           ASSUMED_PLD_HZ / 1e6, 1e9 / ASSUMED_PLD_HZ);
    printf("  measured - assumed    = %+.4f MHz  (%+.1f ppm, %+.3f %%)\n",
           (mean - ASSUMED_PLD_HZ) / 1e6, err_ppm, err_ppm / 1e4);
    printf("  -> implied TGEN_TIMER_HZ = %lluULL\n",
           (unsigned long long)llround(mean));
    if (fabs(err_ppm) < 1000.0)
        printf("  verdict: within 0.1%% of 400 MHz -> scale is NOT the cause; "
               "device-frame ns are sound.\n");
    else
        printf("  verdict: off by %+.3f %% -> set TGEN_TIMER_HZ to the implied value "
               "(or scale device ns by %.6f) and re-derive.\n",
               err_ppm / 1e4, ASSUMED_PLD_HZ / mean);

    free(fhz);
    return 0;
}
