/**
 * File: src/experiments/hdm_coherence/hdm_owner_store_timing.c
 * Author: Peichen Guo
 * Description:
 *   OQ1 store-latency probe (companion to hdm_owner_probe / report §7.1).
 *   Independent, timing-based corroboration of "does a host cacheable load of
 *   an HDM line the DCOH held Modified leave the host with an EXCLUSIVE copy?"
 *
 *   A store that must invalidate a device-side Shared copy pays a SnpInv
 *   round-trip to the DCOH over the link (~hundreds of ns - us); a store that
 *   is a local L1 upgrade (no remote sharer) is single-digit ns. So we time
 *   the host store and compare it against a slow anchor and a fast anchor.
 *
 *   Each case ends with the SAME timed region: STORE(P) -> mfence -> load(P),
 *   timed end-to-end. The trailing same-line load cannot retire until the
 *   store is globally visible, so the measured delta captures the store's
 *   coherence completion (the load itself is an L1 hit on the just-written M
 *   line, near-free).
 *
 *     TEST  (HDM) : WR_OWNED(P) -> load(P) -> [STORE -> fence -> load]
 *                   the unknown: did the load leave the host owning the line?
 *     BL1 slow (HDM): RD_SHARED(P) -> load(P) -> [STORE -> fence -> load]
 *                   device holds S, host co-shares S -> the store MUST SnpInv
 *                   the device -> SLOW anchor.
 *     BL3 fast (HDM): (clean, device I) load(P) -> [STORE -> fence -> load]
 *                   no remote sharer to invalidate -> FAST anchor, same memory
 *                   as TEST (apples-to-apples).
 *     BL2 floor (host DRAM): load(P) -> [STORE -> fence -> load]
 *                   pure host, no CXL at all -> absolute floor (context only).
 *
 *   Verdict: gate on the anchors being separated (BL1 >= SEP_RATIO x BL3);
 *   only then classify TEST by where it falls between the fast (BL3) and slow
 *   (BL1) anchors. TEST near FAST => the load granted exclusive ownership
 *   (store paid no cross-link invalidation); TEST near SLOW => host left
 *   Shared. This does NOT read the raw SnpType; it infers the store's
 *   coherence cost. Runs each case many times, discards warmup, and reports
 *   mean / median / min.
 *
 *   Usage: sudo bin/hdm_owner_store_timing [BDF] [--iters N] [--warmup W]
 *                                    [--inter-op-delay-ms MS] [--log-dir DIR]
 *     BDF                  PF1 BDF (default 0000:bd:00.1)
 *     --iters N            measured iterations (default 16)
 *     --warmup W           leading iterations discarded (default 2)
 *     --inter-op-delay-ms  delay between ops (default 100)
 *     --log-dir DIR        base log dir (default log/); run dir =
 *                          DIR/hdm_owner_store_timing_<timestamp>/ : .test .rpt
 */

#include <errno.h>
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "device/avmm.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"

#define TEST_NAME           "hdm_owner_store_timing"
#define DEFAULT_BDF         "0000:bd:00.1"
#define DEFAULT_LOG_DIR     "log"
#define BUF_SIZE            4096u
#define DEFAULT_ITERS       16
#define DEFAULT_WARMUP      2
#define DEFAULT_DELAY_MS    100
#define DEV_PATTERN         0xBBBBBBBBBBBBBBBBULL
#define HOST_STORE_PATTERN  0xCCCCCCCCCCCCCCCCULL
#define HOST_NUMA_NODE      0
#define SEP_RATIO           2.0       /* slow/fast must exceed this to classify */

/* Line layout: HDM buffer holds TEST/BL1/BL3; host buffer holds BL2. */
#define LINE_TEST   0
#define LINE_BL1    1
#define LINE_BL3    2
#define LINE_BL2    0

typedef enum { CASE_TEST, CASE_BL1_SLOW, CASE_BL3_FASTHDM, CASE_BL2_FLOOR }
        case_t;

static useconds_t g_inter_op_us;
static useconds_t g_settle_us;
static volatile uint64_t g_sink;      /* keep the trailing load from DCE       */

static int mkdir_one(const char *path)
{
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "[%s] mkdir(%s) failed: %s\n",
                TEST_NAME, path, strerror(errno));
        return -1;
    }
    return 0;
}

static void chown_to_sudo_user(const char *path)
{
    const char *u = getenv("SUDO_UID");
    const char *g = getenv("SUDO_GID");
    if (!u || !g)
        return;
    if (chown(path, (uid_t)strtoul(u, NULL, 10),
                    (gid_t)strtoul(g, NULL, 10)) != 0)
        fprintf(stderr, "[%s] warn: chown(%s) failed: %s\n",
                TEST_NAME, path, strerror(errno));
}

/* Device WR_OWNED (RdOwnNoData) + follow-up RdCurr, leaving DCOH in M. */
static int dev_wr_owned(tgen_handle_t *h, uint64_t pa, int target_hdm,
                        tgen_status_t *st)
{
    tgen_config_t cfg = {
        .address = pa, .pattern = DEV_PATTERN, .pattern_delta = 0,
        .times = 1, .stride = 64, .cache_hint = TGEN_HINT_WR_OWNED,
        .read_hint = TGEN_HINT_RD_NC, .is_write = 1, .do_followup_rd = 1,
        .skip_reset = 0, .target_hdm = target_hdm,
    };
    return tgen_run(h, &cfg, st);
}

static void host_clean_line(void *va)
{
    memset(va, 0, COH_LINE_SIZE);
    _mm_clflush(va);
    _mm_mfence();
}

/* The timed region: STORE -> mfence -> load, end-to-end in TSC ticks. */
static uint64_t time_store_fence_load(volatile uint64_t *p, uint64_t val)
{
    uint64_t start = host_tsc_begin();
    *p = val;
    _mm_mfence();
    g_sink = *p;                 /* same line: serializes on store visibility */
    return host_tsc_end(start);
}

/* Run one case once and return the timed store->fence->load in TSC ticks.
 * Reuses one line per case; cleaned each call (clflush of an HDM line is a
 * CXL.mem MemInv that also drops the device copy, so reuse is safe). */
static uint64_t run_timed_case(tgen_handle_t *h, case_t c, void *va,
                               uint64_t pa, int target_hdm)
{
    tgen_status_t    st;
    host_op_result_t r;

    host_clean_line(va);
    usleep(g_settle_us);

    if (c == CASE_TEST)
        dev_wr_owned(h, pa, target_hdm, &st);          /* DCOH -> M           */
    else if (c == CASE_BL1_SLOW)
        tgen_rd_shared(h, pa, target_hdm, &st);        /* DCOH -> S           */
    if (c == CASE_TEST || c == CASE_BL1_SLOW)
        usleep(g_inter_op_us);

    host_load_cacheable((volatile uint64_t *)va, &r);  /* untimed load        */

    uint64_t ticks = time_store_fence_load((volatile uint64_t *)va,
                                           HOST_STORE_PATTERN);

    _mm_clflush(va);                                   /* reset for next reuse */
    _mm_mfence();
    usleep(g_inter_op_us);
    return ticks;
}

/* ---- stats -------------------------------------------------------------- */

typedef struct { double mean_ns, median_ns, min_ns; } stat_t;

/* plat_stats reproduces the previous numbers exactly: its p50 is the
 * nearest-rank quantile, which for this call site is the same element the old
 * `sorted[n/2]` picked, and min is still the smallest sample. The one real
 * change is that the caller's tick array is no longer permuted — plat_dist_u64
 * sorts an internal copy. */
static stat_t compute_stat(const uint64_t *ticks, int n)
{
    stat_t s = { 0.0, 0.0, 0.0 };
    if (n <= 0)
        return s;
    double tpns = host_timer_tsc_per_ns();
    if (tpns <= 0.0)
        tpns = 1.0;

    plat_dist_t d;
    plat_dist_u64(ticks, (size_t)n, &d);
    if (d.n == 0)                 /* allocation failure inside plat_stats */
        return s;
    s.mean_ns   = d.mean / tpns;
    s.median_ns = d.p50  / tpns;
    s.min_ns    = d.min  / tpns;
    return s;
}

/* ---- driver ------------------------------------------------------------- */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [BDF] [--iters N] [--warmup W] [--inter-op-delay-ms MS] "
        "[--log-dir DIR]\n"
        "  BDF                  PF1 BDF (default %s)\n"
        "  --iters N            measured iterations (default %d)\n"
        "  --warmup W           leading iterations discarded (default %d)\n"
        "  --inter-op-delay-ms  delay between ops (default %d)\n"
        "  --log-dir DIR        base log dir (default %s); run dir = DIR/%s_<timestamp>/\n",
        prog, DEFAULT_BDF, DEFAULT_ITERS, DEFAULT_WARMUP, DEFAULT_DELAY_MS,
        DEFAULT_LOG_DIR, TEST_NAME);
}

int main(int argc, char **argv)
{
    const char *bdf     = DEFAULT_BDF;
    const char *log_dir = DEFAULT_LOG_DIR;
    int iters    = DEFAULT_ITERS;
    int warmup   = DEFAULT_WARMUP;
    int delay_ms = DEFAULT_DELAY_MS;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
            iters = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--warmup") && i + 1 < argc) {
            warmup = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--inter-op-delay-ms") && i + 1 < argc) {
            delay_ms = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--log-dir") && i + 1 < argc) {
            log_dir = argv[++i];
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] != '-') {
            bdf = argv[i];
        } else {
            fprintf(stderr, "[%s] unknown arg: %s\n", TEST_NAME, argv[i]);
            usage(argv[0]);
            return 2;
        }
    }
    if (iters < 1 || warmup < 0 || delay_ms < 0) {
        fprintf(stderr, "[%s] need --iters >= 1, --warmup >= 0, "
                "--inter-op-delay-ms >= 0\n", TEST_NAME);
        return 2;
    }
    g_inter_op_us = (useconds_t)delay_ms * 1000u;
    g_settle_us   = g_inter_op_us * 2u;
    int total = warmup + iters;

    /* Calibrate BEFORE the ramp: plat_cpu_ramp() uses host_tsc_to_ns() as its
     * exit test, and an uncalibrated timer makes that test true immediately. */
    host_timer_calibrate();
    /* This thread IS the timed thread, so it must be pinned AND ramped: the
     * rdtscp bracket is a fixed ~89 core cycles, which reads 22 ns at turbo
     * but 44 ns at base and 113 ns at 0.8 GHz. The old pin-only path could
     * publish a downclock as a coherence cost. */
    uint64_t floor_ticks = plat_cpu_pin_and_ramp(1);
    if (!floor_ticks) {
        fprintf(stderr, "[%s] warn: pin cpu1 failed\n", TEST_NAME);
    } else {
        uint64_t floor_ns = host_tsc_to_ns(floor_ticks);
        fprintf(stderr, "[%s] cpu1 bracket floor = %lu ns%s\n", TEST_NAME,
                (unsigned long)floor_ns,
                floor_ns <= PLAT_CPU_TURBO_FLOOR_NS
                    ? "" : "  WARNING: core downclocked, distrust these medians");
    }

    char     ts[32];
    time_t   now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tm_buf);

    char run_dir[512], test_path[640], rpt_path[640];
    snprintf(run_dir, sizeof(run_dir), "%s/%s_%s", log_dir, TEST_NAME, ts);
    if (mkdir_one(log_dir) != 0 || mkdir_one(run_dir) != 0)
        return 1;
    snprintf(test_path, sizeof(test_path), "%s/%s.test", run_dir, TEST_NAME);
    snprintf(rpt_path,  sizeof(rpt_path),  "%s/%s.rpt",  run_dir, TEST_NAME);

    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "[%s] tgen_open(%s) failed\n", TEST_NAME, bdf);
        return 1;
    }
    (void)tgen_check_ready(&h);

    int hdm_node = -1;
    if (hdm_discover(&hdm_node) != 0) {
        fprintf(stderr, "[%s] hdm_discover failed\n", TEST_NAME);
        tgen_close(&h);
        return 1;
    }

    coh_buf_t *hbuf = coh_alloc(COH_ORIGIN_HDM, hdm_node, BUF_SIZE, -1, &h);
    coh_buf_t *nbuf = coh_alloc(COH_ORIGIN_HOST, -1, BUF_SIZE, HOST_NUMA_NODE,
                                NULL);
    if (!hbuf || !nbuf) {
        fprintf(stderr, "[%s] coh_alloc failed (hdm=%p host=%p)\n",
                TEST_NAME, (void *)hbuf, (void *)nbuf);
        if (hbuf) coh_free(hbuf);
        if (nbuf) coh_free(nbuf);
        tgen_close(&h);
        return 1;
    }
    uint64_t hpa = (uint64_t)coh_buf_phys(hbuf);
    char    *hva = (char *)coh_buf_virt(hbuf);
    uint64_t npa = (uint64_t)coh_buf_phys(nbuf);
    char    *nva = (char *)coh_buf_virt(nbuf);

    uint64_t pa_test = hpa + (uint64_t)LINE_TEST * COH_LINE_SIZE;
    uint64_t pa_bl1  = hpa + (uint64_t)LINE_BL1  * COH_LINE_SIZE;
    uint64_t pa_bl3  = hpa + (uint64_t)LINE_BL3  * COH_LINE_SIZE;
    uint64_t pa_bl2  = npa + (uint64_t)LINE_BL2  * COH_LINE_SIZE;
    void *va_test = hva + (size_t)LINE_TEST * COH_LINE_SIZE;
    void *va_bl1  = hva + (size_t)LINE_BL1  * COH_LINE_SIZE;
    void *va_bl3  = hva + (size_t)LINE_BL3  * COH_LINE_SIZE;
    void *va_bl2  = nva + (size_t)LINE_BL2  * COH_LINE_SIZE;

    printf("[%s] hdm pa=0x%016lx host pa=0x%016lx  iters=%d warmup=%d\n",
           TEST_NAME, (unsigned long)hpa, (unsigned long)npa, iters, warmup);

    uint64_t *t_test = malloc((size_t)iters * sizeof(uint64_t));
    uint64_t *t_bl1  = malloc((size_t)iters * sizeof(uint64_t));
    uint64_t *t_bl3  = malloc((size_t)iters * sizeof(uint64_t));
    uint64_t *t_bl2  = malloc((size_t)iters * sizeof(uint64_t));
    FILE *tfp = fopen(test_path, "w");
    if (!t_test || !t_bl1 || !t_bl3 || !t_bl2) {
        fprintf(stderr, "[%s] malloc failed\n", TEST_NAME);
        if (tfp) fclose(tfp);
        goto cleanup;
    }
    if (tfp) {
        fprintf(tfp, "# %s bdf=%s hdm_node=%d iters=%d warmup=%d delay_ms=%d\n",
                TEST_NAME, bdf, hdm_node, iters, warmup, delay_ms);
        fprintf(tfp, "# timed region = STORE -> mfence -> load (TSC ns)\n");
        fprintf(tfp, "# iter test_ns bl1slow_ns bl3fast_ns bl2floor_ns\n");
    }

    double tpns = host_timer_tsc_per_ns();
    if (tpns <= 0.0) tpns = 1.0;

    for (int i = 0; i < total; i++) {
        uint64_t a = run_timed_case(&h, CASE_TEST,      va_test, pa_test, 1);
        uint64_t b = run_timed_case(&h, CASE_BL1_SLOW,  va_bl1,  pa_bl1,  1);
        uint64_t c = run_timed_case(&h, CASE_BL3_FASTHDM, va_bl3, pa_bl3, 1);
        uint64_t d = run_timed_case(&h, CASE_BL2_FLOOR, va_bl2,  pa_bl2,  0);

        int warm = (i < warmup);
        int idx  = i - warmup;
        if (!warm) {
            t_test[idx] = a; t_bl1[idx] = b; t_bl3[idx] = c; t_bl2[idx] = d;
        }
        printf("[%s] iter %2d%s  test=%.0f  bl1slow=%.0f  bl3fast=%.0f  "
               "bl2floor=%.0f ns\n", TEST_NAME, i, warm ? " (warmup)" : "",
               a / tpns, b / tpns, c / tpns, d / tpns);
        if (tfp && !warm)
            fprintf(tfp, "%d %.0f %.0f %.0f %.0f\n", idx,
                    a / tpns, b / tpns, c / tpns, d / tpns);
    }

    stat_t s_test = compute_stat(t_test, iters);
    stat_t s_bl1  = compute_stat(t_bl1,  iters);
    stat_t s_bl3  = compute_stat(t_bl3,  iters);
    stat_t s_bl2  = compute_stat(t_bl2,  iters);

    /* Classify by median (robust). Gate: anchors must be separated. */
    double fast = s_bl3.median_ns, slow = s_bl1.median_ns, tst = s_test.median_ns;
    int separated = (fast > 0.0) && (slow >= fast * SEP_RATIO);
    double pos = (slow > fast) ? (tst - fast) / (slow - fast) : -1.0;

    const char *verdict;
    if (!separated)
        verdict = "INCONCLUSIVE: fast/slow anchors not separated "
                  "(>= 2x required); platform can't resolve this by timing";
    else if (pos < 0.5)
        verdict = "TEST near FAST anchor => host load likely got EXCLUSIVE "
                  "ownership (store paid no cross-link invalidation)";
    else
        verdict = "TEST near SLOW anchor => host load likely left host SHARED "
                  "(store paid the device SnpInv)";

    FILE *rfp = fopen(rpt_path, "w");
    for (int pass = 0; pass < 2; pass++) {
        FILE *o = pass ? rfp : stdout;
        if (!o)
            continue;
        fprintf(o, "\n========== %s SUMMARY (iters=%d, warmup=%d) ==========\n",
                TEST_NAME, iters, warmup);
        fprintf(o, "                       mean      median     min  (ns)\n");
        fprintf(o, "TEST   HDM WR_OWNED  %9.0f %9.0f %9.0f\n",
                s_test.mean_ns, s_test.median_ns, s_test.min_ns);
        fprintf(o, "BL1    HDM RD_SHARED %9.0f %9.0f %9.0f  (slow anchor)\n",
                s_bl1.mean_ns, s_bl1.median_ns, s_bl1.min_ns);
        fprintf(o, "BL3    HDM clean     %9.0f %9.0f %9.0f  (fast anchor)\n",
                s_bl3.mean_ns, s_bl3.median_ns, s_bl3.min_ns);
        fprintf(o, "BL2    host DRAM     %9.0f %9.0f %9.0f  (floor)\n",
                s_bl2.mean_ns, s_bl2.median_ns, s_bl2.min_ns);
        if (separated)
            fprintf(o, "TEST position fast..slow = %.2f  (0=fast/owned, "
                    "1=slow/shared)\n", pos);
        fprintf(o, "anchor separation slow/fast = %.2fx  [%s]\n",
                fast > 0.0 ? slow / fast : 0.0,
                separated ? "OK" : "TOO CLOSE");
        fprintf(o, "VERDICT: %s\n", verdict);
        fprintf(o, "Per-iter: %s\n", test_path);
    }
    if (rfp) { fclose(rfp); chown_to_sudo_user(rpt_path); }
    if (tfp) { fclose(tfp); chown_to_sudo_user(test_path); }
    chown_to_sudo_user(run_dir);

cleanup:
    free(t_test); free(t_bl1); free(t_bl3); free(t_bl2);
    coh_free(hbuf);
    coh_free(nbuf);
    tgen_close(&h);
    return 0;
}
