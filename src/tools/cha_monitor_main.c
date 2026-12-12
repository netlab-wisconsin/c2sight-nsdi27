/**
 * File: src/tools/cha_monitor_main.c
 * Author: Peichen Guo
 * Description:
 *   Thin CLI shim over the L0 CHA sampler (platform/plat_pmon_sampler.h). Parses the same
 *   flags as the previous monolithic cha_monitor binary, opens stdout
 *   as the per-interval row log, runs for the requested duration, and
 *   prints end-of-window totals.
 */

#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "platform/plat_pmon_sampler.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sigint(int sig) { (void)sig; g_stop = 1; }

static void usage(const char *prog)
{
    printf("Usage: %s [options]\n", prog);
    printf("  -t, --time <sec>      Capture duration (default: 5)\n");
    printf("  -i, --interval <ms>   Sampling period (default: 1000)\n");
    printf("  -a, --core0 <cpu>     CPU for socket-0 MSR fd (default: 0)\n");
    printf("  -b, --core1 <cpu>     CPU for socket-1 MSR fd (default: 32; -1 = skip)\n");
    printf("  -q, --quiet           Hide per-interval rows; print totals only\n");
    printf("  -h, --help            Show this help\n");
}

int main(int argc, char *argv[])
{
    int duration_sec = 5;
    int interval_ms  = 1000;
    int core0        = 0;
    int core1        = 32;
    int quiet        = 0;

    static struct option opts[] = {
        {"time",     required_argument, 0, 't'},
        {"interval", required_argument, 0, 'i'},
        {"core0",    required_argument, 0, 'a'},
        {"core1",    required_argument, 0, 'b'},
        {"quiet",    no_argument,       0, 'q'},
        {"help",     no_argument,       0, 'h'},
        {0,0,0,0}
    };
    int c;
    while ((c = getopt_long(argc, argv, "t:i:a:b:qh", opts, NULL)) != -1) {
        switch (c) {
        case 't':
            duration_sec = atoi(optarg);
            if (duration_sec <= 0) duration_sec = 1;
            break;
        case 'i':
            interval_ms = atoi(optarg);
            if (interval_ms < 10) interval_ms = 10;
            break;
        case 'a': core0 = atoi(optarg); break;
        case 'b': core1 = atoi(optarg); break;
        case 'q': quiet = 1; break;
        case 'h': usage(argv[0]); return 0;
        case '?': return 1;
        default:  return 1;
        }
    }

    signal(SIGINT, on_sigint);

    printf("[cha_monitor] duration=%ds interval=%dms\n",
           duration_sec, interval_ms);

    plat_cha_sampler_cfg_t cfg = {
        .core_s0        = core0,
        .core_s1        = core1,
        .interval_ms    = interval_ms,
        .row_log        = quiet ? NULL : stdout,
        .row_log_header = 1,
    };
    plat_cha_sampler_t *m = plat_cha_sampler_start(&cfg);
    if (!m) { perror("plat_cha_sampler_start"); return 1; }

    printf("[cha_monitor] sockets=%d events=%d\n",
           plat_cha_sampler_nsockets(m), plat_cha_sampler_nevents(m));
    printf("[cha_monitor] events:");
    for (int e = 0; e < plat_cha_sampler_nevents(m); e++) {
        printf(" %s%s", plat_cha_sampler_event_name(m, e),
               e == plat_cha_sampler_nevents(m) - 1 ? "\n" : ",");
    }
    fflush(stdout);

    /* Sleep for the duration in 100ms ticks so SIGINT exits promptly. */
    for (int i = 0; i < duration_sec * 10; i++) {
        if (g_stop) break;
        usleep(100 * 1000);
    }

    uint64_t totals[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS];
    plat_cha_sampler_snapshot(m, totals);
    int ns = plat_cha_sampler_nsockets(m);
    int ne = plat_cha_sampler_nevents(m);
    plat_cha_sampler_stop(m);

    printf("\n[cha_monitor] totals over capture window:\n");
    for (int s = 0; s < ns; s++) {
        for (int e = 0; e < ne; e++) {
            printf("  socket %d / %-18s = %lu\n",
                   s, plat_cha_sampler_event_name(NULL, e),
                   (unsigned long)totals[s][e]);
        }
    }
    return 0;
}
