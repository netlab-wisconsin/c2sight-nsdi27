/**
 * File: tests/unit/hhb_plan_test.c
 * Pins the matrix generator of
 * doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md section 4
 * against the figure it has to feed,
 * doc/writing/plots/_archive/breakdown/hdm_host_bias.
 *
 * The properties that matter, each a way the refresh silently measures
 * something the figure cannot use:
 *   - exactly 28 demand corners, 7 holders x 4 opcodes, every case distinct.
 *     I HAS NO HOLDER, so it contributes four rows and not eight;
 *   - the nine plotted cases are EXACTLY source_selection.py's PLOTTED list.
 *     A case string that drifts from that list unjoins the figure from its
 *     own data, and the join is by case, never by date;
 *   - every HDM cell carries target_hdm = 1 and every host-DRAM positive
 *     carries 0. Misdriving that bit wedges the DCOH past every software
 *     reset, so it is generated, never inferred;
 *   - the main matrix is write_mode `plain` throughout, and `legacy_fenced`
 *     exists only on the four twins. A reducer that mixes the two is
 *     comparing two different completion boundaries;
 *   - the RS holders are `held` and nothing else is; the rsf ladder carries
 *     the other three histories over a host-cache-I line, because host cache
 *     I is not "the RSF has no entry";
 *   - phase B is the ds's four questions plus their SAME-opcode twins, and
 *     the host-DRAM positives, because a zero on the HDM side means nothing
 *     until the positives have fired in the same run.
 * Pure: no hardware, no root, no counters.
 */
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/hdm_host_bias_breakdown_refresh/hhb_plan.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); \
                    printf(__VA_ARGS__); printf("\n"); }                \
    } while (0)

/* source_selection.py PLOTTED, copied so a divergence is a test failure. */
static const char *PLOTTED[9] = {
    "HDM.S0_I.CXL_R-nc",      "HDM.S1_E.CXL_R-nc",      "HDM.S1_M.CXL_R-nc",
    "HDM.S0_E.CXL_R-nc",      "HDM.S0_M.CXL_R-nc",      "HDM.S0_S.CXL_R-shared",
    "HDM.S0_M.CXL_R-shared",  "HDM.S0_M.CXL_W-nc_push", "HDM.S0_M.CXL_W-nc",
};

int main(void)
{
    hhb_cell_t c[HHB_N_CELLS];
    CHECK(hhb_plan(c, HHB_N_CELLS - 1) == -1, "a short buffer must be refused");
    int n = hhb_plan(c, HHB_N_CELLS);
    CHECK(n == HHB_N_CELLS, "planned %d cells, want %d", n, HHB_N_CELLS);

    int demand = 0, plotted = 0, fenced = 0, held = 0, phase_b = 0, pos = 0;
    for (int i = 0; i < n; i++) {
        CHECK(c[i].idx == i, "%s idx %d", c[i].cell_id, c[i].idx);
        for (int j = 0; j < i; j++)
            CHECK(strcmp(c[i].cell_id, c[j].cell_id) != 0,
                  "duplicate cell id %s", c[i].cell_id);
        if (c[i].kind == HHB_KIND_DEMAND) demand++;
        if (c[i].plotted) plotted++;
        if (c[i].write_mode == HHB_WR_FENCED) {
            fenced++;
            CHECK(c[i].kind == HHB_KIND_FENCED, "%s is fenced but not a twin",
                  c[i].cell_id);
            CHECK(ccr_op_is_write(c[i].op), "%s fences a read", c[i].cell_id);
        }
        if (c[i].rsf_history == HHB_RSF_HELD) {
            held++;
            CHECK(c[i].holder == CCR_HOLD_RS, "%s is `held` without an RS holder",
                  c[i].cell_id);
        }
        if (c[i].phase == 'B') phase_b++;
        if (c[i].kind == HHB_KIND_POSITIVE) {
            pos++;
            CHECK(c[i].target_hdm == 0, "%s is a host-DRAM control with "
                  "target_hdm=1", c[i].cell_id);
            CHECK(strcmp(c[i].home, "HDM") != 0, "%s homes on HDM", c[i].cell_id);
        } else {
            CHECK(c[i].target_hdm == 1, "%s must set target_hdm", c[i].cell_id);
            CHECK(strcmp(c[i].home, "HDM") == 0, "%s must home on HDM",
                  c[i].cell_id);
        }
        if (c[i].kind == HHB_KIND_DEMAND || c[i].kind == HHB_KIND_RSF)
            CHECK(c[i].write_mode == HHB_WR_PLAIN,
                  "%s is a main-matrix cell and must be plain", c[i].cell_id);
        /* a read's boundary is the R response, a write's is B */
        CHECK(strcmp(hhb_scope_name(&c[i]),
                     (ccr_op_is_write(c[i].op) || c[i].kind == HHB_KIND_FLUSH)
                     ? "cafu_b" : "cafu_r") == 0,
              "%s scope %s", c[i].cell_id, hhb_scope_name(&c[i]));
    }
    CHECK(demand == HHB_N_DEMAND, "%d demand cells", demand);
    CHECK(plotted == HHB_N_PLOTTED, "%d plotted cells", plotted);
    CHECK(fenced == HHB_N_FENCED, "%d fenced twins", fenced);
    CHECK(pos == HHB_N_POS, "%d positives", pos);
    /* 12 demand rows have an RS holder, plus 2 positives and 2 fenced twins */
    CHECK(held == 12 + 2 + 2, "%d `held` cells", held);
    /* the ds's phase B: 7 HDM questions + the 4 positives */
    CHECK(phase_b == 7 + HHB_N_POS, "%d phase-B cells", phase_b);

    /* every plotted case is in the figure's list, and every figure bar has a
     * cell -- both directions, because either gap breaks the promotion. */
    for (int p = 0; p < 9; p++) {
        int hit = 0;
        for (int i = 0; i < n; i++)
            if (c[i].kind == HHB_KIND_DEMAND && !strcmp(c[i].kase, PLOTTED[p])) {
                hit++;
                CHECK(c[i].plotted, "%s is a figure bar but not marked",
                      c[i].kase);
                CHECK(c[i].figure_bar[0], "%s has no bar name", c[i].kase);
            }
        CHECK(hit == 1, "figure case %s appears %d times", PLOTTED[p], hit);
    }
    for (int i = 0; i < n; i++) {
        if (!c[i].plotted) continue;
        int known = 0;
        for (int p = 0; p < 9; p++) known += !strcmp(c[i].kase, PLOTTED[p]);
        CHECK(known == 1, "%s is marked plotted but is not a figure bar",
              c[i].kase);
    }

    /* the four demand opcodes, seven times each */
    for (int o = 0; o < 4; o++) {
        int k = 0;
        for (int i = 0; i < n; i++)
            if (c[i].kind == HHB_KIND_DEMAND && c[i].op == HHB_OPS[o]) k++;
        CHECK(k == 7, "opcode %s appears %d times in the demand matrix",
              ccr_op_name(HHB_OPS[o]), k);
    }
    /* I has no holder and is not counted twice */
    int i_rows = 0;
    for (int i = 0; i < n; i++)
        if (c[i].kind == HHB_KIND_DEMAND && c[i].state == CCR_ST_I) {
            i_rows++;
            CHECK(c[i].holder == CCR_HOLD_NONE, "%s: I with a holder",
                  c[i].cell_id);
        }
    CHECK(i_rows == 4, "state I has %d demand rows, want 4", i_rows);

    /* the spellings a CSV consumer parses back */
    hhb_rsf_t r;
    hhb_wr_t w;
    CHECK(hhb_rsf_parse("silent_evict", &r) == 0 && r == HHB_RSF_SILENT, "rsf parse");
    CHECK(hhb_rsf_parse("nonsense", &r) == -1, "unknown rsf must fail, not default");
    CHECK(hhb_wr_parse("legacy_fenced", &w) == 0 && w == HHB_WR_FENCED, "wr parse");
    CHECK(hhb_wr_parse("fenced", &w) == -1, "unknown write mode must fail");

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
