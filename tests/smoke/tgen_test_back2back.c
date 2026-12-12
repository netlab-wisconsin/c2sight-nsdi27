/**
 * File: tests/smoke/tgen_test_back2back.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-05-20
 * Description:
 *   Back-to-back WR_NC_PUSH (ItoMWr) diagnostic.
 *
 *   Issues two ItoMWrs to two distinct physical pages in a single process.
 *   The second push hangs identically to the cross-process repro, which
 *   tells us the trigger is *"this is the 2nd ItoMWr since something"* —
 *   not address, not process boundary, not awid (the RTL re-initialises
 *   current_id to 0 on every IDLE→EXEC_REQ transition, so skip_reset does
 *   not actually vary awid).
 *
 *   This program supports three mitigation flags so each hypothesis can be
 *   tested in isolation. Each flag inserts an action BETWEEN ItoMWr #1
 *   completion and ItoMWr #2 launch:
 *
 *     --clflush-between
 *         clflush page A's line (the line #1 just pushed to host LLC in M).
 *         Tests whether the M-state line left in host LLC by #1 is what
 *         keeps the IP / host CA from servicing a later coherent write.
 *
 *     --sleep=N
 *         Sleep N seconds. Tests whether the IP self-clears on a timeout.
 *         If N=10 fixes #2, something inside the IP is waiting on a slow
 *         deadline rather than a protocol event.
 *
 *     --flush-line
 *         Issue tgen_ext_flush_line(phys_a) — a DCOH-side flush of page A's
 *         directory entry. Tests whether DCOH directory state from #1 is
 *         what blocks #2.
 *
 *   Flags may be combined (e.g. --clflush-between --flush-line). With no
 *   flags, runs the baseline that we know hangs.
 *
 *   PASS CRITERION (exit code, not eyeball) — ONLY ItoMWr #1:
 *     setup succeeds, ItoMWr #1 returns TGEN_STATUS_SUCCESS, and page A
 *     reads back VALUE_B1. #1 is the leg that has always worked; if it
 *     stops working, the write path itself has regressed.
 *
 *     ItoMWr #2 is the OPEN BUG this program exists to characterise, so its
 *     outcome is a DIAGNOSTIC, not a criterion. With no mitigation flags #2
 *     is EXPECTED to hang, and gating the exit code on it would mean the
 *     baseline run always "fails". No mitigation is known to reliably
 *     unblock #2 either, so the flagged runs get no criterion of their own.
 *     Read the DIAGNOSIS block for #2's result.
 *
 *   Usage:
 *     sudo ./bin/tgen_test_back2back <BDF> [flags]
 *     e.g.  sudo ./bin/tgen_test_back2back 0000:bd:00.1 --clflush-between
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <getopt.h>
#include <sys/mman.h>
#include <immintrin.h>

#include "device/traffic_generator.h"
#include "util.h"

#define VALUE_A1  0xAAAAAAAAAAAAAAAAULL
#define VALUE_A2  0xCCCCCCCCCCCCCCCCULL
#define VALUE_B1  0xBBBBBBBBBBBBBBBBULL
#define VALUE_B2  0xDDDDDDDDDDDDDDDDULL

struct opts {
    int      clflush_between;
    int      flush_line;
    unsigned sleep_secs;
};

/* One-line failure note on stderr, naming expected vs seen. */
static int g_fails = 0;
#define FAILF(...)                                   \
    do {                                             \
        fprintf(stderr, "FAIL: " __VA_ARGS__);       \
        fputc('\n', stderr);                         \
        g_fails++;                                   \
    } while (0)

static void usage(const char *p)
{
    fprintf(stderr,
        "Usage: %s <BDF> [options]\n"
        "  --clflush-between   clflush page A's line between #1 and #2\n"
        "  --sleep=N           sleep N seconds between #1 and #2\n"
        "  --flush-line        issue tgen_ext_flush_line(phys_a) between #1 and #2\n"
        "  --help              show this message\n", p);
}

static int parse_opts(int argc, char *argv[], struct opts *o, const char **bdf)
{
    static const struct option longopts[] = {
        { "clflush-between", no_argument,       NULL, 'c' },
        { "flush-line",      no_argument,       NULL, 'f' },
        { "sleep",           required_argument, NULL, 's' },
        { "help",            no_argument,       NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };

    memset(o, 0, sizeof(*o));
    int c;
    while ((c = getopt_long(argc, argv, "", longopts, NULL)) != -1) {
        switch (c) {
        case 'c': o->clflush_between = 1; break;
        case 'f': o->flush_line      = 1; break;
        case 's': o->sleep_secs = (unsigned)strtoul(optarg, NULL, 0); break;
        case 'h': usage(argv[0]); return -1;
        default:  usage(argv[0]); return -1;
        }
    }
    if (optind >= argc) { usage(argv[0]); return -1; }
    *bdf = argv[optind];
    return 0;
}

/* Prepare one cache line: stamp it with seed, clflush, and resolve phys. */
static int prep_line(uint64_t *line, uint64_t seed, const char *tag,
                     uintptr_t *phys_out)
{
    for (int i = 0; i < 8; i++) line[i] = seed;
    _mm_clflush(line);
    _mm_mfence();

    uintptr_t phys = virt_to_phys(line);
    if (phys == 0) {
        fprintf(stderr, "%s: virt_to_phys failed — running as root?\n", tag);
        return -1;
    }
    printf("[host ] %s: virt %p → phys 0x%016lx, seeded with 0x%016llx\n",
           tag, (void *)line, phys, (unsigned long long)seed);
    *phys_out = phys;
    return 0;
}

int main(int argc, char *argv[])
{
    struct opts o;
    const char *bdf;
    if (parse_opts(argc, argv, &o, &bdf) != 0) return 1;

    printf("[opts ] clflush_between=%d sleep=%us flush_line=%d\n",
           o.clflush_between, o.sleep_secs, o.flush_line);

    if (check_pcie_command(bdf) != 0) {
        FAILF("PCIe COMMAND on %s expected Memory-Space+Bus-Master set, got "
              "them clear — sudo setpci -s %s COMMAND=0x006", bdf, bdf);
        printf("FAIL\n");
        return 1;
    }
    if (avmm_check_version(bdf) != 0) {
        FAILF("avmm_check_version(%s) expected to read BAR2 TIMESTAMP, got a "
              "read error", bdf);
        printf("FAIL\n");
        return 1;
    }

    /* Allocate a 2-page buffer; pages 0 and 1 are our two targets. */
    const size_t page_size = 4096;
    const size_t buf_size  = 2 * page_size;
    uint64_t *base = aligned_alloc(page_size, buf_size);
    if (!base) { perror("aligned_alloc"); printf("FAIL\n"); return 1; }
    memset(base, 0, buf_size);
    if (mlock(base, buf_size) != 0) {
        perror("mlock"); free(base); printf("FAIL\n"); return 1;
    }

    uint64_t *line_a = (uint64_t *)((char *)base + 0 * page_size);
    uint64_t *line_b = (uint64_t *)((char *)base + 1 * page_size);

    uintptr_t phys_a = 0, phys_b = 0;
    if (prep_line(line_a, VALUE_A1, "page A", &phys_a) != 0) {
        FAILF("virt_to_phys(page A) expected a PFN, got 0 — run as root");
        goto cleanup_mem;
    }
    if (prep_line(line_b, VALUE_A2, "page B", &phys_b) != 0) {
        FAILF("virt_to_phys(page B) expected a PFN, got 0 — run as root");
        goto cleanup_mem;
    }

    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "tgen_open failed\n");
        FAILF("tgen_open(%s) expected 0, got failure — BAR2 did not map", bdf);
        goto cleanup_mem;
    }

    /* --- ItoMWr #1 ---------------------------------------------------- */
    printf("\n=== ItoMWr #1: phys A = 0x%016lx ===\n", phys_a);
    tgen_status_t s1;
    /* This test allocates a host-DRAM scratch buffer; target_hdm = 0. */
    int rc1 = tgen_wr_nc_push(&h, phys_a, VALUE_B1, /*target_hdm=*/ 0, &s1);
    uint64_t rb_a = line_a[0];
    printf("[host ] page A readback = 0x%016llx (expected 0x%016llx)\n",
           (unsigned long long)rb_a, (unsigned long long)VALUE_B1);
    if (rc1 != 0) {
        fprintf(stderr, "ItoMWr #1 failed: %s\n", tgen_status_str(s1));
        FAILF("ItoMWr #1 expected TGEN_STATUS_SUCCESS, got %s (rc=%d)",
              tgen_status_str(s1), rc1);
        goto cleanup_tgen;
    }
    if (rb_a != VALUE_B1) {
        printf("[FAIL ] #1 did not land correctly\n");
        FAILF("ItoMWr #1 readback expected 0x%016llx, got 0x%016llx",
              (unsigned long long)VALUE_B1, (unsigned long long)rb_a);
        goto cleanup_tgen;
    }
    printf("[PASS ] #1 landed correctly\n");

    /* --- BETWEEN: apply requested mitigations ------------------------- */
    if (o.clflush_between) {
        printf("\n--- [mitigation] clflush page A's line ---\n");
        _mm_clflush(line_a);
        _mm_mfence();
        printf("[host ] clflush + mfence done\n");
    }

    if (o.flush_line) {
        printf("\n--- [mitigation] tgen_ext_flush_line(phys_a) ---\n");
        tgen_status_t sf;
        int rcf = tgen_ext_flush_line(&h, phys_a, /*target_hdm=*/ 0, &sf);
        if (rcf != 0) {
            fprintf(stderr, "tgen_ext_flush_line failed: %s\n",
                    tgen_status_str(sf));
            FAILF("--flush-line mitigation expected TGEN_STATUS_SUCCESS from "
                  "tgen_ext_flush_line(phys_a), got %s (rc=%d)",
                  tgen_status_str(sf), rcf);
            goto cleanup_tgen;
        }
        printf("[tgen ] ext_flush_line completed: %s\n", tgen_status_str(sf));
    }

    if (o.sleep_secs) {
        printf("\n--- [mitigation] sleep %us ---\n", o.sleep_secs);
        sleep(o.sleep_secs);
        printf("[host ] woke up\n");
    }

    /* --- ItoMWr #2 ---------------------------------------------------- */
    printf("\n=== ItoMWr #2: phys B = 0x%016lx ===\n", phys_b);
    tgen_status_t s2;
    int rc2 = tgen_wr_nc_push(&h, phys_b, VALUE_B2, /*target_hdm=*/ 0, &s2);
    uint64_t rb_b = line_b[0];
    printf("[host ] page B readback = 0x%016llx (expected 0x%016llx)\n",
           (unsigned long long)rb_b, (unsigned long long)VALUE_B2);

    printf("\n--- DIAGNOSIS ---\n");
    if (rc2 != 0) {
        fprintf(stderr, "ItoMWr #2 failed: %s\n", tgen_status_str(s2));
        printf("With mitigations [clflush=%d sleep=%us flush_line=%d]:\n",
               o.clflush_between, o.sleep_secs, o.flush_line);
        printf("→ Mitigation did NOT unblock #2. Try a different combination.\n");
        goto cleanup_tgen;
    }
    if (rb_b != VALUE_B2) {
        printf("[FAIL ] #2 returned success but value mismatched\n");
        goto cleanup_tgen;
    }
    printf("[PASS ] #2 landed correctly\n");
    printf("With mitigations [clflush=%d sleep=%us flush_line=%d]:\n",
           o.clflush_between, o.sleep_secs, o.flush_line);
    if (!o.clflush_between && !o.sleep_secs && !o.flush_line) {
        /* No mitigation was active, so nothing "unblocked" anything: the
         * BASELINE simply did not reproduce. Claiming a mitigation worked here
         * would credit a fix nobody applied, which is how a bug gets recorded
         * as solved without anyone solving it.
         *
         * Observed 2026-08-09 on FPGA image 0x0000202606262153: four
         * consecutive baseline runs, #2 landed correctly every time. The hang
         * was characterised on 2026-05-20, before that image was built, so the
         * honest reading is "does not reproduce here", NOT "fixed" -- the
         * trigger may need a state this sequence does not reach. */
        printf("→ BASELINE DID NOT REPRODUCE. No mitigation was active, so\n");
        printf("  nothing unblocked #2 — the documented hang did not occur.\n");
        printf("  This is a DIAGNOSTIC, not a fix. Before concluding anything,\n");
        printf("  re-run on a freshly power-cycled device as the very first\n");
        printf("  ItoMWr, and record the FPGA image timestamp printed above.\n");
    } else {
        printf("→ Mitigation UNBLOCKED #2. Look for the hypothesis matching\n");
        printf("  the active mitigation:\n");
        if (o.clflush_between)
            printf("    clflush_between → host-LLC M-state line was blocking IP/CA\n");
        if (o.flush_line)
            printf("    flush_line      → DCOH directory entry from #1 was stale\n");
        if (o.sleep_secs)
            printf("    sleep           → IP needs a timeout to self-clear\n");
    }

cleanup_tgen:
    tgen_close(&h);
cleanup_mem:
    munlock(base, buf_size);
    free(base);
    /* The verdict covers ItoMWr #1 and the setup only — #2 is diagnostic.
     * See the header comment. */
    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}
