/**
 * File: tests/smoke/tgen_matrix_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   Sweeps every safe TGEN hint type once and reports whether each
 *   completes, errors out, or hangs. Used to localize a DCOH "no response"
 *   failure: if only WR_OWNED hangs, the issue is on the cacheable-write
 *   path; if everything past the first request hangs, the IP wedges
 *   globally; if reads pass and writes fail, it's specifically the write
 *   data path; etc.
 *
 *   Each test case uses a fresh phys page so that DCOH state from one
 *   case can't pin the next. A timeout in tgen_run leaves the FSM in
 *   TASK_DONE/ERROR — we issue a soft-reset between cases (default behavior
 *   of tgen_run via skip_reset=0).
 *
 *   PASS CRITERION (exit code, not eyeball):
 *     zero ERROR outcomes, zero TIMEOUT (hang) outcomes, and at least one
 *     case actually ran. RECOVERED still counts as a pass, because the case
 *     itself worked once the IP was cleared — the summary line keeps the
 *     distinction visible.
 *
 *     "At least one case ran" is not pedantry: `--case NOSUCHNAME`, or
 *     `--case EXT_FLUSH_HOST` without --include-dangerous, skips every row
 *     and would otherwise exit 0 having tested nothing.
 *
 *   FLUSH_HOST and FLUSH_DEV are intentionally NOT exercised: per
 *   host_guide.md §4.2, FLUSH_HOST stalls all AXI ports until it
 *   completes and is known to hang indefinitely on a wedged IP. Add
 *   `--include-dangerous` if you want to risk them.
 *
 *   Usage:
 *     sudo ./bin/tgen_matrix_test <BDF> [--include-dangerous]
 *     e.g.  sudo ./bin/tgen_matrix_test 0000:bd:00.1
 *
 *   Must be run as root (pagemap + BAR mmap).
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

#define VALUE_PATTERN  0xBBBBBBBBBBBBBBBBULL

/* Per-case outcome. */
typedef enum {
    OUTCOME_PASS      = 0,
    OUTCOME_RECOVERED = 1,  /* hung first try, passed after CXL Reset */
    OUTCOME_ERROR     = 2,  /* SLVERR / DECERR / unexpected status */
    OUTCOME_TIMEOUT   = 3,  /* tgen_run returned without status (5s expired) */
    OUTCOME_SKIPPED   = 4,
} outcome_t;

static const char *outcome_str(outcome_t o)
{
    switch (o) {
    case OUTCOME_PASS:      return "PASS";
    case OUTCOME_RECOVERED: return "RECOVERED(after CXL Reset)";
    case OUTCOME_ERROR:     return "ERROR";
    case OUTCOME_TIMEOUT:   return "TIMEOUT(hang)";
    case OUTCOME_SKIPPED:   return "skipped";
    default:                return "???";
    }
}

typedef struct {
    const char *label;          /* short human name + D2H opcode hint  */
    uint8_t     hint4;          /* low 4 bits of TGEN_CACHE_HINT       */
    int         is_write;       /* selects tgen_run_write vs _read     */
    int         dangerous;      /* skipped unless --include-dangerous  */
} test_case_t;

/* Order matters: reads first (cheapest, least state), then writes that
 * leave the DCOH in M, then non-cacheable writes, then extended ops.
 * Each is a single 64 B request. */
static const test_case_t MATRIX[] = {
    /* Reads */
    { "RD_NC      (RdCurr)",            TGEN_HINT_RD_NC,           0, 0 },
    { "RD_SHARED  (RdShared)",          TGEN_HINT_RD_SHARED,       0, 0 },
    { "RD_OWNED   (RdOwn)",             TGEN_HINT_RD_OWNED,        0, 0 },

    /* Writes */
    { "WR_NC      (WOWrInvF)",          TGEN_HINT_WR_NC,           1, 0 },
    { "WR_OWNED   (RdOwnNoData)",       TGEN_HINT_WR_OWNED,        1, 0 },
    { "WR_NC_PUSH (ItoMWr)",            TGEN_HINT_WR_NC_PUSH,      1, 0 },

    /* Extended ops (no data beat) */
    { "EXT_BARRIER",                    TGEN_HINT_EXT_BARRIER,     1, 0 },
    { "EXT_FLUSH_LINE",                 TGEN_HINT_EXT_FLUSH_LINE,  1, 0 },

    /* These will stall on a wedged IP — opt in. */
    { "EXT_FLUSH_HOST  (DANGEROUS)",    TGEN_HINT_EXT_FLUSH_HOST,  1, 1 },
    { "EXT_FLUSH_DEV   (DANGEROUS)",    TGEN_HINT_EXT_FLUSH_DEV,   1, 1 },
};
static const size_t MATRIX_LEN = sizeof(MATRIX) / sizeof(MATRIX[0]);

/* Run one case. Returns outcome and copies through the resulting status. */
static outcome_t run_one(tgen_handle_t *h, const test_case_t *tc,
                         uint64_t phys, tgen_status_t *status_out)
{
    /* Pre-set to INVALID so that on a timeout (tgen_run returns without
     * writing *out) we can detect "no status was produced". */
    tgen_status_t status = TGEN_STATUS_INVALID;
    int rc;

    /* This sweep allocates a host-DRAM buffer (see alloc in main),
     * so target_hdm = 0. The matrix shape is identical to host-PA
     * cells in coh_test.c. */
    if (tc->is_write) {
        rc = tgen_run_write(h, phys, VALUE_PATTERN, /*dpat*/ 0,
                            /*times*/ 1, /*stride*/ 64, tc->hint4,
                            /*target_hdm=*/ 0, &status);
    } else {
        rc = tgen_run_read(h, phys, /*times*/ 1, /*stride*/ 64,
                           tc->hint4, /*target_hdm=*/ 0, &status);
    }

    *status_out = status;

    if (rc == 0 && status == TGEN_STATUS_SUCCESS)
        return OUTCOME_PASS;
    if (status == TGEN_STATUS_INVALID)
        return OUTCOME_TIMEOUT;
    return OUTCOME_ERROR;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr,
                "Usage: %s <BDF> [--include-dangerous] [--case <name>] "
                "[--cxl-reset-on-hang]\n",
                argv[0]);
        fprintf(stderr, "  --case <name>          Run only one case "
                "(matches case label prefix, e.g. WR_OWNED)\n");
        fprintf(stderr, "  --include-dangerous    Also exercise EXT_FLUSH_HOST/DEV\n");
        fprintf(stderr, "  --cxl-reset-on-hang    After each hang, issue CXL Reset "
                "(DVSEC Control 2 bit 2) via PF0 config space, then RETRY the\n"
                "                         hung case once. If the retry passes, "
                "the case is marked RECOVERED.\n");
        fprintf(stderr, "  --cxl-reset-on-start   Issue CXL Reset BEFORE the first case, "
                "so the matrix starts from a known-clean IP state.\n");
        fprintf(stderr, "  --pci-reset-on-hang    After each hang, issue Linux PCI "
                "reset (/sys/.../reset). Works without CAFU support.\n");
        fprintf(stderr, "  e.g. %s 0000:bd:00.1\n", argv[0]);
        return 1;
    }
    const char *bdf = argv[1];
    int include_dangerous = 0;
    int cxl_reset_on_hang = 0;
    int cxl_reset_on_start = 0;
    int pci_reset_on_hang = 0;
    const char *only_case = NULL;
    for (int a = 2; a < argc; a++) {
        if (strcmp(argv[a], "--include-dangerous") == 0) {
            include_dangerous = 1;
        } else if (strcmp(argv[a], "--cxl-reset-on-hang") == 0) {
            cxl_reset_on_hang = 1;
        } else if (strcmp(argv[a], "--cxl-reset-on-start") == 0) {
            cxl_reset_on_start = 1;
        } else if (strcmp(argv[a], "--pci-reset-on-hang") == 0) {
            pci_reset_on_hang = 1;
        } else if (strcmp(argv[a], "--case") == 0 && a + 1 < argc) {
            only_case = argv[++a];
        } else {
            fprintf(stderr, "unknown arg: %s\n", argv[a]);
            return 1;
        }
    }

    if (check_pcie_command(bdf) != 0) return 1;
    if (avmm_check_version(bdf) != 0) return 1;

    /* Allocate buf_pages pinned pages; one fresh page per test case. */
    const size_t page_size = 4096;
    const size_t buf_pages = MATRIX_LEN + 4;     /* a little headroom */
    const size_t buf_size  = page_size * buf_pages;

    uint64_t *base = aligned_alloc(page_size, buf_size);
    if (!base) { perror("aligned_alloc"); return 1; }
    memset(base, 0, buf_size);
    if (mlock(base, buf_size) != 0) {
        perror("mlock"); free(base); return 1;
    }

    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "tgen_open failed for BDF %s\n", bdf);
        munlock(base, buf_size); free(base); return 1;
    }

    /* Results buffer: one row per case, parallel to MATRIX[]. */
    outcome_t     outcomes[MATRIX_LEN];
    tgen_status_t statuses[MATRIX_LEN];
    uint64_t      phys_used[MATRIX_LEN];

    int consecutive_hangs = 0;

    printf("\n========= TGEN request-type matrix on %s =========\n", bdf);
    if (!include_dangerous)
        printf("(EXT_FLUSH_HOST / EXT_FLUSH_DEV skipped; pass "
               "--include-dangerous to enable.)\n");

    if (cxl_reset_on_start) {
        printf("\n[start] issuing CXL Reset to land in a known-clean IP state...\n");
        int crc = tgen_cxl_reset(&h, /*timeout_ms=*/2000);
        if (crc == 0)       printf("[start] CXL Reset Complete\n");
        else if (crc == -1) printf("[start] CXL Reset reported ERROR — continuing anyway\n");
        else if (crc == -2) printf("[start] CXL Reset timed out — continuing anyway\n");
        else                printf("[start] CXL Reset plumbing failed (rc=%d) — continuing anyway\n", crc);
    }
    printf("\n");

    for (size_t i = 0; i < MATRIX_LEN; i++) {
        const test_case_t *tc = &MATRIX[i];

        if (only_case && strncmp(tc->label, only_case, strlen(only_case)) != 0) {
            outcomes[i] = OUTCOME_SKIPPED;
            statuses[i] = TGEN_STATUS_INVALID;
            phys_used[i] = 0;
            continue;
        }

        if (tc->dangerous && !include_dangerous) {
            outcomes[i] = OUTCOME_SKIPPED;
            statuses[i] = TGEN_STATUS_INVALID;
            phys_used[i] = 0;
            printf("[%02zu] %-32s  %s\n", i, tc->label, outcome_str(OUTCOME_SKIPPED));
            continue;
        }

        /* Pick a fresh page so prior DCOH state can't pin this case's
         * address. Skip the first page in case kernel does something
         * special there (highest-frequency pollution risk). */
        uint64_t *arr = (uint64_t *)((char *)base + (i + 1) * page_size);
        for (int k = 0; k < 8; k++) arr[k] = 0; /* fault & touch */
        _mm_clflush(arr);
        _mm_mfence();

        uintptr_t phys = virt_to_phys(arr);
        if (phys == 0) {
            fprintf(stderr, "[%02zu] virt_to_phys failed — running as root?\n", i);
            outcomes[i] = OUTCOME_ERROR;
            statuses[i] = TGEN_STATUS_INVALID;
            phys_used[i] = 0;
            continue;
        }

        printf("[%02zu] %-32s  phys=0x%012lx  ... ",
               i, tc->label, (unsigned long)phys);
        fflush(stdout);

        outcomes[i] = run_one(&h, tc, (uint64_t)phys, &statuses[i]);
        phys_used[i] = phys;

        printf("%s", outcome_str(outcomes[i]));
        if (outcomes[i] == OUTCOME_ERROR)
            printf(" (status=%s)", tgen_status_str(statuses[i]));
        printf("\n");

        if (outcomes[i] == OUTCOME_TIMEOUT) {
            consecutive_hangs++;
            printf("     ^ hang — attempting soft reset before next case\n");
            (void)tgen_reset(&h);

            int cxl_rc = -3;  /* assume "not run" unless requested */
            if (cxl_reset_on_hang) {
                printf("     ^ also issuing CXL Reset via DVSEC Control 2\n");
                cxl_rc = tgen_cxl_reset(&h, /*timeout_ms=*/2000);
                if (cxl_rc == 0)       printf("     ^ CXL Reset Complete\n");
                else if (cxl_rc == -1) printf("     ^ CXL Reset reported ERROR\n");
                else if (cxl_rc == -2) printf("     ^ CXL Reset timed out (no Complete/Error)\n");
                else                   printf("     ^ CXL Reset plumbing failed (rc=%d)\n", cxl_rc);
            }
            if (pci_reset_on_hang) {
                printf("     ^ also issuing Linux PCI reset on PF0\n");
                int prc = tgen_pci_reset(&h, /*pf0=*/1);
                if (prc == 0)       printf("     ^ PCI reset issued; BAR2 re-mapped\n");
                else if (prc == -1) printf("     ^ PCI reset write failed (errno set)\n");
                else                printf("     ^ PCI reset issued but BAR2 reopen failed\n");
            }

            /* If CXL Reset succeeded, retry this case once on a fresh page
             * (the headroom past MATRIX_LEN guarantees we don't collide
             * with any pristine case page). A retry that PASSes promotes
             * the outcome to RECOVERED so the summary distinguishes
             * "case + IP both bad" from "case OK once IP was cleared". */
            if (cxl_reset_on_hang && cxl_rc == 0) {
                size_t retry_page = MATRIX_LEN + 1 + (i % 3);
                uint64_t *retry_arr =
                    (uint64_t *)((char *)base + retry_page * page_size);
                for (int k = 0; k < 8; k++) retry_arr[k] = 0;
                _mm_clflush(retry_arr);
                _mm_mfence();
                uintptr_t retry_phys = virt_to_phys(retry_arr);
                if (retry_phys != 0) {
                    printf("     ^ retrying %s on fresh page phys=0x%012lx ...\n",
                           tc->label, (unsigned long)retry_phys);
                    tgen_status_t retry_st = TGEN_STATUS_INVALID;
                    outcome_t retry_oc =
                        run_one(&h, tc, (uint64_t)retry_phys, &retry_st);
                    if (retry_oc == OUTCOME_PASS) {
                        printf("     ^ RECOVERED — case PASSed after CXL Reset\n");
                        outcomes[i]  = OUTCOME_RECOVERED;
                        statuses[i]  = retry_st;
                        phys_used[i] = retry_phys;
                        consecutive_hangs = 0;
                    } else if (retry_oc == OUTCOME_TIMEOUT) {
                        printf("     ^ still hung after CXL Reset — IP wedge "
                               "deeper than CXL Reset can clear\n");
                        (void)tgen_reset(&h);
                        /* keep TIMEOUT outcome and the consecutive_hangs count */
                    } else {
                        printf("     ^ retry returned %s — keeping original "
                               "TIMEOUT outcome\n", outcome_str(retry_oc));
                    }
                }
            }

            if (consecutive_hangs >= 3) {
                printf("     ^ 3 consecutive hangs; aborting matrix early. "
                       "The IP is probably wedged.\n");
                /* Mark the rest as skipped so the summary is honest. */
                for (size_t j = i + 1; j < MATRIX_LEN; j++) {
                    outcomes[j] = OUTCOME_SKIPPED;
                    statuses[j] = TGEN_STATUS_INVALID;
                    phys_used[j] = 0;
                }
                break;
            }
        } else {
            consecutive_hangs = 0;
        }
    }

    /* Summary table. */
    printf("\n========= Summary =========\n");
    printf("  %-32s  %-13s  %s\n", "case", "result", "notes");
    printf("  %-32s  %-13s  %s\n",
           "--------------------------------", "-------------",
           "---------------------------");
    int pass=0, rec=0, err=0, hang=0, skip=0;
    for (size_t i = 0; i < MATRIX_LEN; i++) {
        const char *note = "";
        char nbuf[64] = {0};
        if (outcomes[i] == OUTCOME_ERROR) {
            snprintf(nbuf, sizeof(nbuf), "%s", tgen_status_str(statuses[i]));
            note = nbuf;
        } else if ((outcomes[i] == OUTCOME_PASS ||
                    outcomes[i] == OUTCOME_RECOVERED) && phys_used[i]) {
            snprintf(nbuf, sizeof(nbuf), "phys=0x%012lx",
                     (unsigned long)phys_used[i]);
            note = nbuf;
        }
        printf("  %-32s  %-26s  %s\n",
               MATRIX[i].label, outcome_str(outcomes[i]), note);
        switch (outcomes[i]) {
            case OUTCOME_PASS:      pass++; break;
            case OUTCOME_RECOVERED: rec++;  break;
            case OUTCOME_ERROR:     err++;  break;
            case OUTCOME_TIMEOUT:   hang++; break;
            case OUTCOME_SKIPPED:   skip++; break;
        }
    }
    printf("\n  totals: PASS=%d RECOVERED=%d ERROR=%d HANG=%d SKIP=%d  (of %zu)\n",
           pass, rec, err, hang, skip, MATRIX_LEN);

    tgen_close(&h);
    munlock(base, buf_size);
    free(base);

    /* --- the criterion -------------------------------------------------- */
    int fails = 0;
    if (err > 0) {
        fprintf(stderr, "FAIL: expected 0 ERROR cases, got %d (see the "
                "summary's status column)\n", err);
        fails++;
    }
    if (hang > 0) {
        fprintf(stderr, "FAIL: expected 0 TIMEOUT(hang) cases, got %d — the "
                "DCOH stopped responding on that request type\n", hang);
        fails++;
    }
    if (pass + rec + err + hang == 0) {
        fprintf(stderr, "FAIL: expected at least 1 case to run, got %d "
                "(every row skipped — check --case / --include-dangerous)\n",
                pass + rec + err + hang);
        fails++;
    }

    /* Non-zero exit if anything didn't pass (so CI / scripts can chain). */
    printf("%s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
