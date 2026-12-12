/**
 * File: src/tools/clst_monitor_main.c
 * Author: Peichen Guo
 * Description:
 *   Thin CLI shim over clst_mon (see include/clst_mon.h). Parses the
 *   same flags as the previous monolithic clst_monitor binary, opens a
 *   beat log if none was provided, starts the monitor, sleeps for the
 *   requested duration, and stops it.
 */

#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "device/clst_mon.h"
#include "device/clst_monitor_host.h"  /* for per-channel snoop printing      */

static volatile sig_atomic_t g_stop = 0;
static void on_sigint(int sig) { (void)sig; g_stop = 1; }

static int ensure_log_path(char **out_path)
{
    if (*out_path) return 0;

    static char buf[256];
    struct stat st;
    if (stat("./log", &st) == -1 && mkdir("./log", 0755) == -1) {
        perror("mkdir ./log");
        return -1;
    }
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    snprintf(buf, sizeof(buf), "./log/clst_%04d%02d%02d_%02d%02d.log",
             t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
             t->tm_hour, t->tm_min);
    *out_path = buf;
    return 0;
}

static void usage(const char *prog)
{
    printf("Usage: %s [options]\n", prog);
    printf("  -t, --time <sec>          Monitor duration (default: 1)\n");
    printf("  -l, --log <file>          Beat log path (default: ./log/clst_<ts>.log)\n");
    printf("  -b, --bdf <bdf>           FPGA PF1 BDF (default: 0000:bd:00.1)\n");
    printf("      --filter-addr <hex>   Start of address range to capture (default: 0 = all)\n");
    printf("      --filter-size <hex>   Size of address range in bytes  (default: 0 = all)\n");
    printf("      --noise-filter        Drop noise beats in HW (IP cache uninvolved: ip_orig==ip_final==Invalid)\n");
    printf("  -h, --help                Show this help\n");
    printf("\n");
    printf("  --filter-addr/--filter-size and --noise-filter are programmed into the\n");
    printf("  FPGA hardware filter, so filtered beats are dropped before they consume\n");
    printf("  ring-buffer space.\n");
}

int main(int argc, char *argv[])
{
    int      duration_sec = 1;
    char    *log_path     = NULL;
    char    *bdf          = "0000:bd:00.1";
    uint64_t filter_addr  = 0;
    uint64_t filter_size  = 0;
    int      filter_noise = 0;

    enum { OPT_FILTER_ADDR = 1000, OPT_FILTER_SIZE, OPT_NOISE_FILTER };
    static struct option opts[] = {
        {"time",         required_argument, 0, 't'},
        {"log",          required_argument, 0, 'l'},
        {"bdf",          required_argument, 0, 'b'},
        {"filter-addr",  required_argument, 0, OPT_FILTER_ADDR},
        {"filter-size",  required_argument, 0, OPT_FILTER_SIZE},
        {"noise-filter", no_argument,       0, OPT_NOISE_FILTER},
        {"help",         no_argument,       0, 'h'},
        {0,0,0,0}
    };
    int c;
    while ((c = getopt_long(argc, argv, "t:l:b:h", opts, NULL)) != -1) {
        switch (c) {
        case 't':
            duration_sec = atoi(optarg);
            if (duration_sec <= 0) duration_sec = 1;
            break;
        case 'l': log_path    = optarg;                       break;
        case 'b': bdf         = optarg;                       break;
        case OPT_FILTER_ADDR: filter_addr = strtoull(optarg, NULL, 0); break;
        case OPT_FILTER_SIZE: filter_size = strtoull(optarg, NULL, 0); break;
        case OPT_NOISE_FILTER: filter_noise = 1;              break;
        case 'h': usage(argv[0]); return 0;
        case '?': return 1;
        default: return 1;
        }
    }

    if (ensure_log_path(&log_path) != 0) return 1;
    FILE *fp = fopen(log_path, "w");
    if (!fp) { perror("fopen log"); return 1; }

    printf("Configuration:\n");
    printf("  Duration   : %d s\n", duration_sec);
    printf("  Log File   : %s\n", log_path);
    printf("  BDF (PF1)  : %s\n", bdf);
    if (filter_size)
        printf("  Filter     : 0x%lx + 0x%lx (%lu cache lines)\n",
               filter_addr, filter_size,
               (unsigned long)((filter_size + 63) / 64));
    else
        printf("  Filter     : (none — capturing all addresses)\n");
    printf("  Noise filt : %s\n", filter_noise ? "on" : "off");

    signal(SIGINT, on_sigint);

    clst_mon_cfg_t cfg = {
        .bdf          = bdf,
        .filter_addr  = filter_addr,
        .filter_size  = filter_size,
        .filter_noise = filter_noise,
        .beat_log     = fp,
    };
    clst_mon_t *m = clst_mon_start(&cfg);
    if (!m) { perror("clst_mon_start"); fclose(fp); return 1; }

    printf("Monitoring for %d seconds...\n", duration_sec);
    for (int i = 0; i < duration_sec * 10; i++) {
        if (g_stop) break;
        usleep(100 * 1000);
    }

    printf("\nTime up. Stopping capture and draining residual beats...\n");
    clst_mon_stop(m);
    fclose(fp);

    uint64_t total = clst_get_snoop_count_total();
    printf("\nSnoops to device (CXL.cache H2D Snp* observed at DCOH): %lu\n",
           (unsigned long)total);
    for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++) {
        printf("  %s : %lu\n",
               clst_channel_name(ch),
               (unsigned long)clst_get_snoop_count(ch));
    }
    printf("Done.\n");
    return 0;
}
