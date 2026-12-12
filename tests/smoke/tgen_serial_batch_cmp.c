/**
 * File: tests/smoke/tgen_serial_batch_cmp.c
 * Author: Peichen Guo (verification harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Verifies the new "serialized batch" traffic-generator mode
 *   (TGEN_MODE_SERIALIZE, commit "FPGA adapt to serialized batch run").
 *
 *   The cacheline_state_latency device cells currently time ONE op per
 *   FPGA task (TIMES=1), paying a full host MMIO round-trip (program /
 *   launch / poll-done / read-cycles / ACK) per cache line. That is the
 *   "very slow" path. The new TGEN_MODE_SERIALIZE lets the FPGA run a
 *   whole batch (TIMES=N) one-outstanding-at-a-time, so per-op latency is
 *   still isolated but the host pays a SINGLE round-trip for N ops.
 *
 *   This probe answers two questions, per read hint:
 *     1. CORRECTNESS — does serialized-batch per-op latency
 *        (cycles_batch / N) match the single-task-per-op latency?
 *        (Also confirms cycles_batch ~= N * cycles_single, i.e. the
 *         engine truly serializes and does not pipeline.)
 *     2. EFFICIENCY — host wall-clock for the batch vs the N single tasks.
 *
 *   For contrast it also runs a default-mode (parallel) batch, which
 *   pipelines and therefore does NOT yield per-op latency — this is why
 *   SERIALIZE is needed to batch without distorting the measurement.
 *
 *   PASS CRITERION (exit code, not eyeball):
 *     1. TGEN_MODE_REG is implemented: write 0x3, read back 0x3. This is a
 *        bit-exact register readback, not a measurement, and it is the one
 *        thing here that fails hard on an old bitstream (the version tag
 *        alone does not prove the mode register exists).
 *     2. Every single-task, serial-batch and parallel-batch run in every
 *        hint's comparison completed with TGEN_STATUS_SUCCESS.
 *
 *     NO THRESHOLD on `agree`, on `serial cyc(N)/(N*cyc(1))`, or on the
 *     wall-clock speedup. Those are the numbers the probe was written to
 *     produce, and no tolerance for them has ever been measured, so any
 *     band here would be invented. Read them from the table; the docstring
 *     under the table says which direction each should move.
 *
 *   Safety (same envelope as tgen_batch_timing.c): host-DRAM scratch
 *   pages only (target_hdm=0), non-pushing hints (RD_NC / RD_SHARED /
 *   RD_OWNED, WR_NC=WOWrInvF). It never uses WR_NC_PUSH (ItoMWr) or HDM,
 *   so neither the back-to-back-ItoMWr wedge nor the target_hdm wedge is
 *   exercised. A fresh, clflushed page is used for every measurement so
 *   single vs batch see identical cold-miss conditions.
 *
 *   Usage:
 *     sudo ./bin/tgen_serial_batch_cmp <BDF> [--n N] [--reps R] [--write]
 *     e.g.  sudo ./bin/tgen_serial_batch_cmp 0000:bd:00.1 --n 64 --reps 5
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <immintrin.h>

#include "device/traffic_generator.h"
#include "device/avmm.h"
#include "util.h"

#define PAGE_SIZE      4096u
#define LINE_SIZE      64u
#define LINES_PER_PAGE (PAGE_SIZE / LINE_SIZE)   /* 64 */

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* Allocate one fresh, pinned, host-cache-flushed page; return phys base. */
static uint64_t *fresh_page(uint64_t *phys_out)
{
    uint64_t *page = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    if (!page) { perror("aligned_alloc"); return NULL; }
    memset(page, 0, PAGE_SIZE);
    if (mlock(page, PAGE_SIZE) != 0) { perror("mlock"); free(page); return NULL; }
    for (unsigned i = 0; i < LINES_PER_PAGE; i++)
        _mm_clflush((char *)page + i * LINE_SIZE);
    _mm_mfence();
    uintptr_t phys = virt_to_phys(page);
    if (phys == 0 || (phys & (PAGE_SIZE - 1))) {
        fprintf(stderr, "virt_to_phys failed/unaligned (root?)\n");
        munlock(page, PAGE_SIZE); free(page); return NULL;
    }
    *phys_out = phys;
    return page;
}

static void free_page(uint64_t *page) { munlock(page, PAGE_SIZE); free(page); }

/* One single-task-per-op pass over N distinct lines of a fresh page.
 * Returns mean per-op cycles via *cyc_per_op, total host wall-ns via *wall,
 * and fills perop_cyc[] with each op's cycle count (caller-sized >= N). */
static int run_single(tgen_handle_t *h, int is_write, uint8_t hint, uint32_t N,
                      double *cyc_per_op, double *wall, uint32_t *perop_cyc)
{
    uint64_t phys; uint64_t *page = fresh_page(&phys);
    if (!page) return -1;
    tgen_reset(h);
    tgen_set_mode(h, 0);                 /* single op/task: mode irrelevant */

    double t0 = now_ns();
    uint64_t sum = 0;
    for (uint32_t i = 0; i < N; i++) {
        tgen_config_t cfg = {
            .address = phys + (uint64_t)i * LINE_SIZE,
            .pattern = 0xA5A5A5A5A5A5A5A5ULL,
            .pattern_delta = is_write ? 0x40 : 0,
            .times = 1, .stride = LINE_SIZE,
            .cache_hint = hint, .is_write = is_write, .target_hdm = 0,
        };
        tgen_status_t st = TGEN_STATUS_INVALID; uint32_t c = 0;
        if (tgen_run_timed(h, &cfg, &st, &c) != 0 || st != TGEN_STATUS_SUCCESS) {
            fprintf(stderr, "  single op %u failed (st=%s)\n", i, tgen_status_str(st));
            free_page(page); return -1;
        }
        perop_cyc[i] = c; sum += c;
    }
    double t1 = now_ns();
    *wall = t1 - t0;
    *cyc_per_op = (double)sum / (double)N;
    free_page(page);
    return 0;
}

/* One TIMES=N task (batch). mode selects serialized vs parallel.
 * Returns total cycles, per-op cycles, and host wall-ns. */
static int run_batch(tgen_handle_t *h, int is_write, uint8_t hint, uint32_t N,
                     uint32_t mode, uint32_t *cyc_total, double *cyc_per_op,
                     double *wall)
{
    uint64_t phys; uint64_t *page = fresh_page(&phys);
    if (!page) return -1;
    tgen_reset(h);
    tgen_set_mode(h, mode);

    tgen_config_t cfg = {
        .address = phys,
        .pattern = 0xA5A5A5A5A5A5A5A5ULL,
        .pattern_delta = is_write ? 0x40 : 0,
        .times = N, .stride = LINE_SIZE,
        .cache_hint = hint, .is_write = is_write, .target_hdm = 0,
    };
    tgen_status_t st = TGEN_STATUS_INVALID; uint32_t c = 0;
    double t0 = now_ns();
    int rc = tgen_run_timed(h, &cfg, &st, &c);
    double t1 = now_ns();
    tgen_set_mode(h, 0);                 /* leave the engine in default mode */
    if (rc != 0 || st != TGEN_STATUS_SUCCESS) {
        fprintf(stderr, "  batch(mode=%u,N=%u) failed (st=%s)\n",
                mode, N, tgen_status_str(st));
        free_page(page); return -1;
    }
    *cyc_total  = c;
    *cyc_per_op = (double)c / (double)N;
    *wall       = t1 - t0;
    free_page(page);
    return 0;
}

/* One-line failure note on stderr, naming expected vs seen. */
static int g_fails = 0;
#define FAILF(...)                                   \
    do {                                             \
        fprintf(stderr, "FAIL: " __VA_ARGS__);       \
        fputc('\n', stderr);                         \
        g_fails++;                                   \
    } while (0)

static double dmin(const double *a, int n){ double m=a[0]; for(int i=1;i<n;i++) if(a[i]<m)m=a[i]; return m; }
static double dmean(const double *a, int n){ double s=0; for(int i=0;i<n;i++) s+=a[i]; return s/n; }

static int compare_hint(tgen_handle_t *h, int is_write, uint8_t hint,
                        const char *name, uint32_t N, int reps)
{
    double *single_perop = calloc(reps, sizeof(double));
    double *single_wall   = calloc(reps, sizeof(double));
    double *ser_perop     = calloc(reps, sizeof(double));
    double *ser_wall      = calloc(reps, sizeof(double));
    double *ser_total     = calloc(reps, sizeof(double));
    double *par_perop     = calloc(reps, sizeof(double));
    double *par_wall      = calloc(reps, sizeof(double));
    uint32_t *perop = calloc(N, sizeof(uint32_t));
    if (!single_perop||!single_wall||!ser_perop||!ser_wall||!ser_total||!par_perop||!par_wall||!perop) {
        FAILF("%s: calloc for the per-rep result arrays expected success, got "
              "out of memory", name);
        return -1;
    }

    for (int r = 0; r < reps; r++) {
        double cpo, wl; uint32_t tot;
        if (run_single(h, is_write, hint, N, &cpo, &wl, perop) != 0) {
            FAILF("%s rep %d: the single-task pass expected every op to "
                  "report TGEN_STATUS_SUCCESS, got a failed op", name, r);
            return -1;
        }
        single_perop[r] = cpo; single_wall[r] = wl;

        if (run_batch(h, is_write, hint, N, TGEN_MODE_SERIALIZE, &tot, &cpo, &wl) != 0) {
            FAILF("%s rep %d: the serial-batch task (TIMES=%u, "
                  "TGEN_MODE_SERIALIZE) expected TGEN_STATUS_SUCCESS, got a "
                  "failure", name, r, N);
            return -1;
        }
        ser_perop[r] = cpo; ser_wall[r] = wl; ser_total[r] = tot;

        if (run_batch(h, is_write, hint, N, 0, &tot, &cpo, &wl) != 0) {
            FAILF("%s rep %d: the parallel-batch task (TIMES=%u, mode 0) "
                  "expected TGEN_STATUS_SUCCESS, got a failure", name, r, N);
            return -1;
        }
        par_perop[r] = cpo; par_wall[r] = wl;
    }

    double s_cpo  = dmean(single_perop, reps);
    double se_cpo = dmean(ser_perop, reps);
    double pa_cpo = dmean(par_perop, reps);
    double s_wall = dmin(single_wall, reps);   /* min wall = least-perturbed */
    double se_wall= dmin(ser_wall, reps);
    double pa_wall= dmin(par_wall, reps);

    double agree    = se_cpo / s_cpo;          /* ~1.0 => same per-op latency */
    double serial_k = dmean(ser_total, reps) / (s_cpo * N); /* ~1.0 => truly serial */
    double wall_su  = s_wall / se_wall;        /* host speedup from batching   */
    double par_su   = s_cpo / pa_cpo;          /* parallel per-op compression  */

    printf("\n  %-10s (hint=0x%x, %s, N=%u, reps=%d)\n",
           name, hint, is_write ? "WRITE/WOWrInvF" : "READ", N, reps);
    printf("    %-26s %-12s %-12s %-12s\n", "method", "ns/op", "wall_us", "note");
    printf("    -----------------------------------------------------------------\n");
    printf("    %-26s %-12.1f %-12.1f %s\n", "single (N x TIMES=1)",
           (double)tgen_cycles_to_ns((uint32_t)(s_cpo+0.5)), s_wall/1e3, "baseline");
    printf("    %-26s %-12.1f %-12.1f agree=%.3f x_single\n", "serial-batch (TIMES=N)",
           (double)tgen_cycles_to_ns((uint32_t)(se_cpo+0.5)), se_wall/1e3, agree);
    printf("    %-26s %-12.1f %-12.1f %.2fx faster/op (pipelined)\n", "parallel-batch (TIMES=N)",
           (double)tgen_cycles_to_ns((uint32_t)(pa_cpo+0.5)), pa_wall/1e3, par_su);
    printf("    => serial cyc(N) / (N*cyc(1)) = %.3f  [~1.0 = truly serialized]\n", serial_k);
    printf("    => host wall speedup (single/serial-batch) = %.1fx\n", wall_su);

    free(single_perop);free(single_wall);free(ser_perop);free(ser_wall);
    free(ser_total);free(par_perop);free(par_wall);free(perop);
    return 0;
}

int main(int argc, char *argv[])
{
    const char *bdf = (argc > 1 && argv[1][0] != '-') ? argv[1] : "0000:bd:00.1";
    uint32_t N = LINES_PER_PAGE; int reps = 5; int do_write = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--n")    && i+1 < argc) N    = (uint32_t)atoi(argv[++i]);
        if (!strcmp(argv[i], "--reps") && i+1 < argc) reps = atoi(argv[++i]);
        if (!strcmp(argv[i], "--write")) do_write = 1;
    }
    if (N < 1 || N > LINES_PER_PAGE) { fprintf(stderr, "N must be 1..%u\n", LINES_PER_PAGE); return 1; }
    if (reps < 1) reps = 1;

    printf("[tgen_serial_batch_cmp] BDF=%s N=%u reps=%d write=%d\n", bdf, N, reps, do_write);
    if (check_pcie_command(bdf) != 0) {
        FAILF("PCIe COMMAND on %s expected Memory-Space+Bus-Master set, got "
              "them clear — sudo setpci -s %s COMMAND=0x006", bdf, bdf);
        printf("FAIL\n");
        return 1;
    }
    if (avmm_check_version(bdf)  != 0) {
        FAILF("avmm_check_version(%s) expected to read BAR2 TIMESTAMP, got a "
              "read error", bdf);
        printf("FAIL\n");
        return 1;
    }

    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "tgen_open failed\n");
        FAILF("tgen_open(%s) expected 0, got failure — BAR2 did not map", bdf);
        printf("FAIL\n");
        return 1;
    }

    /* --- TGEN_MODE register liveness check (proves new RTL, not just tag) --- */
    tgen_set_mode(&h, TGEN_MODE_SERIALIZE | TGEN_MODE_FENCE_WRITES); /* 0x3 */
    uint64_t rb = 0xdead;
    if (avmm_mem_read64(&h.mem, TGEN_MODE_REG, &rb) != 0)
        FAILF("avmm_mem_read64(TGEN_MODE_REG) expected 0, got a read error");
    printf("[mode-reg] wrote 0x3, read back 0x%llx  [%s]\n",
           (unsigned long long)(rb & 0xF),
           (rb & 0xF) == 0x3 ? "PASS — TGEN_MODE implemented" :
                               "FAIL — reg not implemented (old bitstream?)");
    if ((rb & 0xF) != 0x3)
        FAILF("TGEN_MODE_REG expected to read back 0x3 after writing 0x3, got "
              "0x%llx — this bitstream does not implement TGEN_MODE, so "
              "TGEN_MODE_SERIALIZE was silently ignored",
              (unsigned long long)(rb & 0xF));
    tgen_set_mode(&h, 0);

    int rc = 0;
    /* Reads: the dominant slow path in the device sweep. */
    rc |= compare_hint(&h, 0, TGEN_HINT_RD_NC,     "RD_NC",     N, reps);
    rc |= compare_hint(&h, 0, TGEN_HINT_RD_SHARED, "RD_SHARED", N, reps);
    rc |= compare_hint(&h, 0, TGEN_HINT_RD_OWNED,  "RD_OWNED",  N, reps);
    if (do_write)
        rc |= compare_hint(&h, 1, TGEN_HINT_WR_NC, "WR_NC",     N, reps);

    printf("\n  Reading the table:\n");
    printf("   * agree ~1.0  => serial-batch per-op latency == single-task latency (CORRECT).\n");
    printf("   * serial cyc(N)/(N*cyc(1)) ~1.0 => engine truly serializes (no hidden pipelining).\n");
    printf("   * host wall speedup >> 1 => batching removes per-op MMIO round-trips (FASTER).\n");
    printf("   * parallel-batch ns/op is much lower because it pipelines -> NOT a per-op latency.\n");

    tgen_close(&h);
    if (rc != 0 && g_fails == 0)
        FAILF("at least one hint comparison expected rc 0, got rc %d", rc);

    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}
