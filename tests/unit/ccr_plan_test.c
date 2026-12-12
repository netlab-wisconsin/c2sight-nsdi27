/**
 * File: tests/unit/ccr_plan_test.c
 * Pins the matrix generator of
 * doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md section 4 against the
 * frozen list python/experiments/cxl_corner_pmon_refresh/coverage.csv.
 *
 * The properties that matter, each a way the campaign silently measures the
 * wrong thing:
 *   - exactly 84 demand cells, and every corner string distinct   (the ds's
 *     named arithmetic trap is 96: counting state I once per FLUSHER when I
 *     has no holder at all);
 *   - I appears 12 times, never 24, and always with holder "none";
 *   - each of the six opcodes appears exactly 14 times, each home 42;
 *   - the path label follows the holder, not the latency: holder LS -> 1,
 *     holder RS -> 3, no holder -> 2 (LS home) / 4 (RS home);
 *   - phase B is exactly the ds's first question plus its same-pool controls:
 *     12 cells, LS home, READS only;
 *   - 26 flush cells, d2h_bypass 0 on every one of them -- FD is "flush the
 *     device cache", NOT Device Bias, and a 1 there would arm the known
 *     host-crash condition;
 *   - the two cross-partition controls really do disagree between the seeded
 *     partition and the flushed one. A generator that "fixed" that asymmetry
 *     would delete the control.
 *   - a gate string names the gates that FAILED, and is "ok" when none did.
 * Pure: no hardware, no root, no counters.
 */
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/cxl_corner_pmon_refresh/ccr_plan.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); \
                    printf(__VA_ARGS__); printf("\n"); }                \
    } while (0)

int main(void)
{
    ccr_cell_t c[CCR_N_DEMAND];
    int n = ccr_plan_demand(c, CCR_N_DEMAND);
    CHECK(n == CCR_N_DEMAND, "demand n = %d, want %d", n, CCR_N_DEMAND);

    /* A short buffer must be REFUSED, not truncated: a silently short sweep
     * looks exactly like a finished one. */
    CHECK(ccr_plan_demand(c, CCR_N_DEMAND - 1) == -1, "short buffer accepted");

    int nI = 0, nB = 0;
    int per_op[CCR_OP_N] = { 0 };
    int per_home[2] = { 0, 0 };
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < i; j++)
            CHECK(strcmp(c[i].corner, c[j].corner) != 0,
                  "duplicate corner %s at %d and %d", c[i].corner, i, j);
        per_op[c[i].op]++;
        per_home[c[i].home]++;
        if (c[i].state == CCR_ST_I) {
            nI++;
            CHECK(c[i].holder == CCR_HOLD_NONE,
                  "%s: state I with a holder", c[i].corner);
            CHECK(c[i].path == (c[i].home == CCR_HOME_LS ? 2 : 4),
                  "%s: path %d", c[i].corner, c[i].path);
        } else {
            CHECK(c[i].holder != CCR_HOLD_NONE,
                  "%s: state %s with no holder", c[i].corner,
                  ccr_state_name(c[i].state));
            CHECK(c[i].path == (c[i].holder == CCR_HOLD_LS ? 1 : 3),
                  "%s: path %d", c[i].corner, c[i].path);
        }
        if (c[i].phase == 'B') {
            nB++;
            CHECK(c[i].home == CCR_HOME_LS && !ccr_op_is_write(c[i].op),
                  "%s in phase B", c[i].corner);
        }
    }
    CHECK(nI == 12, "state I appears %d times, want 12 (24 = the ds's trap)", nI);
    CHECK(nB == 12, "phase B has %d cells, want 12", nB);
    /* B and C partition the matrix: ds section 4 has C run "the OTHER 72", and
     * B's results reused rather than measured twice. */
    CHECK(n - nB == 72, "phase C would be %d cells, want 72", n - nB);
    for (int o = 0; o < CCR_OP_N; o++)
        CHECK(per_op[o] == 14, "opcode %s appears %d times, want 14",
              ccr_op_name((ccr_op_t)o), per_op[o]);
    CHECK(per_home[0] == 42 && per_home[1] == 42,
          "home split %d/%d, want 42/42", per_home[0], per_home[1]);

    /* Spot-check the frozen corner strings at the four group boundaries. */
    CHECK(strcmp(c[0].corner,  "S1.S1_M.CXL_R-nc") == 0, "c[0] = %s", c[0].corner);
    CHECK(strcmp(c[36].corner, "S1.S0_I.CXL_R-nc") == 0, "c[36] = %s", c[36].corner);
    CHECK(strcmp(c[42].corner, "S0.S1_M.CXL_R-nc") == 0, "c[42] = %s", c[42].corner);
    CHECK(strcmp(c[78].corner, "S0.S0_I.CXL_R-nc") == 0, "c[78] = %s", c[78].corner);
    CHECK(strcmp(c[0].cell_id, "D001") == 0, "cell_id = %s", c[0].cell_id);

    /* Parsers must FAIL on an unknown key, never fall through to a default. */
    ccr_op_t o;
    ccr_state_t st;
    CHECK(ccr_op_parse("RdOwnNoData", &o) == 0 && o == CCR_OP_RDOWNNODATA,
          "op parse by protocol name");
    CHECK(ccr_op_parse("CXL_W-nc_push", &o) == 0 && o == CCR_OP_ITOMWR,
          "op parse by corner suffix");
    CHECK(ccr_op_parse("RdOwnData", &o) == -1, "unknown opcode accepted");
    CHECK(ccr_state_parse("S", &st) == 0 && st == CCR_ST_S, "state parse");
    CHECK(ccr_state_parse("F", &st) == -1, "unknown state accepted");

    /* ---- the flush matrix ---------------------------------------------- */
    ccr_flush_cell_t f[CCR_N_FLUSH];
    int m = ccr_plan_flush(f, CCR_N_FLUSH);
    CHECK(m == CCR_N_FLUSH, "flush n = %d, want %d", m, CCR_N_FLUSH);
    CHECK(ccr_plan_flush(f, CCR_N_FLUSH - 1) == -1, "short flush buffer accepted");

    int nx = 0, nline = 0, nfh = 0, nfd = 0;
    for (int i = 0; i < m; i++) {
        CHECK(f[i].d2h_bypass == 0,
              "%s has d2h_bypass = 1 -- phase F is Host Bias, FD is not "
              "Device Bias", f[i].cell_id);
        if (f[i].flush == CCR_FL_LINE) nline++;
        if (f[i].flush == CCR_FL_HOST) nfh++;
        if (f[i].flush == CCR_FL_DEV)  nfd++;
        if (strcmp(f[i].role, "cross_partition_control") == 0) {
            nx++;
            CHECK(f[i].seed_part != f[i].expect_part,
                  "%s: a cross-partition control whose two partitions agree "
                  "is not a control", f[i].cell_id);
        }
        /* An addressed flush of an HDM line MUST carry Target-HDM. */
        if (f[i].flush == CCR_FL_LINE && f[i].seed_part == CCR_PART_HDM_HB)
            CHECK(f[i].flush_target_hdm == 1,
                  "%s: HDM line flush without Target-HDM", f[i].cell_id);
        /* The two bulk commands are addressless. */
        if (f[i].flush != CCR_FL_LINE)
            CHECK(f[i].flush_target_hdm == 0,
                  "%s: a bulk flush carrying Target-HDM", f[i].cell_id);
    }
    CHECK(nline == 12 && nfh == 9 && nfd == 5,
          "flush split line/FH/FD = %d/%d/%d, want 12/9/5", nline, nfh, nfd);
    CHECK(nx == 2, "%d cross-partition controls, want 2", nx);
    CHECK(strcmp(f[0].cell_id, "F001") == 0, "flush cell_id = %s", f[0].cell_id);

    /* ---- gates ---------------------------------------------------------- */
    char b[128];
    CHECK(strcmp(ccr_gate_str(0, b, sizeof(b)), "ok") == 0, "gate_str(0) = %s", b);
    ccr_gate_str(CCR_G_STATE_DATA | CCR_G_TAIL, b, sizeof(b));
    CHECK(strstr(b, "G_STATE_DATA") && strstr(b, "G_TAIL"), "gate_str = %s", b);
    CHECK(strcmp(ccr_gate_name(CCR_G_POSITIVE), "G_POSITIVE") == 0, "gate name");
    CHECK(strcmp(ccr_gate_name(0x3), "?") == 0, "two bits named as one gate");

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
