/**
 * File: tests/smoke/tgen_test.c
 * Author: Peichen Guo
 * Description:
 *   Smoke test for the coh_test + traffic_generator stack. Runs ONE
 *   fixed cell (WAW.B.Hc.WR_OWNED.host) end-to-end and prints PASS or
 *   FAIL. Useful as a quick sanity check that:
 *     - the FPGA traffic generator is reachable,
 *     - the host-side coh_test machinery (alloc + host ops + tgen_run +
 *       readback) all work together,
 *     - the IP isn't wedged.
 *
 *   For the full sweep, use bin/coh_runner (driven by python/coh_matrix.py).
 *
 *   PASS CRITERION (exit code, not eyeball):
 *     the one device task in the cell reports TGEN_STATUS_SUCCESS, and
 *     coh_run_cell reports rc == 0 with res.status == 0.
 *
 *     The cell issues exactly one device task (TIMES = 1), so "completed_ops
 *     equals the requested count" degenerates to "that one task completed".
 *     There is no completed_ops counter on this path — the hardware op
 *     counter (TGEN_DBG_COUNTERS resp_counter) is only read by the bandwidth
 *     harness (src/bandwidth/bw_tgen.c), and reading it here would add MMIO
 *     traffic this smoke test does not otherwise do.
 *
 *   --reset-only PASSES when the escalation ladder reports rc == 0.
 *
 *   Usage:
 *     sudo bin/tgen_test 0000:bd:00.1                  # run the smoke cell
 *     sudo bin/tgen_test 0000:bd:00.1 --reset-only     # recovery ladder
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>

#include "device/traffic_generator.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "platform/plat_timer.h"
#include "util.h"   /* provides check_pcie_command() */

#define SMOKE_VALUE_B  0xBBBBBBBBBBBBBBBBULL
#define SMOKE_VALUE_C  0xCCCCCCCCCCCCCCCCULL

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

static void usage(const char *prog)
{
    printf("Usage: %s <bdf> [--reset-only]\n", prog);
    printf("\n");
    printf("Smoke test — runs WAW.B.Hc.WR_OWNED.host once and prints PASS/FAIL.\n");
    printf("For matrix sweeps, use bin/coh_runner via python/coh_matrix.py.\n");
}

int main(int argc, char *argv[])
{
    if (argc < 2) { usage(argv[0]); return 1; }
    const char *bdf = argv[1];

    /* Shift past BDF so getopt sees only flags. */
    char **argv2 = argv + 1;
    char *saved = argv[0];
    argv2[0] = saved;
    int argc2 = argc - 1;

    int reset_only = 0;
    static struct option opts[] = {
        {"reset-only", no_argument, 0, 'r'},
        {"help",       no_argument, 0, 'h'},
        {0,0,0,0}
    };
    int c;
    while ((c = getopt_long(argc2, argv2, "h", opts, NULL)) != -1) {
        switch (c) {
        case 'r': reset_only = 1; break;
        case 'h': usage(saved); return 0;
        default: usage(saved); return 1;
        }
    }

    if (check_pcie_command(bdf) != 0) {
        FAILF("PCIe COMMAND on %s expected Memory-Space+Bus-Master set, got "
              "them clear — sudo setpci -s %s COMMAND=0x006", bdf, bdf);
        return verdict();
    }

    tgen_handle_t h = {0};
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "tgen_open(%s) failed\n", bdf);
        FAILF("tgen_open(%s) expected 0, got failure — BAR2 did not map", bdf);
        return verdict();
    }

    if (reset_only) {
        /* Escalating ladder — same as the previous full driver had:
         * CXL DVSEC reset → PCIe FLR/PM → sysfs remove+rescan. */
        int rc = tgen_cxl_reset(&h, 2000);
        if (rc != 0) {
            fprintf(stderr, "[reset-only] CXL reset rc=%d, trying PCIe reset...\n", rc);
            rc = tgen_pcie_reset(&h, 2000);
        }
        if (rc != 0) {
            fprintf(stderr, "[reset-only] PCIe reset rc=%d, trying sysfs remove+rescan...\n", rc);
            rc = tgen_pci_reset(&h, /*pf0=*/1);
        }
        tgen_close(&h);
        if (rc != 0)
            FAILF("--reset-only expected the ladder to report rc=0, got rc=%d "
                  "after CXL reset, PCIe reset and sysfs remove+rescan — the "
                  "device needs a power cycle", rc);
        return verdict();
    }

    if (avmm_check_version(bdf) != 0) {
        FAILF("avmm_check_version(%s) expected to read the BAR2 TIMESTAMP "
              "register, got a read error", bdf);
        tgen_close(&h);
        return verdict();
    }
    host_timer_calibrate();

    coh_cell_spec_t spec = {
        .ordering             = COH_WAW,
        .direction            = COH_DIR_B,
        .host_var             = COH_HOST_CACHEABLE,
        .dev_var              = COH_DEV_WR_OWNED,
        .origin               = COH_ORIGIN_HOST,
        .pin_cpu              = 1,
        .hdm_node             = -1,
        .host_store_pattern   = SMOKE_VALUE_C,
        .device_store_pattern = SMOKE_VALUE_B,
    };

    coh_buf_t *buf = coh_alloc(spec.origin, /*hdm_node=*/-1, COH_BUF_MAX,
                               /*numa_node=*/-1, &h);
    if (!buf) {
        fprintf(stderr, "[tgen_test] coh_alloc failed\n");
        FAILF("coh_alloc(host origin, %u B) expected a buffer, got NULL — "
              "run as root (/proc/self/pagemap + mlock)", COH_BUF_MAX);
        tgen_close(&h);
        return verdict();
    }

    coh_cell_result_t res = {0};
    int rc = coh_run_cell(&h, &spec, buf, /*line_index=*/0, &res);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "%s %s (smoke)", saved, bdf);
    coh_print_cell_report(stdout, &spec, &res, cmd);

    coh_free(buf);

    /* --- the criterion ------------------------------------------------- */
    if (res.tgen_status != TGEN_STATUS_SUCCESS)
        FAILF("device task expected TGEN_STATUS_SUCCESS, got %s (%d)",
              tgen_status_str(res.tgen_status), (int)res.tgen_status);
    if (res.status != 0)
        FAILF("cell WAW.B.Hc.WR_OWNED.host expected status 0, got %d (%s)",
              res.status, res.status_text ? res.status_text : "?");
    if (rc != 0)
        FAILF("coh_run_cell expected rc 0, got rc %d", rc);

    if (rc != 0 && res.status == -2) {
        fprintf(stderr,
                "[tgen_test] cell errored (%s) — issuing CXL reset before exit\n",
                res.status_text ? res.status_text : "?");
        tgen_cxl_reset(&h, 2000);
    }
    tgen_close(&h);
    return verdict();
}

