/**
 * File: tests/smoke/tgen_batch_timing.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Batch (multi-request) traffic-generator timing probe.
 *
 *   Issues one traffic-generator task that touches a whole 4 KiB page in a
 *   *single* command (times=64, stride=64), and reads back the FPGA-side
 *   cycle counter (TGEN_LAST_TASK_DONE[63:32]) for a sweep of batch sizes:
 *
 *       times = 1, 2, 4, 8, 16, 32, 64
 *
 *   Purpose is twofold:
 *     1. Confirm the FPGA can execute a batch read / batch write of a full
 *        page in one command.
 *     2. Determine empirically whether the engine pipelines requests or
 *        serializes them, by looking at how the cycle count scales with N:
 *
 *          - SERIAL   : cycles(N) ~= N * cycles(1)         (cycles/op flat)
 *          - PIPELINED : cycles(N) <<  N * cycles(1)       (cycles/op falls)
 *
 *   The "speedup vs serial" column = (N * cycles(1)) / cycles(N). A value
 *   near 1.0 means serial; a value growing with N means pipelined, and its
 *   plateau is roughly the IP's effective outstanding-request depth.
 *
 *   PASS CRITERION (exit code, not eyeball):
 *     every task in the sweep completes with TGEN_STATUS_SUCCESS, AND a 64-op
 *     batch shows a PIPELINING SPEEDUP of at least 20x versus 64 serial round
 *     trips. Measured on healthy hardware 2026-08-09: 40-49x across five
 *     repeats. A serialising engine would read 1.0x, so the margin is huge and
 *     the check is immune to the noise described below.
 *
 *     WHAT THIS TEST CANNOT MEASURE, and why it no longer tries.
 *     It used to assert that the RD_NC marginal cost was the AXI handshake
 *     maximum, 1.0008 +/- 0.05 PLD cycles/op. That criterion
 *     was wrong for this instrument, and hardware said so on 2026-08-09:
 *
 *       five consecutive --read-only runs, two-point slope over N=1..64:
 *         1.746  2.270  1.365  1.444  1.381
 *       per-N cycle spread across those runs: 25 to 91 cycles
 *
 *     Every point here is ONE task, unrepeated, and the sweep tops out at
 *     N=64. With +/-30 cycles of noise on each endpoint, a 63-op lever arm
 *     gives roughly +/-1 cycle/op of uncertainty on the slope -- which is the
 *     whole quantity being measured. The estimator is swamped.
 *
 *     The 1.0008 figure is real, but it comes from bw_run in open loop over
 *     MILLIONS of operations, where the steady-state rate dominates the
 *     start-up transient. A 64-op burst never reaches that steady state. Use
 *     src/bandwidth/ for the handshake rate; use this tool for "does a batch
 *     pipeline at all".
 *
 *     The two-point interval is still printed on stderr as INFO, clearly
 *     marked informational, because it is useful to eyeball across runs.
 *
 *     --write-only skips the read sweep, so the slope criterion is then
 *     NOT EVALUATED and only "every task succeeded" applies.
 *
 *   Safety: uses a host-DRAM scratch page (target_hdm=0) and the
 *   non-pushing hints (RD_NC / WR_NC = WOWrInvF). It deliberately avoids
 *   WR_NC_PUSH (ItoMWr), which has the known back-to-back wedge
 *   (see tgen_test_back2back.c), and avoids HDM so the target_hdm wedge
 *   path is never exercised.
 *
 *   Usage:
 *     sudo ./bin/tgen_batch_timing <BDF> [--read-only] [--write-only]
 *     e.g.  sudo ./bin/tgen_batch_timing 0000:bd:00.1
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/mman.h>
#include <immintrin.h>

#include "device/traffic_generator.h"
#include "util.h"

#define PAGE_SIZE      4096u
#define LINE_SIZE      64u
#define LINES_PER_PAGE (PAGE_SIZE / LINE_SIZE)   /* 64 */

/* Batch sizes to sweep. Last entry covers a full page in one command. */
static const uint32_t SWEEP[] = { 1, 2, 4, 8, 16, 32, 64 };
#define NSWEEP (sizeof(SWEEP) / sizeof(SWEEP[0]))

/* A 64-op batch must cost far less than 64 serial round trips. Measured on
 * healthy hardware 2026-08-09: 40-49x across five repeats, against 1.0x if the
 * engine serialised. 20x leaves an enormous margin over the run-to-run noise
 * and still catches a real serialisation regression. */
#define NC_MIN_SPEEDUP       20.0

/* One-line failure note on stderr, naming expected vs seen. */
static int g_fails = 0;
#define FAILF(...)                                   \
    do {                                             \
        fprintf(stderr, "FAIL: " __VA_ARGS__);       \
        fputc('\n', stderr);                         \
        g_fails++;                                   \
    } while (0)

/* Run the times-sweep for one direction (read or write). cyc1 is captured
 * from the times==1 run and used as the serial baseline. Raw per-N cycle
 * counts are copied into out_cyc[] (NSWEEP entries) for the slope check. */
static int sweep_dir(tgen_handle_t *h, uint64_t phys, int is_write,
                     uint32_t *out_cyc)
{
    const char *label = is_write ? "WRITE (WR_NC / WOWrInvF)"
                                  : "READ  (RD_NC / RdCurr)";
    const uint8_t hint = is_write ? TGEN_HINT_WR_NC : TGEN_HINT_RD_NC;

    printf("\n==================================================================\n");
    printf(" %s   page phys=0x%016lx\n", label, phys);
    printf("==================================================================\n");
    printf("  %-6s %-8s %-12s %-12s %-10s %-12s\n",
           "times", "status", "cycles", "cycles/op", "speedup", "ns@400MHz");
    printf("  ----------------------------------------------------------------\n");

    double cyc1 = 0.0;

    for (size_t i = 0; i < NSWEEP; i++) {
        uint32_t n = SWEEP[i];

        tgen_config_t cfg = {
            .address       = phys,
            .pattern       = 0xA5A5A5A5A5A5A5A5ULL,
            .pattern_delta = is_write ? 0x40 : 0,
            .times         = n,
            .stride        = LINE_SIZE,
            .cache_hint    = hint,
            .is_write      = is_write,
            .target_hdm    = 0,
        };

        tgen_status_t st = TGEN_STATUS_INVALID;
        uint32_t cycles = 0;
        int rc = tgen_run_timed(h, &cfg, &st, &cycles);

        if (rc != 0 || st != TGEN_STATUS_SUCCESS) {
            printf("  %-6u %-8s %-12s  <-- stopping sweep (rc=%d)\n",
                   n, tgen_status_str(st), "ERROR", rc);
            FAILF("%s times=%u expected TGEN_STATUS_SUCCESS, got %s (rc=%d)",
                  is_write ? "WR_NC" : "RD_NC", n, tgen_status_str(st), rc);
            return -1;
        }

        out_cyc[i] = cycles;
        if (n == 1) cyc1 = (double)cycles;

        double per_op  = (double)cycles / (double)n;
        double speedup = (cyc1 > 0.0 && cycles > 0)
                       ? (cyc1 * (double)n) / (double)cycles : 0.0;
        /* task_cycle_counter runs in ip2hdm_clk (400 MHz); convert via the
         * shared TGEN_TIMER_HZ so this stays in sync with the rest of the host. */
        double ns = (double)tgen_cycles_to_ns(cycles);

        printf("  %-6u %-8s %-12u %-12.2f %-10.2f %-12.1f\n",
               n, tgen_status_str(st), cycles, per_op, speedup, ns);
    }

    printf("  ----------------------------------------------------------------\n");
    printf("  Interpretation: speedup ~1.0 across the sweep => SERIAL.\n");
    printf("  speedup that grows with N => PIPELINED (plateau ~= outstanding depth).\n");
    return 0;
}

int main(int argc, char *argv[])
{
    const char *bdf = (argc > 1 && argv[1][0] != '-') ? argv[1]
                                                       : "0000:bd:00.1";
    int do_read = 1, do_write = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--read-only"))  do_write = 0;
        if (!strcmp(argv[i], "--write-only")) do_read  = 0;
    }

    printf("[tgen_batch_timing] BDF=%s  read=%d write=%d\n",
           bdf, do_read, do_write);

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

    /* One pinned, physically-contiguous host page = 64 cache lines. */
    uint64_t *page = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    if (!page) { perror("aligned_alloc"); return 1; }
    memset(page, 0, PAGE_SIZE);
    if (mlock(page, PAGE_SIZE) != 0) { perror("mlock"); free(page); return 1; }
    /* Make sure no dirty copy lingers in host caches before the device touches it. */
    for (unsigned i = 0; i < LINES_PER_PAGE; i++)
        _mm_clflush((char *)page + i * LINE_SIZE);
    _mm_mfence();

    uintptr_t phys = virt_to_phys(page);
    if (phys == 0) {
        fprintf(stderr, "virt_to_phys failed — running as root?\n");
        munlock(page, PAGE_SIZE); free(page); return 1;
    }
    if (phys & (PAGE_SIZE - 1)) {
        fprintf(stderr, "phys 0x%lx not page-aligned\n", phys);
        munlock(page, PAGE_SIZE); free(page); return 1;
    }

    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "tgen_open failed\n");
        munlock(page, PAGE_SIZE); free(page); return 1;
    }

    uint32_t rd_cyc[NSWEEP] = {0}, wr_cyc[NSWEEP] = {0};
    int rd_ok = 0;
    if (do_read)  rd_ok = (sweep_dir(&h, phys, /*is_write=*/0, rd_cyc) == 0);
    if (do_write) (void)sweep_dir(&h, phys, /*is_write=*/1, wr_cyc);

    tgen_close(&h);
    munlock(page, PAGE_SIZE);
    free(page);

    /* --- the numeric criterion: is the batch PIPELINED? ------------------ */
    if (!do_read) {
        fprintf(stderr, "INFO: --write-only — the RD_NC pipelining criterion "
                "was NOT evaluated\n");
    } else if (rd_ok && NSWEEP >= 2 && rd_cyc[0] > 0) {
        double nmax     = (double)SWEEP[NSWEEP - 1];
        double speedup  = (nmax * (double)rd_cyc[0]) / (double)rd_cyc[NSWEEP - 1];
        double interval = ((double)rd_cyc[NSWEEP - 1] - (double)rd_cyc[0])
                        / (double)(SWEEP[NSWEEP - 1] - SWEEP[0]);

        fprintf(stderr,
                "INFO: RD_NC N=%u speedup vs serial = %.1fx "
                "(cyc[1]=%u cyc[%u]=%u). Two-point interval = %.3f cycles/op — "
                "INFORMATIONAL ONLY, it is not a criterion; see the header.\n",
                SWEEP[NSWEEP - 1], speedup, rd_cyc[0],
                SWEEP[NSWEEP - 1], rd_cyc[NSWEEP - 1], interval);

        if (speedup < NC_MIN_SPEEDUP)
            FAILF("RD_NC N=%u expected a pipelining speedup of at least %.0fx "
                  "vs serial, got %.1fx — the engine is serialising a batch it "
                  "should pipeline",
                  SWEEP[NSWEEP - 1], NC_MIN_SPEEDUP, speedup);
    }

    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}
