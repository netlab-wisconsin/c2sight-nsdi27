/**
 * File: src/experiments/hdm_coherence/hdm_owner_probe.c
 * Author: Peichen Guo
 * Description:
 *   OQ1 ownership probe (coh_matrix_report.md §7.1). After a host cacheable
 *   LOAD of an HDM line the DCOH holds Modified, the DCOH reports M->I and is
 *   left holding a resident Shared copy (proven by dcoh_probe, §4.4). Does that
 *   same load also leave the HOST with an exclusive / ownership-capable copy,
 *   or only a Shared copy?
 *
 *   A host cacheable load leaves the host line S or E, never M; reaching M
 *   needs a store. So we run a host cacheable STORE right after the load and
 *   watch the CLST stream for a host-sourced `IP S->I` beat:
 *
 *     - no S->I beat  => the store was a silent local E->M upgrade; the host
 *                        already owned the line exclusively (the resident DCOH
 *                        S is the host's own reflected copy). HYPOTHESIS
 *                        SUPPORTED.
 *     - one S->I beat => the store had to invalidate an independent device-side
 *                        S sharer; the host was left only Shared. HYPOTHESIS
 *                        REFUTED.
 *
 *   §4.4 already shows the DCOH ends S after the load, so naively a store-to-M
 *   should always invalidate it. To make a NULL result trustworthy the run
 *   carries three control arms; the main arm is only interpreted once they all
 *   behave. Each arm runs on its own line so the per-line CLST log is clean.
 *
 *     Arm M (HDM, main)    : WR_OWNED(P) -> load(P) -> STORE(P)
 *                            store delta = the answer (0 or 1)
 *     Arm P (HDM, +ctrl)   : RD_SHARED(P) -> STORE(P)
 *                            store delta MUST be 1 (device holds S, host never
 *                            owned it) -> proves the harness can see the beat
 *     Arm N (host, -ctrl)  : WR_OWNED(P) -> load(P) -> STORE(P), target_hdm=0
 *                            store delta MUST be 0 (host load drove the device
 *                            to I; no residual copy on host-attached memory)
 *     Arm C (HDM, premise) : WR_OWNED(P) -> load(P) -> RD_SHARED probe(P)
 *                            probe MUST be a HIT (resident S exists pre-store);
 *                            calibrated against a fresh baseline line (dcoh_probe)
 *     Arm B (HDM, baseline): WR_OWNED(P) -> load(P)   (load-only reference)
 *                            records just the load's M->I beat; the line is
 *                            flushed only AFTER the monitor stops, so the
 *                            residual-S S->I is excluded from the count
 *
 *   Run structure: single process, single pinned CPU (multi-socket sharer
 *   state is §7.3/OQ3, deferred). One CLST monitor per process and the filter
 *   is one PA window, so the run uses two sequential monitor sessions:
 *     Phase A -- filter the HDM buffer, run arms M/P/C
 *     Phase B -- filter a host-DRAM buffer, run arm N
 *
 *   Measurement: a counted beat is a host-sourced CLST beat inside the filter
 *   window (report §2.3). For each store, snapshot clst_mon_snoops() before,
 *   settle, snapshot after -> delta is the store-attributable count. Each arm
 *   gets its OWN .clst beat log (redirected via clst_mon_set_beat_log) so the
 *   per-arm transition identity is isolated for forensics.
 *
 *   Usage: sudo bin/hdm_owner_probe [BDF] [--ntest N]
 *                                   [--inter-op-delay-ms MS] [--log-dir DIR]
 *     BDF                  PF1 BDF (default 0000:bd:00.1)
 *     --ntest N            iterations, 1..16 (default 1); 4 HDM + 1 host line each
 *     --inter-op-delay-ms  delay between ops / post-store settle (default 100)
 *     --log-dir DIR        base log dir (default log/). The run writes to
 *                          DIR/hdm_owner_probe_<timestamp>/ : per-arm .clst
 *                          ({M,P,C,N}.clst), plus .test and .rpt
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
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"

#define TEST_NAME           "hdm_owner_probe"
#define DEFAULT_BDF         "0000:bd:00.1"
#define DEFAULT_LOG_DIR     "log"
#define BUF_SIZE            4096u                /* one page, 64 lines        */
#define DEFAULT_NTEST       1
#define DEFAULT_DELAY_MS    100                  /* 0.1 s between ops         */
#define HDM_LINES_PER_ITER  5                    /* M=1 P=1 C=2(probe+base) B=1 */
#define DEV_PATTERN         0xBBBBBBBBBBBBBBBBULL
#define HOST_STORE_PATTERN  0xCCCCCCCCCCCCCCCCULL
#define HIT_RATIO           0.5                  /* probe/base < this => HIT  */
#define HOST_NUMA_NODE      0                    /* bind host buf for stable PA */

/* Delays, derived from the single --inter-op-delay-ms knob. */
static useconds_t g_inter_op_us;   /* between non-measured ops              */
static useconds_t g_settle_us;     /* post-op, let CLST beats drain (2x)    */
static useconds_t g_trigger_us;    /* monitors up before any traffic (3x)   */

/* Best-effort: create directory @path (single level, ignore EEXIST). */
static int mkdir_one(const char *path)
{
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "[%s] mkdir(%s) failed: %s\n",
                TEST_NAME, path, strerror(errno));
        return -1;
    }
    return 0;
}

/* If running under sudo, hand @path back to the invoking user. */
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

/* Device WR_OWNED (RdOwnNoData) + follow-up RdCurr, leaving DCOH in M.
 * Mirrors dcoh_probe's dev_wr_owned exactly (the proven §4.4 fill), with
 * target_hdm parameterised so arm N can drive a host-attached PA. */
static int dev_wr_owned(tgen_handle_t *h, uint64_t pa, int target_hdm,
                        tgen_status_t *st)
{
    tgen_config_t cfg = {
        .address        = pa,
        .pattern        = DEV_PATTERN,
        .pattern_delta  = 0,
        .times          = 1,
        .stride         = 64,
        .cache_hint     = TGEN_HINT_WR_OWNED,
        .read_hint      = TGEN_HINT_RD_NC,
        .is_write       = 1,
        .do_followup_rd = 1,
        .skip_reset     = 0,
        .target_hdm     = target_hdm,
    };
    return tgen_run(h, &cfg, st);
}

/* Host clean start: neat pattern + flush back to memory => line Invalid in
 * every cache, data in HDM/DRAM. */
static void host_clean_line(void *va)
{
    memset(va, 0, COH_LINE_SIZE);
    _mm_clflush(va);
    _mm_mfence();
}

static void host_flush_line(void *va)
{
    _mm_clflush(va);
    _mm_mfence();
}

/* ---- arms ---------------------------------------------------------------- */

/* Arms M and N: clean -> device WR_OWNED -> host load -> host STORE.
 * Returns the host-sourced beat deltas of the load and the store via out
 * params. @target_hdm selects HDM (M) vs host-attached (N). */
static void run_wr_owned_load_store(tgen_handle_t *h, clst_mon_t *mon,
                                    void *va, uint64_t pa, int target_hdm,
                                    uint64_t *load_delta, uint64_t *store_delta)
{
    tgen_status_t    st;
    host_op_result_t r;

    host_clean_line(va);
    usleep(g_settle_us);

    dev_wr_owned(h, pa, target_hdm, &st);          /* CAFU I->M (not counted) */
    usleep(g_settle_us);

    uint64_t s0 = clst_mon_snoops(mon);
    host_load_cacheable((volatile uint64_t *)va, &r);   /* expect Host M->I  */
    usleep(g_settle_us);
    uint64_t s1 = clst_mon_snoops(mon);

    host_store_cacheable((volatile uint64_t *)va, HOST_STORE_PATTERN, &r);
    usleep(g_settle_us);
    uint64_t s2 = clst_mon_snoops(mon);

    *load_delta  = s1 - s0;
    *store_delta = s2 - s1;

    host_flush_line(va);
    usleep(g_inter_op_us);
}

/* Arm P (positive control): clean -> device RD_SHARED -> host STORE.
 * The device holds S and the host never owned the line, so the store MUST
 * drive S->I. Returns the store's host-sourced beat delta. */
static uint64_t run_rd_shared_store(tgen_handle_t *h, clst_mon_t *mon,
                                    void *va, uint64_t pa)
{
    tgen_status_t    st;
    host_op_result_t r;

    host_clean_line(va);
    usleep(g_settle_us);

    tgen_rd_shared(h, pa, /*target_hdm=*/1, &st);  /* CAFU I->S (not counted) */
    usleep(g_settle_us);

    uint64_t s0 = clst_mon_snoops(mon);
    host_store_cacheable((volatile uint64_t *)va, HOST_STORE_PATTERN, &r);
    usleep(g_settle_us);
    uint64_t s1 = clst_mon_snoops(mon);

    host_flush_line(va);
    usleep(g_inter_op_us);
    return s1 - s0;
}

/* Arm B (load-only baseline): clean -> device WR_OWNED -> host load.
 * Records the load's host-sourced beat delta (the M->I). Does NOT flush the
 * line -- arm-B lines are flushed only after the monitor is stopped, so the
 * residual-S cleanup S->I beat is excluded from the count. */
static uint64_t run_wr_owned_load_only(tgen_handle_t *h, clst_mon_t *mon,
                                       void *va, uint64_t pa)
{
    tgen_status_t    st;
    host_op_result_t r;

    host_clean_line(va);
    usleep(g_settle_us);

    dev_wr_owned(h, pa, /*target_hdm=*/1, &st);    /* CAFU I->M (not counted) */
    usleep(g_settle_us);

    uint64_t s0 = clst_mon_snoops(mon);
    host_load_cacheable((volatile uint64_t *)va, &r);   /* expect Host M->I  */
    usleep(g_settle_us);
    uint64_t s1 = clst_mon_snoops(mon);

    /* no flush here -- deferred until after clst_mon_stop */
    return s1 - s0;
}

/* Arm C (premise confirm): the dcoh_probe sequence on its own probe line P,
 * calibrated against a fresh baseline line B. Returns 1 on HIT (resident S
 * exists after the load), 0 on MISS, and fills the cycle counts. */
static int run_premise_probe(tgen_handle_t *h, void *va_p,
                             uint64_t pa_p, uint64_t pa_b,
                             uint32_t *probe_cyc, uint32_t *base_cyc)
{
    tgen_status_t    st;
    host_op_result_t r;

    host_clean_line(va_p);
    usleep(g_settle_us);

    dev_wr_owned(h, pa_p, /*target_hdm=*/1, &st);  /* DCOH -> M               */
    usleep(g_inter_op_us);

    host_load_cacheable((volatile uint64_t *)va_p, &r);  /* M->I, then silent S */
    usleep(g_inter_op_us);

    *probe_cyc = 0;
    tgen_run_read_timed(h, pa_p, TGEN_HINT_RD_SHARED, /*target_hdm=*/1,
                        &st, probe_cyc);           /* HIT (resident S) or MISS */
    usleep(g_settle_us);

    host_flush_line(va_p);
    usleep(g_inter_op_us);

    *base_cyc = 0;
    tgen_run_read_timed(h, pa_b, TGEN_HINT_RD_SHARED, /*target_hdm=*/1,
                        &st, base_cyc);            /* fresh line => MISS ref   */
    usleep(g_settle_us);

    double ratio = *base_cyc ? (double)*probe_cyc / (double)*base_cyc : 1.0;
    return (ratio < HIT_RATIO) ? 1 : 0;
}

/* ---- driver ------------------------------------------------------------- */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [BDF] [--ntest N] [--inter-op-delay-ms MS] [--log-dir DIR]\n"
        "  BDF                  PF1 BDF (default %s)\n"
        "  --ntest N            iterations, 1..%d (default %d); %d HDM + 1 host line each\n"
        "  --inter-op-delay-ms  delay between ops / post-store settle (default %d)\n"
        "  --log-dir DIR        base log dir (default %s); run dir = DIR/%s_<timestamp>/\n",
        prog, DEFAULT_BDF,
        (int)((BUF_SIZE / COH_LINE_SIZE) / HDM_LINES_PER_ITER), DEFAULT_NTEST,
        HDM_LINES_PER_ITER, DEFAULT_DELAY_MS, DEFAULT_LOG_DIR, TEST_NAME);
}

int main(int argc, char **argv)
{
    const char *bdf       = DEFAULT_BDF;
    const char *log_dir   = DEFAULT_LOG_DIR;
    int         ntest     = DEFAULT_NTEST;
    int         delay_ms  = DEFAULT_DELAY_MS;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ntest") && i + 1 < argc) {
            ntest = atoi(argv[++i]);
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

    const int max_ntest = (int)(BUF_SIZE / COH_LINE_SIZE) / HDM_LINES_PER_ITER;
    if (ntest < 1 || ntest > max_ntest) {
        fprintf(stderr, "[%s] --ntest must be 1..%d (%d HDM lines each, "
                "%u-line page)\n", TEST_NAME, max_ntest, HDM_LINES_PER_ITER,
                BUF_SIZE / COH_LINE_SIZE);
        return 2;
    }
    if (delay_ms < 0) {
        fprintf(stderr, "[%s] --inter-op-delay-ms must be >= 0\n", TEST_NAME);
        return 2;
    }
    g_inter_op_us = (useconds_t)delay_ms * 1000u;
    g_settle_us   = g_inter_op_us * 2u;
    g_trigger_us  = g_inter_op_us * 3u;

    /* Calibrate first: plat_cpu_ramp()'s exit test is host_tsc_to_ns(), which
     * returns 0 (== "already fast") while the timer is uncalibrated. */
    host_timer_calibrate();
    /* Ramp, not just pin. This thread holds the test line, so it ANSWERS the
     * device's RD_SHARED probe in arm C, and arm C's HIT/MISS verdict is a
     * ratio of FPGA-side cycle counts. A core parked at 0.8 GHz answers that
     * snoop at DRAM class and can flip a HIT into a MISS. */
    uint64_t floor_ticks = plat_cpu_pin_and_ramp(1);
    if (!floor_ticks) {
        fprintf(stderr, "[%s] warn: pin cpu1 failed\n", TEST_NAME);
    } else {
        uint64_t floor_ns = host_tsc_to_ns(floor_ticks);
        fprintf(stderr, "[%s] cpu1 bracket floor = %lu ns%s\n", TEST_NAME,
                (unsigned long)floor_ns,
                floor_ns <= PLAT_CPU_TURBO_FLOOR_NS
                    ? "" : "  WARNING: core downclocked, snoop responses are slow");
    }

    /* Run output dir: <log_dir>/<TEST_NAME>_<timestamp>/ */
    char     ts[32];
    time_t   now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tm_buf);

    char run_dir[512], test_path[640], rpt_path[640];
    char clst_m[640], clst_p[640], clst_c[640], clst_b[640], clst_n[640];
    snprintf(run_dir, sizeof(run_dir), "%s/%s_%s", log_dir, TEST_NAME, ts);
    if (mkdir_one(log_dir) != 0 || mkdir_one(run_dir) != 0)
        return 1;
    snprintf(test_path, sizeof(test_path), "%s/%s.test", run_dir, TEST_NAME);
    snprintf(rpt_path,  sizeof(rpt_path),  "%s/%s.rpt",  run_dir, TEST_NAME);
    /* Per-arm CLST beat logs so each arm's beats land in their own file. */
    snprintf(clst_m, sizeof(clst_m), "%s/%s.M.clst", run_dir, TEST_NAME);
    snprintf(clst_p, sizeof(clst_p), "%s/%s.P.clst", run_dir, TEST_NAME);
    snprintf(clst_c, sizeof(clst_c), "%s/%s.C.clst", run_dir, TEST_NAME);
    snprintf(clst_b, sizeof(clst_b), "%s/%s.B.clst", run_dir, TEST_NAME);
    snprintf(clst_n, sizeof(clst_n), "%s/%s.N.clst", run_dir, TEST_NAME);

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

    FILE *fp_m = fopen(clst_m, "w");     /* per-arm CLST beat logs            */
    FILE *fp_p = fopen(clst_p, "w");
    FILE *fp_c = fopen(clst_c, "w");
    FILE *fp_b = fopen(clst_b, "w");
    FILE *fp_n = fopen(clst_n, "w");
    FILE *tfp  = fopen(test_path, "w");
    if (!fp_m || !fp_p || !fp_c || !fp_b || !fp_n || !tfp) {
        fprintf(stderr, "[%s] warn: cannot open log(s) in %s: %s\n",
                TEST_NAME, run_dir, strerror(errno));
    }
    if (tfp) {
        fprintf(tfp, "# %s  bdf=%s hdm_node=%d ntest=%d delay_ms=%d\n",
                TEST_NAME, bdf, hdm_node, ntest, delay_ms);
        fprintf(tfp, "# Arm M (HDM main)    : WR_OWNED -> load -> STORE ; "
                "store_delta = the answer (0 or 1)\n");
        fprintf(tfp, "# Arm P (HDM +ctrl)   : RD_SHARED -> STORE ; "
                "store_delta MUST be 1\n");
        fprintf(tfp, "# Arm N (host -ctrl)  : WR_OWNED -> load -> STORE ; "
                "store_delta MUST be 0\n");
        fprintf(tfp, "# Arm C (HDM premise) : WR_OWNED -> load -> RD_SHARED probe ; "
                "MUST be HIT\n");
        fprintf(tfp, "# Arm B (HDM baseline): WR_OWNED -> load (load-only) ; "
                "line flushed after monitor stop (S->I not counted)\n");
        fprintf(tfp, "# iter arm line load_delta store_delta "
                "[C: probe_cyc base_cyc ratio verdict]\n");
    }

    /* accumulators */
    int m_zero = 0, m_one = 0, m_other = 0;
    int p_pass = 0;     /* store_delta == 1 */
    int n_pass = 0;     /* store_delta == 0 */
    int c_hit  = 0;
    int b_one  = 0;     /* load_delta == 1 (sanity) */

    /* ===== Phase A: HDM buffer, arms M / P / C ===== */
    coh_buf_t *hbuf = coh_alloc(COH_ORIGIN_HDM, hdm_node, BUF_SIZE,
                                /*numa_node=*/-1, &h);
    if (!hbuf) {
        fprintf(stderr, "[%s] coh_alloc(HDM) failed\n", TEST_NAME);
        goto fail_close;
    }
    uint64_t hpa = (uint64_t)coh_buf_phys(hbuf);
    char    *hva = (char *)coh_buf_virt(hbuf);
    printf("[%s] HDM buf pa=0x%016lx va=%p node=%d  run_dir=%s\n",
           TEST_NAME, (unsigned long)hpa, (void *)hva,
           coh_buf_hdm_node(hbuf), run_dir);

    clst_mon_cfg_t mcfg_a = {
        .bdf = bdf, .filter_addr = hpa, .filter_size = BUF_SIZE,
        .filter_noise = 1, .beat_log = fp_m,   /* redirected per-arm below   */
    };
    clst_mon_t *mon_a = clst_mon_start(&mcfg_a);
    if (!mon_a) {
        fprintf(stderr, "[%s] clst_mon_start (Phase A) failed\n", TEST_NAME);
        coh_free(hbuf);
        goto fail_close;
    }
    usleep(g_trigger_us);

    for (int t = 0; t < ntest; t++) {
        int base = t * HDM_LINES_PER_ITER;     /* M=+0 P=+1 C.probe=+2 C.base=+3 */
        uint64_t pa_m  = hpa + (uint64_t)(base + 0) * COH_LINE_SIZE;
        uint64_t pa_p  = hpa + (uint64_t)(base + 1) * COH_LINE_SIZE;
        uint64_t pa_cp = hpa + (uint64_t)(base + 2) * COH_LINE_SIZE;
        uint64_t pa_cb = hpa + (uint64_t)(base + 3) * COH_LINE_SIZE;
        uint64_t pa_b  = hpa + (uint64_t)(base + 4) * COH_LINE_SIZE;
        void *va_m  = hva + (size_t)(base + 0) * COH_LINE_SIZE;
        void *va_p  = hva + (size_t)(base + 1) * COH_LINE_SIZE;
        void *va_cp = hva + (size_t)(base + 2) * COH_LINE_SIZE;
        void *va_b  = hva + (size_t)(base + 4) * COH_LINE_SIZE;

        /* Arm M */
        clst_mon_set_beat_log(mon_a, fp_m);    /* flush prev arm, log M here */
        uint64_t m_load = 0, m_store = 0;
        run_wr_owned_load_store(&h, mon_a, va_m, pa_m, /*target_hdm=*/1,
                                &m_load, &m_store);
        if (m_store == 0)      m_zero++;
        else if (m_store == 1) m_one++;
        else                   m_other++;

        /* Arm P */
        clst_mon_set_beat_log(mon_a, fp_p);    /* flush M, log P here        */
        uint64_t p_store = run_rd_shared_store(&h, mon_a, va_p, pa_p);
        if (p_store == 1) p_pass++;

        /* Arm C */
        clst_mon_set_beat_log(mon_a, fp_c);    /* flush P, log C here        */
        uint32_t pcyc = 0, bcyc = 0;
        int hit = run_premise_probe(&h, va_cp, pa_cp, pa_cb, &pcyc, &bcyc);
        if (hit) c_hit++;
        double cratio = bcyc ? (double)pcyc / (double)bcyc : 1.0;

        /* Arm B (load-only baseline; flush deferred past monitor stop) */
        clst_mon_set_beat_log(mon_a, fp_b);    /* flush C, log B here        */
        uint64_t b_load = run_wr_owned_load_only(&h, mon_a, va_b, pa_b);
        if (b_load == 1) b_one++;

        printf("[%s] iter %d  M(l%d): load=%lu store=%lu | P(l%d): store=%lu | "
               "C(l%d/%d): probe=%u base=%u ratio=%.2f %s | B(l%d): load=%lu\n",
               TEST_NAME, t, base + 0, (unsigned long)m_load,
               (unsigned long)m_store, base + 1, (unsigned long)p_store,
               base + 2, base + 3, pcyc, bcyc, cratio, hit ? "HIT" : "MISS",
               base + 4, (unsigned long)b_load);
        if (tfp) {
            fprintf(tfp, "%d M %d %lu %lu\n", t, base + 0,
                    (unsigned long)m_load, (unsigned long)m_store);
            fprintf(tfp, "%d P %d - %lu\n", t, base + 1, (unsigned long)p_store);
            fprintf(tfp, "%d C %d - - %u %u %.3f %s\n", t, base + 2,
                    pcyc, bcyc, cratio, hit ? "HIT" : "MISS");
            fprintf(tfp, "%d B %d %lu -\n", t, base + 4, (unsigned long)b_load);
        }
    }

    clst_mon_stop(mon_a);      /* flushes Phase A beats (incl. last arm B)    */
    /* Arm B cleanup: flush the load-only lines AFTER the monitor is stopped,
     * so the residual-S S->I invalidations are NOT counted. */
    for (int t = 0; t < ntest; t++)
        host_flush_line(hva + (size_t)(t * HDM_LINES_PER_ITER + 4)
                        * COH_LINE_SIZE);
    coh_free(hbuf);

    /* ===== Phase B: host-DRAM buffer, arm N ===== */
    coh_buf_t *nbuf = coh_alloc(COH_ORIGIN_HOST, /*hdm_node=*/-1, BUF_SIZE,
                                /*numa_node=*/HOST_NUMA_NODE, /*h=*/NULL);
    if (!nbuf) {
        fprintf(stderr, "[%s] coh_alloc(HOST) failed\n", TEST_NAME);
        goto fail_after_a;
    }
    uint64_t npa = (uint64_t)coh_buf_phys(nbuf);
    char    *nva = (char *)coh_buf_virt(nbuf);
    printf("[%s] host buf pa=0x%016lx va=%p node=%d\n",
           TEST_NAME, (unsigned long)npa, (void *)nva, HOST_NUMA_NODE);

    clst_mon_cfg_t mcfg_b = {
        .bdf = bdf, .filter_addr = npa, .filter_size = BUF_SIZE,
        .filter_noise = 1, .beat_log = fp_n,   /* arm N is the only arm here */
    };
    clst_mon_t *mon_b = clst_mon_start(&mcfg_b);
    if (!mon_b) {
        fprintf(stderr, "[%s] clst_mon_start (Phase B) failed\n", TEST_NAME);
        coh_free(nbuf);
        goto fail_after_a;
    }
    usleep(g_trigger_us);

    for (int t = 0; t < ntest; t++) {
        uint64_t pa_n = npa + (uint64_t)t * COH_LINE_SIZE;
        void    *va_n = nva + (size_t)t * COH_LINE_SIZE;

        uint64_t n_load = 0, n_store = 0;
        run_wr_owned_load_store(&h, mon_b, va_n, pa_n, /*target_hdm=*/0,
                                &n_load, &n_store);
        if (n_store == 0) n_pass++;

        printf("[%s] iter %d  N(host l%d): load=%lu store=%lu\n",
               TEST_NAME, t, t, (unsigned long)n_load, (unsigned long)n_store);
        if (tfp)
            fprintf(tfp, "%d N %d %lu %lu\n", t, t,
                    (unsigned long)n_load, (unsigned long)n_store);
    }

    clst_mon_stop(mon_b);      /* flushes Phase B beats to cfp                */
    coh_free(nbuf);

    /* ===== Verdict ===== */
    int p_ok = (p_pass == ntest);
    int n_ok = (n_pass == ntest);
    int c_ok = (c_hit  == ntest);
    int gate = p_ok && n_ok && c_ok;

    const char *verdict;
    if (!gate) {
        verdict = "CONTROL GATE FAILED -- main arm uninterpretable";
    } else if (m_zero == ntest) {
        verdict = "SUPPORTED: host load grants an EXCLUSIVE/ownership copy "
                  "(store was a silent local upgrade)";
    } else if (m_one == ntest) {
        verdict = "REFUTED: host load leaves host SHARED "
                  "(store invalidated the resident device S)";
    } else {
        verdict = "INCONCLUSIVE: main-arm store delta not uniform across iters";
    }

    FILE *rfp = fopen(rpt_path, "w");
    for (int pass = 0; pass < 2; pass++) {
        FILE *o = pass ? rfp : stdout;       /* write report to file + stdout */
        if (!o)
            continue;
        fprintf(o, "\n========== %s SUMMARY (ntest=%d) ==========\n",
                TEST_NAME, ntest);
        fprintf(o, "Arm P (positive control): store==1 in %d/%d iters  [%s]\n",
                p_pass, ntest, p_ok ? "OK" : "FAIL: harness may be blind");
        fprintf(o, "Arm N (negative control): store==0 in %d/%d iters  [%s]\n",
                n_pass, ntest, n_ok ? "OK" : "FAIL: unexpected host-mem snoop");
        fprintf(o, "Arm C (premise confirm) : HIT     in %d/%d iters  [%s]\n",
                c_hit, ntest, c_ok ? "OK" : "FAIL: no resident S; M is moot");
        fprintf(o, "Arm B (load-only base)  : load==1 in %d/%d iters  [%s]\n",
                b_one, ntest, (b_one == ntest) ? "OK" : "note: load delta != 1");
        fprintf(o, "Arm M (main)            : store==0 x%d  store==1 x%d  other x%d\n",
                m_zero, m_one, m_other);
        fprintf(o, "VERDICT: %s\n", verdict);
        fprintf(o, "CLST beats: %s/  (per-arm %s.{M,P,C,N}.clst)\n",
                run_dir, TEST_NAME);
        fprintf(o, "Per-arm   : %s\n", test_path);
    }
    if (tfp)
        fprintf(tfp, "# VERDICT: %s\n", verdict);
    if (rfp) { fclose(rfp); chown_to_sudo_user(rpt_path); }

    if (fp_m) { fclose(fp_m); chown_to_sudo_user(clst_m); }
    if (fp_p) { fclose(fp_p); chown_to_sudo_user(clst_p); }
    if (fp_c) { fclose(fp_c); chown_to_sudo_user(clst_c); }
    if (fp_b) { fclose(fp_b); chown_to_sudo_user(clst_b); }
    if (fp_n) { fclose(fp_n); chown_to_sudo_user(clst_n); }
    if (tfp)  { fclose(tfp);  chown_to_sudo_user(test_path); }
    chown_to_sudo_user(run_dir);
    tgen_close(&h);
    return gate ? 0 : 3;

fail_after_a:
    if (fp_m) { fclose(fp_m); chown_to_sudo_user(clst_m); }
    if (fp_p) { fclose(fp_p); chown_to_sudo_user(clst_p); }
    if (fp_c) { fclose(fp_c); chown_to_sudo_user(clst_c); }
    if (fp_b) { fclose(fp_b); chown_to_sudo_user(clst_b); }
    if (fp_n) { fclose(fp_n); chown_to_sudo_user(clst_n); }
    if (tfp)  { fclose(tfp);  chown_to_sudo_user(test_path); }
    tgen_close(&h);
    return 1;

fail_close:
    if (fp_m) fclose(fp_m);
    if (fp_p) fclose(fp_p);
    if (fp_c) fclose(fp_c);
    if (fp_b) fclose(fp_b);
    if (fp_n) fclose(fp_n);
    if (tfp)  fclose(tfp);
    tgen_close(&h);
    return 1;
}
