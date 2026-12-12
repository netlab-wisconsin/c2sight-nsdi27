/**
 * File: src/experiments/home_interference/hi_plan.c
 * Author: Peichen Guo
 * Description:
 *   hi_plan_cells(): the four-nested-loop cell expander, and
 *   HI_GROUP_NAMES[], kept in lockstep with hi_group_t. See hi_plan.h for
 *   the schema and the expansion-order contract this file implements.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md §2, §7.
 */
#include "hi_plan.h"

const char *const HI_GROUP_NAMES[] = {
    "none", "unrel_rd", "unrel_wr",
    "behind_flush_rd", "behind_flush_wr",
    "ahead_rd", "ahead_wr",
    "inwin_flush_rd", "inwin_flush_wr",
    "inwin_rd", "inwin_wr",
    "behind_rd", "behind_wr",
};
_Static_assert(sizeof(HI_GROUP_NAMES) / sizeof(HI_GROUP_NAMES[0]) == HI_NGROUPS,
               "HI_GROUP_NAMES drifted from hi_group_t");

const char *const HI_PRESS_OP_NAMES[] = { "", "rd", "wr" };
_Static_assert(sizeof(HI_PRESS_OP_NAMES) / sizeof(HI_PRESS_OP_NAMES[0])
               == HI_PRESS_OP_WR + 1,
               "HI_PRESS_OP_NAMES drifted from hi_press_op_t");

/* Write one cell at out[*n] and advance *n, unless *n has already reached
 * max -- in which case it writes nothing and returns -1. This is the single
 * choke point that makes hi_plan_cells() unable to write past out[max-1]. */
static int hi_plan_emit(hi_cell_t *out, int max, int *n, int rep,
                         double victim_target, hi_group_t group,
                         double interf_target, hi_press_op_t op)
{
    if (*n >= max) return -1;
    out[*n].rep           = rep;
    out[*n].cell_seq      = *n;
    out[*n].victim_target = victim_target;
    out[*n].interf_target = interf_target;
    out[*n].group         = group;
    out[*n].press_op      = op;
    (*n)++;
    return 0;
}

int hi_plan_cells(const hi_plan_cfg_t *cfg, hi_cell_t *out, int max)
{
    int n = 0;
    /* No press_ops = one pass with NONE, i.e. the pre-2026-08-21 expansion
     * byte for byte (the op loop has exactly one iteration). */
    const int nops = cfg->npress_ops > 0 ? cfg->npress_ops : 1;

    for (int rep = 0; rep < cfg->reps; rep++) {
      for (int o = 0; o < nops; o++) {
        hi_press_op_t op = cfg->npress_ops > 0 ? cfg->press_ops[o]
                                               : HI_PRESS_OP_NONE;
        for (int v = 0; v < cfg->nvictim; v++) {
            double vt = cfg->victim_targets[v];

            for (hi_group_t g = HI_G_NONE; g < HI_NGROUPS; g++) {
                if (!(cfg->groups_mask & (1u << g))) continue;

                if (g == HI_G_NONE) {
                    if (hi_plan_emit(out, max, &n, rep, vt, g, 0.0, op) < 0)
                        return -1;
                } else if (g == HI_G_AHEAD_RD || g == HI_G_AHEAD_WR) {
                    if (hi_plan_emit(out, max, &n, rep, vt, g, -2.0, op) < 0)
                        return -1;
                } else {
                    for (int i = 0; i < cfg->ninterf; i++) {
                        if (hi_plan_emit(out, max, &n, rep, vt, g,
                                         cfg->interf_targets[i], op) < 0)
                            return -1;
                    }
                }
            }
        }
      }
    }
    return n;
}
