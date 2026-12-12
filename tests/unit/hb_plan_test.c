/**
 * File: tests/unit/hb_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the HitMe bw-lat experiment, held to account on a laptop:
 *   the FROZEN result.csv schema (a header and a row writer that drift are how
 *   a reducer reads the wrong column and every number after it is off by one
 *   field with no diagnostic), the gate encoding, the placement arithmetic,
 *   and the pressure permutation's full-cycle property.
 *
 *   No root, no FPGA, no MSR. Part of `make check`.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/hitme_bwlat/hb_plan.h"
#include "../../src/experiments/hitme_bwlat/hb_pool.h"
#include "../../src/experiments/hitme_bwlat/hb_press.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); fails++; } } while (0)

/* ---- 1. the schema ------------------------------------------------------ */
static void t_schema(void)
{
    CHECK(hb_csv_ncol(HB_CSV_HEADER) == HB_CSV_NCOL,
          "header has %d columns, HB_CSV_NCOL says %d",
          hb_csv_ncol(HB_CSV_HEADER), HB_CSV_NCOL);

    hb_cell_t c;
    memset(&c, 0, sizeof c);
    c.run_id = "R"; c.git_sha = "G"; c.host_id = "H"; c.boot_id = "B";
    c.mapping_epoch = "M"; c.logical_cell_id = "L"; c.cell_id = "C";
    c.probe_requester = "s1_core:36"; c.probe_estimator = "host_tsc_load";
    c.pressure_cha_weight_id = "cha15"; c.pressure_imc_weight_id = "0:1;2:1";
    c.probe_batch_id = "b0"; c.pressure_topology_id = "t";
    c.pressure_target_frac = "unpaced"; c.imc_cas_vector = "0:1;2:1";
    c.device_hint = "-";
    c.probe_path = HB_PATH_INTERC;

    char *buf = NULL; size_t cap = 0;
    FILE *f = open_memstream(&buf, &cap);
    CHECK(f != NULL, "open_memstream");
    if (!f) return;
    hb_sample_t s; memset(&s, 0, sizeof s);
    hb_csv_row(f, &c, &s);
    fclose(f);
    CHECK(hb_csv_ncol(buf) == HB_CSV_NCOL,
          "a row has %d columns, the header has %d", hb_csv_ncol(buf), HB_CSV_NCOL);
    /* the row must not contain a stray comma inside a field */
    CHECK(strchr(buf, '\n') == buf + strlen(buf) - 1, "row is not one line");
    free(buf);
}

/* ---- 2. the gate encoding ----------------------------------------------- */
static void t_gates(void)
{
    /* A row is admitted only when every gate REQUIRED for its path passed --
     * and the writer computes that itself, so a caller cannot admit a row
     * whose gates failed. */
    uint32_t gc = hb_required_gates(HB_PATH_INTERC);
    uint32_t gd = hb_required_gates(HB_PATH_INTERCD);
    CHECK((gc & HB_G_INTERC_LOCAL) != 0, "InterC must require G_INTERC_LOCAL");
    CHECK((gc & HB_G_INTERCD_CACHE) == 0, "InterC must NOT require the DCOH gate");
    CHECK((gd & HB_G_INTERCD_CACHE) != 0, "InterCD must require the DCOH gate");
    CHECK((gd & HB_G_INTERC_LOCAL) == 0, "InterCD must NOT require the local gate");
    for (uint32_t b = HB_G_PROBE_HIT; b <= HB_G_FREQ; b <<= 1)
        if (b != HB_G_INTERC_LOCAL && b != HB_G_INTERCD_CACHE)
            CHECK((gc & b) && (gd & b), "gate 0x%x must be required of both paths", b);

    char buf[256];
    hb_gates_failed_str(HB_G_ALL_MASK, hb_required_gates(HB_PATH_INTERC),
                        buf, sizeof buf);
    CHECK(strcmp(buf, "-") == 0, "all-pass must print '-', got '%s'", buf);
    hb_gates_failed_str(HB_G_ALL_MASK & ~HB_G_PRESS_HIT,
                        hb_required_gates(HB_PATH_INTERC), buf, sizeof buf);
    CHECK(strstr(buf, "press_hit") != NULL, "a failed gate must be named, got '%s'", buf);

    /* admitted must be 0 when a required gate is missing, and 1 when all are */
    hb_cell_t c; memset(&c, 0, sizeof c);
    c.run_id = c.git_sha = c.host_id = c.boot_id = c.mapping_epoch = "x";
    c.logical_cell_id = c.cell_id = c.probe_requester = c.probe_estimator = "x";
    c.pressure_cha_weight_id = c.pressure_imc_weight_id = "x";
    c.probe_batch_id = c.pressure_topology_id = c.pressure_target_frac = "x";
    c.imc_cas_vector = c.device_hint = "x";
    c.probe_path = HB_PATH_INTERC;
    hb_sample_t s; memset(&s, 0, sizeof s);
    for (int pass = 0; pass < 2; pass++) {
        c.gates_passed = pass ? hb_required_gates(HB_PATH_INTERC)
                              : (hb_required_gates(HB_PATH_INTERC) & ~HB_G_FREQ);
        char *b = NULL; size_t n = 0;
        FILE *f = open_memstream(&b, &n);
        hb_csv_row(f, &c, &s);
        fclose(f);
        char *last = strrchr(b, ',');
        CHECK(last && last[1] == (pass ? '1' : '0'),
              "admitted must be %d when %s", pass, pass ? "all pass" : "one fails");
        free(b);
    }
}

/* ---- 3. the measured PA -> iMC box function ----------------------------- */
static void t_imc(void)
{
    /* box_bit1 = PA[8]^PA[14]^PA[22]; box_bit2 = PA[8]^PA[11]^PA[17]^PA[25];
     * box_bit0 is always 0, so only the even boxes exist. */
    CHECK(hb_pool_imc_box(0) == 0, "PA 0 -> box 0");
    CHECK(hb_pool_imc_box(1ULL << 8) == 6, "PA[8] flips BOTH box bits");
    CHECK(hb_pool_imc_box(1ULL << 14) == 2, "PA[14] flips box bit 1 only");
    CHECK(hb_pool_imc_box(1ULL << 11) == 4, "PA[11] flips box bit 2 only");
    CHECK(hb_pool_imc_box((1ULL << 14) | (1ULL << 22)) == 0, "two bit-1 terms cancel");
    for (int i = 0; i < 4096; i++) {
        uint64_t pa = ((uint64_t)i * 0x9E3779B97F4A7C15ULL) & ~63ULL;
        int b = hb_pool_imc_box(pa);
        CHECK((b & 1) == 0, "box %d is odd; only 0/2/4/6 exist", b);
        CHECK(b >= 0 && b <= 6, "box %d out of range", b);
    }

    /* the reachability half: a CHA reaches only two of the four controllers,
     * and a diff-CHA from the other half can never balance against it. */
    CHECK(hb_pool_cha_half(0) == 0 && hb_pool_cha_half(15) == 0, "0..15 is half 0");
    CHECK(hb_pool_cha_half(16) == 1 && hb_pool_cha_half(31) == 1, "16..31 is half 1");
    CHECK(hb_pool_diff_cha_ok(15, 0), "15 and 0 share a half");
    CHECK(!hb_pool_diff_cha_ok(15, 16), "15 and 16 do NOT share a half");
    CHECK(!hb_pool_diff_cha_ok(15, 15), "a CHA is not its own diff-CHA");
}

/* ---- 4. pool selection over a synthetic map ----------------------------- */
static void t_pool(void)
{
    plat_addr_map_t m;
    plat_addr_map_init(&m);
    m.base_pa = 0x480000000ULL;
    m.base_cha = 0;
    m.linear = 1;
    m.set_lo = 6; m.set_hi = 16;
    /* a simple invertible low table: delta[b] = b - 5, so five bits reach the
     * 32 slices and every other bit is slice-neutral. */
    for (int b = 6; b <= 29; b++) m.delta[b] = (b - 5) & 31;

    CHECK(hb_pool_set_half(&m, m.base_pa) == 0, "set half of the base is 0");
    CHECK(hb_pool_set_half(&m, m.base_pa + (1ULL << 16)) == 1,
          "PA[16] selects the other set half");

    plat_addr_map_t bad = m;
    bad.set_lo = bad.set_hi = 0;
    CHECK(hb_pool_set_half(&bad, m.base_pa) == -1,
          "an unverified set range must REFUSE, never guess PA[16:6]");

    hb_pool_t p;
    CHECK(hb_pool_init(&p, 4096) == 0, "pool init");
    int boxes[2] = { 0, 2 };
    size_t got = hb_pool_fill_balanced(&p, &m, (void *)0x1000, m.base_pa,
                                       64ULL << 20, /*cha*/0, /*half*/0, 256,
                                       boxes, 2, 512, NULL, 0);
    CHECK(got == 512, "balanced fill got %zu of 512", got);

    hb_pool_audit_t a;
    hb_pool_audit(&p, &m, 0, 0, &a);
    CHECK(a.n_cha_ok == p.n, "every line must home to the requested CHA (%zu/%zu)",
          a.n_cha_ok, p.n);
    CHECK(a.n_half_ok == p.n, "every line must be in the requested set half");
    CHECK(a.box_count[0] == a.box_count[2],
          "the two boxes must be balanced: %zu vs %zu", a.box_count[0], a.box_count[2]);
    CHECK(a.box_imbalance < 1e-9, "imbalance %.6f", a.box_imbalance);

    char v[64];
    hb_pool_box_vector(&a, v, sizeof v);
    CHECK(strcmp(v, "0:256;2:256") == 0, "box vector '%s'", v);

    /* one-shot hand-out: a bank is never rewound, so the cursor only moves
     * forward and two banks never share a line. */
    size_t cur = 0;
    void *v1[8], *v2[8]; uint64_t p1[8], p2[8];
    CHECK(hb_pool_take(&p, &cur, 8, v1, p1) == 8, "take 1");
    CHECK(hb_pool_take(&p, &cur, 8, v2, p2) == 8, "take 2");
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            CHECK(p1[i] != p2[j], "two banks share PA 0x%llx",
                  (unsigned long long)p1[i]);
    hb_pool_free(&p);
}

/* ---- 5. the pressure permutation is a FULL cycle ------------------------ */
static void t_perm(void)
{
    /* A stream that revisited a subset would make a shard effectively smaller
     * than the manifest says it is, and the turnover rate would be attributed
     * to the wrong number of lines. */
    for (size_t n = 1; n <= 200; n++) {
        char *seen = calloc(n, 1);
        CHECK(seen != NULL, "calloc");
        if (!seen) return;
        for (size_t k = 0; k < n; k++) {
            size_t i = hb_press_perm_at(0xDEADBEEFULL + n, n, k);
            CHECK(i < n, "index %zu out of range for n=%zu", i, n);
            if (i < n) seen[i]++;
        }
        for (size_t i = 0; i < n; i++)
            CHECK(seen[i] == 1, "n=%zu index %zu visited %d times", n, i, seen[i]);
        free(seen);
    }
    /* the two halves of a pair must NOT walk the same order */
    int same = 1;
    for (size_t k = 0; k < 64; k++)
        if (hb_press_perm_at(1, 64, k) != hb_press_perm_at(2, 64, k)) { same = 0; break; }
    CHECK(!same, "two seeds produced the same permutation");
}

int main(void)
{
    t_schema();
    t_gates();
    t_imc();
    t_pool();
    t_perm();
    if (fails) { printf("hb_plan_test: %d FAILURE(S)\n", fails); return 1; }
    printf("hb_plan_test: all checks passed\n");
    return 0;
}
