#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../src/experiments/home_interference/hi_plan.h"

int main(void)
{
    hi_plan_cfg_t cfg = {0};
    cfg.groups_mask   = 0x7f;                       /* the original 7 */
    double vt[] = {0, 10};   cfg.victim_targets = vt; cfg.nvictim = 2;
    double it[] = {1, 4, -1}; cfg.interf_targets = it; cfg.ninterf = 3;
    cfg.reps = 3;

    static hi_cell_t cells[512];
    int n = hi_plan_cells(&cfg, cells, 512);
    /* per rep x vt: 1(none) + 4 paced x 3 + 2 ahead = 15; total 15*2*3 = 90 */
    assert(n == 90);
    assert(cells[0].group == HI_G_NONE && cells[0].interf_target == 0);
    assert(cells[1].group == HI_G_UNREL_RD && cells[1].interf_target == 1);
    assert(cells[13].group == HI_G_AHEAD_RD && cells[13].interf_target == -2);
    for (int i = 0; i < n; i++) assert(cells[i].cell_seq == i);
    assert(strcmp(HI_GROUP_NAMES[HI_G_BEHIND_WR], "behind_wr") == 0);
    /* expansion order is rep-outermost, victim_target next: cell 15 is the
     * *second* victim_target (10) of the *first* rep (0) -- a victim-
     * outermost swap would instead have started rep 1 there, and cell 30
     * (the first cell of rep 1) would carry victim_target 10, not 0. Both
     * cells land on the "none" group, the first group of their block. */
    assert(cells[15].rep == 0 && cells[15].victim_target == 10 &&
           cells[15].group == HI_G_NONE);
    assert(cells[30].rep == 1 && cells[30].victim_target == 0 &&
           cells[30].group == HI_G_NONE);
    /* groups filter: only ahead_wr */
    cfg.groups_mask = 1u << HI_G_AHEAD_WR;
    n = hi_plan_cells(&cfg, cells, 512);
    assert(n == 2 * 3 * 1);
    /* max bound, pinned on both sides: an exactly-sufficient max returns
     * the full count, and anything short of it -- one cell short of the
     * boundary, and far short, mid-expansion -- refuses (-1) rather than
     * silently truncating. */
    cfg.groups_mask = 0x7f;
    assert(hi_plan_cells(&cfg, cells, 90) == 90);
    assert(hi_plan_cells(&cfg, cells, 89) == -1);
    assert(hi_plan_cells(&cfg, cells, 10) == -1);
    /* inwin_* were APPENDED to the enum, so the original 0x7f mask still
     * selects exactly the original seven and every index assert above still
     * means what it meant.  Pin that: a mid-enum insertion would renumber
     * ahead_* and make cells[13] pass or fail for the wrong reason. */
    assert(strcmp(HI_GROUP_NAMES[HI_G_AHEAD_RD], "ahead_rd") == 0);
    /* The 2026-08-19 rename, pinned: the canonical behind_/inwin_ names sit
     * on the HOLD (no-flush) slots at the END of the enum; the original
     * flush slots (positions 3-4 and 7-8) carry the _flush names. A swap
     * back would silently flip every future run's semantics. */
    assert(strcmp(HI_GROUP_NAMES[HI_G_BEHIND_FLUSH_RD], "behind_flush_rd") == 0);
    assert(strcmp(HI_GROUP_NAMES[HI_G_INWIN_FLUSH_WR], "inwin_flush_wr") == 0);
    assert(strcmp(HI_GROUP_NAMES[HI_G_INWIN_RD], "inwin_rd") == 0);
    assert(strcmp(HI_GROUP_NAMES[HI_G_INWIN_WR], "inwin_wr") == 0);
    assert(strcmp(HI_GROUP_NAMES[HI_G_BEHIND_RD], "behind_rd") == 0);
    assert(strcmp(HI_GROUP_NAMES[HI_G_BEHIND_WR], "behind_wr") == 0);
    assert(HI_G_INWIN_RD == 9 && HI_G_BEHIND_RD == 11);
    assert(HI_NGROUPS == 13);

    /* ldir_bw_lat (2026-08-21): the press_op dimension sits INSIDE rep and
     * OUTSIDE victim_target, so one invocation runs rep 0 {rd: all rungs,
     * wr: all rungs}, then rep 1 ...  (ds §4.2: rep outermost). */
    {
        hi_plan_cfg_t lc = {0};
        lc.groups_mask = 1u << HI_G_NONE;
        double lvt[] = {0, 2, -1};  lc.victim_targets = lvt; lc.nvictim = 3;
        lc.reps = 2;
        hi_press_op_t ops[] = { HI_PRESS_OP_RD, HI_PRESS_OP_WR };
        lc.press_ops = ops; lc.npress_ops = 2;
        int m = hi_plan_cells(&lc, cells, 512);
        assert(m == 2 * 2 * 3);
        assert(cells[0].rep == 0 && cells[0].press_op == HI_PRESS_OP_RD
               && cells[0].victim_target == 0);
        assert(cells[2].press_op == HI_PRESS_OP_RD && cells[2].victim_target == -1);
        assert(cells[3].rep == 0 && cells[3].press_op == HI_PRESS_OP_WR
               && cells[3].victim_target == 0);
        assert(cells[6].rep == 1 && cells[6].press_op == HI_PRESS_OP_RD);
        for (int i = 0; i < m; i++) assert(cells[i].cell_seq == i);
        /* no press_ops: every cell carries NONE and the count is the old one */
        lc.press_ops = NULL; lc.npress_ops = 0;
        m = hi_plan_cells(&lc, cells, 512);
        assert(m == 2 * 3);
        for (int i = 0; i < m; i++) assert(cells[i].press_op == HI_PRESS_OP_NONE);
        assert(strcmp(HI_PRESS_OP_NAMES[HI_PRESS_OP_RD], "rd") == 0);
        assert(strcmp(HI_PRESS_OP_NAMES[HI_PRESS_OP_WR], "wr") == 0);
        assert(HI_SCHEMA3_VERSION == 3 && HI_SCHEMA_VERSION == 2);
        /* schema 3 is the ldir ds §7 list (55) plus the two gdir columns: 57 */
        int commas = 0;
        for (const char *s = HI_CSV3_HEADER; *s; s++) commas += (*s == ',');
        assert(commas == 56);
        assert(strncmp(HI_CSV3_HEADER,
                       "schema_version,run_id,row,rep,cell_seq,press_mode,", 50) == 0);
        assert(strstr(HI_CSV3_HEADER, ",gate_flags,press_late_blocks,press_dup_lines\n") != NULL);
    }
    /* inwin_* are PACED, not slaved: they must expand over interf_targets
     * like the unrel and behind groups do, not collapse to one -2.0 cell like ahead_*.
     * Getting this wrong would silently drop two thirds of the sweep. */
    cfg.groups_mask = (1u << HI_G_INWIN_FLUSH_WR) | (1u << HI_G_INWIN_WR)
                    | (1u << HI_G_BEHIND_WR);
    n = hi_plan_cells(&cfg, cells, 512);
    assert(n == 3 * 2 * 3 * 3);                    /* groups x vt x reps x rungs */
    for (int i = 0; i < n; i++) {
        assert(cells[i].group == HI_G_INWIN_FLUSH_WR
               || cells[i].group == HI_G_INWIN_WR
               || cells[i].group == HI_G_BEHIND_WR);
        /* -2 is the ahead sentinel (rate slaved to the victim). An inwin cell
         * must carry a real rung -- here 1, 4 or -1 (unpaced) -- never -2. */
        assert(cells[i].interf_target != -2);
    }
    printf("hi_plan_test: ALL PASS\n");
    return 0;
}
