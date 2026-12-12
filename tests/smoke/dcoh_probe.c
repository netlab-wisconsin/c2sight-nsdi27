/**
 * File: tests/smoke/dcoh_probe.c
 * Author: Peichen Guo
 * Description:
 *   Behavioral probe: after a host load of an HDM line the device cached
 *   Modified (the RAW.B.*.WR_OWNED.hdm sequence), is the device-side
 *   "Shared" state that the later CLFLUSH invalidates (the `S->I, host->E`
 *   CLST beat) a REAL line resident in the DCOH HDM device-cache, or just a
 *   Meta0-State / directory entry?
 *
 *   Each test is fully self-contained on its OWN pair of lines, with its
 *   OWN baseline reference, so the CLST log reads as a clean per-test block.
 *   For test t (probe line P = 2t, baseline line B = 2t+1):
 *
 *     1. memset(P) + CLFLUSH(P)         -- neat start: P is Invalid in all
 *                                          caches, data in HDM.
 *     2. device WR_OWNED(P)             -- DCOH device-cache -> M.
 *     3. host load(P)                   -- CLST shows device M->I; the op
 *                                          under test (does it leave S?).
 *     4. device RD_SHARED probe(P)      -- HIT (resident S) or MISS. timed.
 *     5. host CLFLUSH(P)                -- invalidate before next test.
 *     6. device RD_SHARED baseline(B)   -- fresh line => guaranteed MISS,
 *                                          this test's miss reference. timed.
 *
 *   Read the verdict two ways (IP UG p.17 "Cacheable Shared": hit = no
 *   state change/no beat/fast; miss = RdShared D2H + fill I->S/slow):
 *     (1) CLST: a CAFU `I->S` beat on the PROBE line P (step 4) => MISS;
 *         absent => HIT. (The baseline line B always shows an I->S.)
 *     (2) Timing: probe ~ baseline  => MISS;  probe << baseline => HIT.
 *         Both times are FPGA-side PLD cycle counts, not host TSC.
 *
 *   PASS CRITERION (exit code, not eyeball) — MECHANICAL ONLY:
 *     every device task in every test (the WR_OWNED, the probe RD_SHARED
 *     and the baseline RD_SHARED) returns TGEN_STATUS_SUCCESS, and every
 *     baseline cycle count is non-zero. Those return values used to be
 *     discarded, so a task that errored or timed out produced probe_cyc = 0
 *     and base_cyc = 0, the ratio fell back to 1.0, and the test happily
 *     printed "MISS" — a wedged device was indistinguishable from a real
 *     experimental result.
 *
 *     The HIT/MISS verdict is NOT a pass criterion. It is the OPEN QUESTION
 *     this probe was written to answer (is the device-side Shared state a
 *     resident line or just a Meta0/directory entry?), and no expected
 *     answer is on record. Read it from the SUMMARY; the exit code only
 *     tells you whether the run was mechanically sound enough to believe.
 *
 *   Usage: sudo bin/dcoh_probe [BDF] [--ntest N] [--clst-log P] [--test-log P]
 *     BDF           PF1 BDF (default 0000:bd:00.1)
 *     --ntest N     number of tests in the loop, 1..32 (default 4).
 *                   Each test consumes 2 lines (probe + baseline).
 *     --clst-log P  CLST beat log path   (default log/dcoh_probe.clst)
 *     --test-log P  per-test result log  (default log/dcoh_probe.test)
 */

#include <errno.h>
#include <immintrin.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "device/avmm.h"
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "platform/plat_ops.h"
#include "device/traffic_generator.h"

#define DEFAULT_BDF      "0000:bd:00.1"
#define DEFAULT_CLST_LOG "log/dcoh_probe.clst"
#define DEFAULT_TEST_LOG "log/dcoh_probe.test"
#define BUF_SIZE         4096u                    /* one page, 64 lines     */
#define DEFAULT_NTEST    4
#define INTER_OP_US      100000                   /* 0.1s between ops       */
#define SETTLE_US        200000                   /* let CLST beats drain   */
#define TRIGGER_US       300000                   /* monitors up first      */
#define DEV_PATTERN      0xBBBBBBBBBBBBBBBBULL
#define HIT_RATIO        0.5                       /* probe/base < this => HIT */

/* One-line failure note on stderr, naming expected vs seen. */
static int g_fails = 0;
#define FAILF(...)                                   \
    do {                                             \
        fprintf(stderr, "FAIL: " __VA_ARGS__);       \
        fputc('\n', stderr);                         \
        g_fails++;                                   \
    } while (0)

static int verdict(void)
{
    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}

static int pin_cpu(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set);
}

/* Best-effort: create the directory component of @path (one level). */
static void ensure_parent_dir(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp)
        return;
    *slash = '\0';
    mkdir(tmp, 0755);                 /* ignore EEXIST / errors */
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
        fprintf(stderr, "[dcoh_probe] warn: chown(%s) failed: %s\n",
                path, strerror(errno));
}

/* Device WR_OWNED (RdOwnNoData) + follow-up RdCurr, leaving DCOH in M.
 * Mirrors coh_test's do_device_op for a write dev_var. */
static int dev_wr_owned(tgen_handle_t *h, uint64_t pa, tgen_status_t *st)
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
        .target_hdm     = 1,
    };
    return tgen_run(h, &cfg, st);
}

/* Host clean start: write a neat pattern to the line and flush it back to
 * memory, leaving the line Invalid in every cache. */
static void host_clean_line(void *va)
{
    memset(va, 0, COH_LINE_SIZE);
    _mm_clflush(va);
    _mm_mfence();
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [BDF] [--ntest N] [--clst-log P] [--test-log P]\n"
        "  BDF           PF1 BDF (default %s)\n"
        "  --ntest N     number of tests, 1..32 (default %d); 2 lines each\n"
        "  --clst-log P  CLST beat log  (default %s)\n"
        "  --test-log P  per-test log   (default %s)\n",
        prog, DEFAULT_BDF, DEFAULT_NTEST, DEFAULT_CLST_LOG, DEFAULT_TEST_LOG);
}

int main(int argc, char **argv)
{
    const char *bdf      = DEFAULT_BDF;
    const char *clst_log = DEFAULT_CLST_LOG;
    const char *test_log = DEFAULT_TEST_LOG;
    int ntest = DEFAULT_NTEST;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ntest") && i + 1 < argc) {
            ntest = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--clst-log") && i + 1 < argc) {
            clst_log = argv[++i];
        } else if (!strcmp(argv[i], "--test-log") && i + 1 < argc) {
            test_log = argv[++i];
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] != '-') {
            bdf = argv[i];
        } else {
            fprintf(stderr, "[dcoh_probe] unknown arg: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    const int max_ntest = (int)(BUF_SIZE / COH_LINE_SIZE) / 2;   /* 32 */
    if (ntest < 1 || ntest > max_ntest) {
        fprintf(stderr, "[dcoh_probe] --ntest must be 1..%d (2 lines each, "
                "%u-line page)\n", max_ntest, BUF_SIZE / COH_LINE_SIZE);
        return 2;
    }

    if (pin_cpu(1) != 0)
        fprintf(stderr, "[dcoh_probe] warn: pin cpu1 failed: %s\n",
                strerror(errno));

    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "[dcoh_probe] tgen_open(%s) failed\n", bdf);
        FAILF("tgen_open(%s) expected 0, got failure — BAR2 did not map "
              "(sudo setpci -s %s COMMAND=0x006)", bdf, bdf);
        return verdict();
    }
    if (tgen_check_ready(&h) != 0)
        FAILF("TGEN_DEVICE_READY expected the FSM idle before the run, got a "
              "busy or wedged generator — check no other process owns the "
              "traffic generator");

    int hdm_node = -1;
    if (hdm_discover(&hdm_node) != 0) {
        fprintf(stderr, "[dcoh_probe] hdm_discover failed\n");
        FAILF("hdm_discover() expected to find the CPU-less HDM node, got no "
              "candidate");
        tgen_close(&h);
        return verdict();
    }

    /* coh_alloc flushes any stale DCOH device-cache state for this PFN. */
    coh_buf_t *buf = coh_alloc(COH_ORIGIN_HDM, hdm_node, BUF_SIZE,
                               /*numa_node=*/-1, &h);
    if (!buf) {
        fprintf(stderr, "[dcoh_probe] coh_alloc(HDM) failed\n");
        FAILF("coh_alloc(HDM origin, node %d, %u B) expected a buffer, got "
              "NULL — run as root", hdm_node, BUF_SIZE);
        tgen_close(&h);
        return verdict();
    }
    uint64_t pa_base = (uint64_t)coh_buf_phys(buf);
    char    *va_base = (char *)coh_buf_virt(buf);
    printf("[dcoh_probe] HDM buf pa=0x%016lx va=%p node=%d  ntest=%d\n",
           (unsigned long)pa_base, (void *)va_base, coh_buf_hdm_node(buf),
           ntest);

    ensure_parent_dir(clst_log);
    ensure_parent_dir(test_log);
    FILE *cfp = fopen(clst_log, "w");
    if (!cfp)
        fprintf(stderr, "[dcoh_probe] warn: cannot open clst log %s: %s\n",
                clst_log, strerror(errno));
    FILE *tfp = fopen(test_log, "w");
    if (!tfp)
        fprintf(stderr, "[dcoh_probe] warn: cannot open test log %s: %s\n",
                test_log, strerror(errno));

    if (tfp) {
        fprintf(tfp, "# dcoh_probe per-test results  bdf=%s node=%d "
                "pa_base=0x%016lx ntest=%d\n", bdf, coh_buf_hdm_node(buf),
                (unsigned long)pa_base, ntest);
        fprintf(tfp, "# seq: memset+clflush(P) -> WR_OWNED(P) -> host load(P) "
                "-> RD_SHARED probe(P) -> clflush(P) -> RD_SHARED baseline(B)\n");
        fprintf(tfp, "# probe~baseline => MISS (device was I); "
                "probe<<baseline => HIT (device held S). cyc = FPGA PLD cycles\n");
        fprintf(tfp, "# test probe_line probe_cyc probe_ns base_line base_cyc "
                "base_ns ratio verdict\n");
    }

    clst_mon_cfg_t mcfg = {
        .bdf          = bdf,
        .filter_addr  = pa_base,
        .filter_size  = BUF_SIZE,
        .filter_noise = 1,
        .beat_log     = cfp,
    };
    clst_mon_t *mon = clst_mon_start(&mcfg);
    if (!mon) {
        fprintf(stderr, "[dcoh_probe] clst_mon_start failed\n");
        FAILF("clst_mon_start() expected a monitor handle, got NULL — only "
              "ONE CLST monitor may exist per process, and only one process "
              "may own the device");
        if (cfp) fclose(cfp);
        if (tfp) fclose(tfp);
        coh_free(buf);
        tgen_close(&h);
        return verdict();
    }
    usleep(TRIGGER_US);

    tgen_status_t st;
    int n_hit = 0, n_miss = 0;

    for (int t = 0; t < ntest; t++) {
        int      pl = 2 * t, bl = 2 * t + 1;          /* probe / base lines */
        uint64_t pa_p = pa_base + (uint64_t)pl * COH_LINE_SIZE;
        uint64_t pa_b = pa_base + (uint64_t)bl * COH_LINE_SIZE;
        void    *va_p = va_base + (size_t)pl * COH_LINE_SIZE;

        /* 1. neat start */
        host_clean_line(va_p);
        usleep(SETTLE_US);

        /* 2. device WR_OWNED -> M */
        st = TGEN_STATUS_INVALID;
        if (dev_wr_owned(&h, pa_p, &st) != 0 || st != TGEN_STATUS_SUCCESS)
            FAILF("test %d step 2: device WR_OWNED on line %d expected "
                  "TGEN_STATUS_SUCCESS, got %s", t, pl, tgen_status_str(st));
        usleep(INTER_OP_US);

        /* 3. host load -> device M->I (the op under test) */
        host_op_result_t r;
        host_load_cacheable((volatile uint64_t *)va_p, &r);
        usleep(INTER_OP_US);

        /* 4. probe: device RD_SHARED on P -> HIT or MISS */
        uint32_t probe_cyc = 0;
        st = TGEN_STATUS_INVALID;
        if (tgen_run_read_timed(&h, pa_p, TGEN_HINT_RD_SHARED, 1,
                                &st, &probe_cyc) != 0 ||
            st != TGEN_STATUS_SUCCESS)
            FAILF("test %d step 4: probe RD_SHARED on line %d expected "
                  "TGEN_STATUS_SUCCESS, got %s", t, pl, tgen_status_str(st));
        usleep(SETTLE_US);

        /* 5. host CLFLUSH(P) -> invalidate */
        _mm_clflush(va_p);
        _mm_mfence();
        usleep(INTER_OP_US);

        /* 6. baseline: device RD_SHARED on fresh next line B -> MISS ref */
        uint32_t base_cyc = 0;
        st = TGEN_STATUS_INVALID;
        if (tgen_run_read_timed(&h, pa_b, TGEN_HINT_RD_SHARED, 1,
                                &st, &base_cyc) != 0 ||
            st != TGEN_STATUS_SUCCESS)
            FAILF("test %d step 6: baseline RD_SHARED on line %d expected "
                  "TGEN_STATUS_SUCCESS, got %s", t, bl, tgen_status_str(st));
        /* A zero baseline makes the ratio meaningless: the fallback below
         * would report ratio 1.0, i.e. a confident "MISS" from no data. */
        if (base_cyc == 0)
            FAILF("test %d step 6: baseline RD_SHARED on line %d expected a "
                  "non-zero FPGA cycle count, got 0 — the HIT/MISS ratio for "
                  "this test is not interpretable", t, bl);
        usleep(SETTLE_US);

        double ratio = base_cyc ? (double)probe_cyc / (double)base_cyc : 1.0;
        const char *verdict = (ratio < HIT_RATIO) ? "HIT" : "MISS";
        if (ratio < HIT_RATIO) n_hit++; else n_miss++;

        printf("[dcoh_probe] test %d: probe(line %d)=%u cyc (%lu ns)  "
               "baseline(line %d)=%u cyc (%lu ns)  ratio=%.2f -> %s\n",
               t, pl, probe_cyc, (unsigned long)tgen_cycles_to_ns(probe_cyc),
               bl, base_cyc, (unsigned long)tgen_cycles_to_ns(base_cyc),
               ratio, verdict);
        if (tfp)
            fprintf(tfp, "%d %d %u %lu %d %u %lu %.3f %s\n",
                    t, pl, probe_cyc, (unsigned long)tgen_cycles_to_ns(probe_cyc),
                    bl, base_cyc, (unsigned long)tgen_cycles_to_ns(base_cyc),
                    ratio, verdict);
    }

    usleep(SETTLE_US);
    clst_mon_stop(mon);
    if (cfp) { fclose(cfp); chown_to_sudo_user(clst_log); }
    if (tfp) {
        fprintf(tfp, "# summary: HIT=%d MISS=%d of %d\n", n_hit, n_miss, ntest);
        fclose(tfp);
        chown_to_sudo_user(test_log);
    }
    coh_free(buf);
    tgen_close(&h);

    printf("\n========== SUMMARY ==========\n");
    printf("HIT=%d  MISS=%d  of %d tests\n", n_hit, n_miss, ntest);
    printf("HIT  => the host load left a resident Shared line in the DCOH "
           "HDM device-cache (the flush's S->I invalidates a real line).\n");
    printf("MISS => device was Invalid after the host load (the flush's S->I "
           "is directory/Meta0, not a resident data line).\n");
    printf("CLST log:  %s   (per probe line P: a CAFU 'I->S' beat => MISS)\n",
           clst_log);
    printf("Test log:  %s\n", test_log);
    /* Mechanical verdict only. HIT vs MISS above is the finding, not the
     * criterion — see the header comment. */
    return verdict();
}
