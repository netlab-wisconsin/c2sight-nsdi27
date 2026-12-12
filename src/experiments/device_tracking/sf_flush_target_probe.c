/**
 * File: src/experiments/device_tracking/sf_flush_target_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   T6b — is the CLFLUSH-driven back-invalidation *targeted* or *broadcast*?
 *   (doc/opened_issues/s_r_insights.md §5.)
 *
 *   T6 showed: flush of a device-held S line -> 1 H2D S->I beat at the
 *   device; flush of an unheld line -> 0. The open objection: a host with
 *   no device tracking must broadcast SnpInv to *every* possible holder on
 *   every CLFLUSH. T6b separates "targeted" from "broadcast" by varying WHO
 *   holds the copy while keeping the flush instruction identical:
 *
 *     case   holders before the flush          targeted model predicts
 *     -----  --------------------------------  -------------------------------
 *     none   nobody                            h2d=0, no core snoops
 *     dev    device (S, via RD_SHARED)         h2d=1, NO core-snoop counters
 *     s0     one S0 core (load)                h2d=0, S0-side core snoop
 *     s1     one S1 core (load)                h2d=0, cross/core snoop, no dev
 *     s0s1   one S0 core + one S1 core         h2d=0, both core snoops
 *     s0dev  S0 core + device (Sd construct)   h2d=1 AND S0-side core snoop
 *
 *   A broadcast model predicts the same snoop fan-out in EVERY case
 *   (h2d=1 even in none/s0/s1/s0s1). The host-holder cases double as the
 *   positive control that the core-snoop counters actually fire when a
 *   core really holds the line.
 *
 *   Instruments:
 *     - CLST h2d count filtered to the test page (device-side snoops).
 *     - Per-socket CHA PMON sums of SNOOPS_SENT.ALL / SNOOP_RESP (0x5C) /
 *       SNOOP_RESP_LOCAL (0x5D) / DIR_LOOKUP, read with the cha_hash_probe
 *       freeze-shutter: counters stay FROZEN except inside a tiny window
 *       around the CLFLUSH+MFENCE, so setup/seeding traffic contributes
 *       nothing. Shutter IPI noise is identical across cases (same
 *       instruction stream) and cancels in the case-vs-case comparison.
 *
 *   Usage:
 *     sudo bin/sf_flush_target_probe [BDF] [--ntest N] [--node 0]
 *          [--flush-cpu 40] [--ctl-cpu 1] [--holder-s0 2] [--holder-s1 34]
 *          [--clst-log P] [--csv P]
 *   Defaults answer the question as posed: S0-homed line, S1 issues the
 *   flush (cpu 40), holders on cpu 2 (S0) / cpu 34 (S1).
 */

#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "device/avmm.h"
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "util.h"

#define DEFAULT_BDF "0000:bd:00.1"
#define PAGE_SIZE   4096u
#define LINE_SIZE   64u
#define SETTLE_US   200000
#define TRIGGER_US  300000
#define HIT_RATIO   0.6
#define MAX_SOCKETS 2
#define NUM_SLOTS   4

/* Event table, carried over VERBATIM — these encodings are reverse-engineered
 * and several contradict the vendor manual. In particular
 * SNOOP_RESP 0x5C/0x5D are read with the full 0xFF umask here: the correct
 * narrow mask is 0x3C, not the 0x1C that every run before 2026-07-24 used, and
 * 0xFF sidesteps that trap by taking every response bin. */
static const plat_cha_evt_t EVTS[NUM_SLOTS] = {
    { "snp_sent", CHA_EV_SNOOPS_SENT,      SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "resp_xs",  CHA_EV_SNOOP_RESP,       0xFF, 0 },  /* cross-socket resp  */
    { "resp_loc", CHA_EV_SNOOP_RESP_LOCAL, 0xFF, 0 },  /* on-die core resp   */
    { "dir_lkp",  CHA_EV_DIR_LOOKUP,       0x01, 0 },
};

enum { HOLD_NONE = 0, HOLD_DEV, HOLD_S0, HOLD_S1, HOLD_S0S1, HOLD_S0DEV,
       NUM_CASES };
static const char *CASE_NAME[NUM_CASES] =
    { "none", "dev", "s0", "s1", "s0s1", "s0dev" };

/* The one CHA PMON handle (plat_pmon_cha). It replaces the g_fd / g_cha_active
 * / program_socket_chas / snap / delta_set block this file used to carry, and
 * with it comes the 48-bit mask + negative clamp in plat_cha_delta(): CHA
 * read-back on this part carries garbage above bit 47, and the raw subtraction
 * that used to live here could turn one glitched read into a ~10^16 figure. */
static plat_cha_t *g_cha = NULL;

/* Socket-summed deltas between two snapshots. */
static void sock_delta(int64_t out[MAX_SOCKETS][NUM_SLOTS],
                       const plat_cha_snap_t *a, const plat_cha_snap_t *b)
{
    plat_cha_delta_t d;
    plat_cha_delta(a, b, &d);
    for (int k = 0; k < MAX_SOCKETS; k++)
        for (int e = 0; e < NUM_SLOTS; e++)
            out[k][e] = plat_cha_sum(&d, k, e);
}

/* Median over n <= 64 NON-NEGATIVE int64 values, via the repo's one percentile
 * definition (plat_stats, nearest rank). Every caller feeds it either a TSC-
 * derived nanosecond count or a plat_cha_delta figure, both clamped >= 0.
 * NOTE for anyone comparing against pre-refactor output: for EVEN n this now
 * reports v[n/2] instead of the old midpoint of v[n/2-1] and v[n/2]. See
 * README, "Known blind spots". */
static double med64(const int64_t *v, int n)
{
    uint64_t tmp[64];
    plat_dist_t d;

    if (!v || n <= 0) return 0.0;
    if (n > (int)(sizeof(tmp) / sizeof(tmp[0])))
        n = (int)(sizeof(tmp) / sizeof(tmp[0]));
    for (int i = 0; i < n; i++)
        tmp[i] = (uint64_t)(v[i] < 0 ? 0 : v[i]);
    plat_dist_u64(tmp, (size_t)n, &d);
    return d.p50;
}

static void ensure_parent_dir(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) return;
    *slash = '\0';
    mkdir(tmp, 0755);
}

int main(int argc, char **argv)
{
    const char *bdf = DEFAULT_BDF;
    const char *clst_log = "log/sf_flush_target_probe.clst";
    const char *csv_path = NULL;
    const char *cases_arg = NULL;
    int ntest = 6, node = 0, nlines = 32;
    int flush_cpu = 40, ctl_cpu = 1, holder_s0 = 2, holder_s1 = 34;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--ntest")     && i+1 < argc) ntest = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lines")     && i+1 < argc) nlines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node")      && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--flush-cpu") && i+1 < argc) flush_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ctl-cpu")   && i+1 < argc) ctl_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--holder-s0") && i+1 < argc) holder_s0 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--holder-s1") && i+1 < argc) holder_s1 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--clst-log")  && i+1 < argc) clst_log = argv[++i];
        else if (!strcmp(argv[i], "--csv")       && i+1 < argc) csv_path = argv[++i];
        else if (!strcmp(argv[i], "--cases")     && i+1 < argc) cases_arg = argv[++i];
        else if (argv[i][0] != '-') bdf = argv[i];
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 2; }
    }
    int case_on[NUM_CASES];
    for (int c = 0; c < NUM_CASES; c++) case_on[c] = (cases_arg == NULL);
    if (cases_arg) {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "%s", cases_arg);
        for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
            int hit = 0;
            for (int c = 0; c < NUM_CASES; c++)
                if (!strcmp(tok, CASE_NAME[c])) { case_on[c] = 1; hit = 1; }
            if (!hit) { fprintf(stderr, "unknown case: %s\n", tok); return 2; }
        }
    }
    if (ntest < 1 || ntest > 64) { fprintf(stderr, "--ntest 1..64\n"); return 2; }
    if (nlines < 1 || nlines > 64) { fprintf(stderr, "--lines 1..64\n"); return 2; }

    /* Control thread: MMIO, CLST bookkeeping, PMON snapshots. Never timed,
     * never a holder -> pin without a ramp. The flush core and the two holder
     * cores are pinned AND ramped per case, below. */
    if (plat_cpu_pin(ctl_cpu) != 0)
        fprintf(stderr, "[warn] pin ctl cpu %d failed\n", ctl_cpu);
    host_timer_calibrate();
    const double tpns = host_timer_tsc_per_ns();

    if (check_pcie_command(bdf) != 0) return 1;
    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) { fprintf(stderr, "tgen_open failed\n"); return 1; }

    /* One MSR fd per package (plat_cha_open picks the first cpu of each, which
     * is what the hand-rolled block used too), counters programmed + frozen. */
    g_cha = plat_cha_open(MAX_SOCKETS);
    if (!g_cha) {
        fprintf(stderr, "plat_cha_open failed (sudo? modprobe msr?)\n");
        return 1;
    }
    if (plat_cha_program(g_cha, EVTS, NUM_SLOTS) < 0) {
        fprintf(stderr, "plat_cha_program failed\n");
        return 1;
    }
    for (int s = 0; s < MAX_SOCKETS; s++)
        printf("[pmon] socket %d: %d CHAs programmed (frozen)\n",
               s, plat_cha_nactive(g_cha, s));

    coh_buf_t *buf = coh_alloc(COH_ORIGIN_HOST, -1, PAGE_SIZE, node, &h);
    if (!buf) { fprintf(stderr, "coh_alloc failed\n"); return 1; }
    uint64_t pa_base = (uint64_t)coh_buf_phys(buf);
    char    *va_base = (char *)coh_buf_virt(buf);

    printf("[t6b] bdf=%s node=%d ntest=%d flush_cpu=%d holders=(%d,%d) "
           "test_pa=0x%016lx\n",
           bdf, node, ntest, flush_cpu, holder_s0, holder_s1, pa_base);

    ensure_parent_dir(clst_log);
    FILE *cfp = fopen(clst_log, "w");
    FILE *csv = NULL;
    if (csv_path) { ensure_parent_dir(csv_path); csv = fopen(csv_path, "w"); }
    if (csv) {
        fprintf(csv, "case,round,h2d,dev_inval,flush_ns_med");
        for (int k = 0; k < MAX_SOCKETS; k++)
            for (int e = 0; e < NUM_SLOTS; e++)
                fprintf(csv, ",s%d_%s", k, EVTS[e].name);
        fprintf(csv, "\n");
    }

    clst_mon_cfg_t mcfg = {
        .bdf = bdf, .filter_addr = pa_base, .filter_size = PAGE_SIZE,
        .filter_noise = 1, .beat_log = cfp,
    };
    clst_mon_t *mon = clst_mon_start(&mcfg);
    if (!mon) { fprintf(stderr, "clst_mon_start failed\n"); return 1; }
    usleep(TRIGGER_US);

    tgen_status_t st;
    /* per-(case,round) tallies; per-round deltas kept for median stats */
    uint64_t h2d_all[NUM_CASES][64];
    int64_t  fl_all[NUM_CASES][64];
    double   pm_sum[NUM_CASES][MAX_SOCKETS][NUM_SLOTS];
    int64_t  pm_all[NUM_CASES][64][MAX_SOCKETS][NUM_SLOTS];
    memset(pm_sum, 0, sizeof(pm_sum));

    /* BATCH design: per (round, case) seed `nlines` lines with the case's
     * holder set, then flush ALL of them inside ONE shutter window. The
     * per-line snoop signal is amplified x nlines while the window's
     * IPI/common-mode floor stays constant. Lines are reused across cases
     * (a flushed line is Invalid everywhere = the clean slate). Case order
     * is interleaved per round so drift hits all cases equally. */
    for (int t = 0; t < ntest; t++) {
        for (int c = 0; c < NUM_CASES; c++) {
            if (!case_on[c]) continue;
            int dev_holds = (c == HOLD_DEV || c == HOLD_S0DEV);
            uint32_t seed_cyc_last = 0;

            /* 1. clean slate: all lines Invalid everywhere */
            for (int l = 0; l < nlines; l++) {
                volatile uint64_t *va_x =
                    (volatile uint64_t *)(va_base + (size_t)l * LINE_SIZE);
                (void)*va_x;
                _mm_clflush((void *)va_x);
            }
            _mm_mfence();
            usleep(SETTLE_US);

            /* 2. seed holders per case (one migration per holder socket,
             *    loading all lines while pinned there) */
            /* Holder cores are pinned AND RAMPED. A holder is exactly the
             * thread plat_cpu.h trap (a) is about: an 800 MHz holder answers
             * the flush's snoop at DRAM class, which inflates flush_ns and
             * shifts the resp_loc/resp_xs contrast that this whole experiment
             * reads. The ramp sits in the seeding phase, before the shutter
             * window, so it adds nothing to the counted region. */
            if (c == HOLD_S0 || c == HOLD_S0S1 || c == HOLD_S0DEV) {
                if (plat_cpu_pin_and_ramp(holder_s0) == 0)
                    fprintf(stderr, "[warn] pin holder cpu %d failed\n", holder_s0);
                for (int l = 0; l < nlines; l++)
                    (void)*(volatile uint64_t *)(va_base + (size_t)l * LINE_SIZE);
                _mm_mfence();
                plat_cpu_pin(ctl_cpu);
            }
            if (c == HOLD_S1 || c == HOLD_S0S1) {
                if (plat_cpu_pin_and_ramp(holder_s1) == 0)
                    fprintf(stderr, "[warn] pin holder cpu %d failed\n", holder_s1);
                for (int l = 0; l < nlines; l++)
                    (void)*(volatile uint64_t *)(va_base + (size_t)l * LINE_SIZE);
                _mm_mfence();
                plat_cpu_pin(ctl_cpu);
            }
            if (dev_holds) {
                /* host-load-first + RdShared = the Sd construction for s0dev */
                for (int l = 0; l < nlines; l++) {
                    tgen_run_read_timed(&h, pa_base + (uint64_t)l * LINE_SIZE,
                                        TGEN_HINT_RD_SHARED, 0, &st,
                                        &seed_cyc_last);
                    if (st != TGEN_STATUS_SUCCESS) {
                        fprintf(stderr, "[%s %d] seed RD_SHARED failed: %s\n",
                                CASE_NAME[c], t, tgen_status_str(st));
                        goto out;
                    }
                }
            }
            usleep(SETTLE_US);

            /* 3. the flush burst, shuttered + per-line TSC timing:
             *    identical instruction stream in every case; only the
             *    holder set differs. Each flush is fenced and timed — a
             *    flush that must snoop a holder pays that holder's round
             *    trip before MFENCE retires (CXL link ~+300+ ns; an on-die
             *    core probe is far cheaper). warmup ramps the core so the
             *    TSC bracket floor is comparable across cases (cf.
             *    cxl_cache_protocol_latency.md section 10). */
            uint64_t clst_before = clst_mon_snoops(mon);
            plat_cha_snap_t s_before, s_after;
            int64_t flush_ns[64];
            uint64_t floor_ticks = plat_cpu_pin_and_ramp(flush_cpu);
            if (floor_ticks == 0)
                fprintf(stderr, "[warn] pin flush cpu %d failed\n", flush_cpu);
            else if (host_tsc_to_ns(floor_ticks) > PLAT_CPU_TURBO_FLOOR_NS)
                fprintf(stderr, "[warn] %s %d: flush cpu %d bracket floor "
                        "%lu ns > %llu ns — distrust flush_ns\n",
                        CASE_NAME[c], t, flush_cpu,
                        (unsigned long)host_tsc_to_ns(floor_ticks),
                        (unsigned long long)PLAT_CPU_TURBO_FLOOR_NS);
            plat_cha_snap(g_cha, &s_before);   /* counters frozen */
            plat_cha_shutter(g_cha, 0);        /* open */
            for (int l = 0; l < nlines; l++) {
                uint64_t t0 = host_tsc_begin();
                _mm_clflush((void *)(va_base + (size_t)l * LINE_SIZE));
                _mm_mfence();
                flush_ns[l] = (int64_t)((double)host_tsc_end(t0) / tpns);
            }
            plat_cha_shutter(g_cha, 1);        /* closed */
            plat_cha_snap(g_cha, &s_after);
            plat_cpu_pin(ctl_cpu);
            usleep(SETTLE_US);
            uint64_t h2d = clst_mon_snoops(mon) - clst_before;
            double fl_med = med64(flush_ns, nlines);

            int64_t d[MAX_SOCKETS][NUM_SLOTS];
            sock_delta(d, &s_before, &s_after);

            /* 4. device residency probe (device cases only): re-read all
             *    lines, count how many come back as misses (invalidated) */
            int n_inval = -1;
            if (dev_holds) {
                n_inval = 0;
                for (int l = 0; l < nlines; l++) {
                    uint32_t probe_cyc = 0;
                    tgen_run_read_timed(&h, pa_base + (uint64_t)l * LINE_SIZE,
                                        TGEN_HINT_RD_SHARED, 0, &st, &probe_cyc);
                    double ratio = seed_cyc_last
                                 ? (double)probe_cyc / (double)seed_cyc_last : 1.0;
                    if (ratio > HIT_RATIO) n_inval++;
                }
                /* drain the probes' own device copies so the next case
                 * starts from Invalid (the clean pass also covers this) */
                usleep(SETTLE_US);
            }

            h2d_all[c][t] = h2d;
            fl_all[c][t] = (int64_t)fl_med;
            for (int k = 0; k < MAX_SOCKETS; k++)
                for (int e = 0; e < NUM_SLOTS; e++) {
                    pm_sum[c][k][e] += (double)d[k][e];
                    pm_all[c][t][k][e] = d[k][e];
                }

            char devnote[32] = "";
            if (dev_holds)
                snprintf(devnote, sizeof(devnote), "  dev_inval=%d/%d",
                         n_inval, nlines);
            printf("[%-5s %2d] h2d=%2lu/%d  flush=%4.0fns  "
                   "s0(snp=%ld xs=%ld loc=%ld dir=%ld)  "
                   "s1(snp=%ld xs=%ld loc=%ld dir=%ld)%s\n",
                   CASE_NAME[c], t, (unsigned long)h2d, nlines, fl_med,
                   d[0][0], d[0][1], d[0][2], d[0][3],
                   d[1][0], d[1][1], d[1][2], d[1][3], devnote);
            if (csv) {
                fprintf(csv, "%s,%d,%lu,%d,%.0f", CASE_NAME[c], t,
                        (unsigned long)h2d, n_inval, fl_med);
                for (int k = 0; k < MAX_SOCKETS; k++)
                    for (int e = 0; e < NUM_SLOTS; e++)
                        fprintf(csv, ",%ld", d[k][e]);
                fprintf(csv, "\n");
            }
        }
    }

out:
    usleep(SETTLE_US);
    clst_mon_stop(mon);
    if (cfp) fclose(cfp);
    if (csv) fclose(csv);
    coh_free(buf);
    tgen_close(&h);

    printf("\n=== SUMMARY: median [mean] over %d rounds, %d-line flush bursts ===\n"
           "case    h2d/burst flush_ns |  S0: snp  xs   loc   dir  |  S1: snp  xs   loc   dir\n",
           ntest, nlines);
    for (int c = 0; c < NUM_CASES; c++) {
        if (!case_on[c]) continue;
        double h2d_mean = 0;
        for (int t = 0; t < ntest; t++) h2d_mean += (double)h2d_all[c][t];
        h2d_mean /= (double)ntest;
        int64_t fl[64];
        for (int t = 0; t < ntest; t++) fl[t] = fl_all[c][t];
        printf("%-6s  %7.1f   %6.0f  |", CASE_NAME[c], h2d_mean,
               med64(fl, ntest));
        for (int k = 0; k < MAX_SOCKETS; k++) {
            for (int e = 0; e < NUM_SLOTS; e++) {
                int64_t v[64];
                for (int t = 0; t < ntest; t++) v[t] = pm_all[c][t][k][e];
                printf(" %4.1f[%4.1f]", med64(v, ntest),
                       pm_sum[c][k][e] / (double)ntest);
            }
            printf("  |");
        }
        printf("\n");
    }
    printf("\nReading: targeted model = h2d ~= nlines only in dev/s0dev, ~0"
           "\nelsewhere; core-snoop counters (resp_loc/resp_xs/snp) rise by"
           "\n~nlines only in the host-holder cases (the positive control that"
           "\ncore snoops are visible). Broadcast model = the same fan-out in"
           "\nevery case. The shutter common-mode floor is identical across"
           "\ncases and cancels in the contrast.\n");

    /* plat_cha_close() reopens the shutter before closing the fds — leaving
     * MSR 0x2ff0 bit 0 set would zero every uncore counter on this box for
     * every later tool. */
    plat_cha_close(g_cha);
    return 0;
}
