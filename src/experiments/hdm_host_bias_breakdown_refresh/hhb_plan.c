/**
 * File: src/experiments/hdm_host_bias_breakdown_refresh/hhb_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See hhb_plan.h.
 */

#include "hhb_plan.h"

#include <stdio.h>
#include <string.h>

const ccr_op_t HHB_OPS[4] = {
    CCR_OP_RDCURR,     /* RdCurr   CXL_R-nc      */
    CCR_OP_RDSHARED,   /* RdShared CXL_R-shared  */
    CCR_OP_ITOMWR,     /* ItoMWr   CXL_W-nc_push */
    CCR_OP_WOWRINVF,   /* WOWrInvF CXL_W-nc      */
};

/* The seven holder columns, in matrix order. I HAS NO HOLDER: its middle node
 * is the CONSTRUCTOR, and the frozen July case list puts that on S0 for HDM,
 * so `HDM.S0_I.*` is one row and not two. */
typedef struct { ccr_holder_t hold; ccr_state_t st; const char *tag; } holder_t;
static const holder_t HOLDER[7] = {
    { CCR_HOLD_NONE, CCR_ST_I, "S0_I" },
    { CCR_HOLD_LS,   CCR_ST_E, "S1_E" },
    { CCR_HOLD_LS,   CCR_ST_M, "S1_M" },
    { CCR_HOLD_LS,   CCR_ST_S, "S1_S" },
    { CCR_HOLD_RS,   CCR_ST_E, "S0_E" },
    { CCR_HOLD_RS,   CCR_ST_M, "S0_M" },
    { CCR_HOLD_RS,   CCR_ST_S, "S0_S" },
};

/* The nine bars of doc/writing/plots/_archive/breakdown/hdm_host_bias, by case string.
 * These spellings are also source_selection.py's PLOTTED list; a change here
 * that is not made there silently unjoins the figure from its data. */
static const struct { const char *kase; const char *bar; } PLOTTED[HHB_N_PLOTTED] = {
    { "HDM.S0_I.CXL_R-nc",       "I RdC"     },
    { "HDM.S1_E.CXL_R-nc",       "LS E RdC"  },
    { "HDM.S1_M.CXL_R-nc",       "LS M RdC"  },
    { "HDM.S0_E.CXL_R-nc",       "RS E RdC"  },
    { "HDM.S0_M.CXL_R-nc",       "RS M RdC"  },
    { "HDM.S0_S.CXL_R-shared",   "RS S Rd"   },
    { "HDM.S0_M.CXL_R-shared",   "RS M Rd"   },
    { "HDM.S0_M.CXL_W-nc_push",  "RS M NCP"  },
    { "HDM.S0_M.CXL_W-nc",       "RS M NC W" },
};

/* ds section 4.3 phase B: the four questions first, each with the same-opcode
 * twin that answers it -- never a twin borrowed from another opcode. */
static int is_phase_b(const char *kase)
{
    static const char *B[] = {
        "HDM.S0_M.CXL_W-nc_push",   /* RS M NCP, question 1 and 2 */
        "HDM.S0_I.CXL_W-nc_push",   /*   its I twin               */
        "HDM.S0_E.CXL_W-nc_push",   /*   its E twin               */
        "HDM.S0_E.CXL_R-nc",        /* RS E RdC, question 3       */
        "HDM.S0_I.CXL_R-nc",        /*   its I twin               */
        "HDM.S0_S.CXL_R-shared",    /* RS S Rd,  question 3       */
        "HDM.S0_I.CXL_R-shared",    /*   its I twin               */
    };
    for (size_t i = 0; i < sizeof(B) / sizeof(B[0]); i++)
        if (strcmp(kase, B[i]) == 0) return 1;
    return 0;
}

const char *hhb_kind_name(hhb_kind_t k)
{
    switch (k) {
    case HHB_KIND_DEMAND:   return "demand";
    case HHB_KIND_RSF:      return "rsf_history";
    case HHB_KIND_DMC:      return "dmc_hit";
    case HHB_KIND_POSITIVE: return "host_dram_positive";
    case HHB_KIND_FLUSH:    return "hdm_flush";
    case HHB_KIND_FENCED:   return "legacy_fenced_twin";
    default:                return "?";
    }
}

const char *hhb_wr_name(hhb_wr_t w)
{
    return w == HHB_WR_PLAIN ? "plain" : w == HHB_WR_FENCED ? "legacy_fenced" : "?";
}

const char *hhb_rsf_name(hhb_rsf_t r)
{
    switch (r) {
    case HHB_RSF_NA:     return "n/a";
    case HHB_RSF_NEVER:  return "never_rs";
    case HHB_RSF_HELD:   return "held";
    case HHB_RSF_FLUSH:  return "rs_flush";
    case HHB_RSF_SILENT: return "silent_evict";
    default:             return "?";
    }
}

const char *hhb_scope_name(const hhb_cell_t *c)
{
    if (!c) return "?";
    if (c->kind == HHB_KIND_FLUSH) return "cafu_b";
    return ccr_op_is_write(c->op) ? "cafu_b" : "cafu_r";
}

int hhb_rsf_parse(const char *s, hhb_rsf_t *out)
{
    if (!s || !out) return -1;
    for (int i = 0; i < HHB_RSF_N; i++)
        if (strcmp(s, hhb_rsf_name((hhb_rsf_t)i)) == 0) { *out = (hhb_rsf_t)i; return 0; }
    return -1;
}

int hhb_wr_parse(const char *s, hhb_wr_t *out)
{
    if (!s || !out) return -1;
    for (int i = 0; i < HHB_WR_N; i++)
        if (strcmp(s, hhb_wr_name((hhb_wr_t)i)) == 0) { *out = (hhb_wr_t)i; return 0; }
    return -1;
}

static void mark_plotted(hhb_cell_t *c)
{
    for (int i = 0; i < HHB_N_PLOTTED; i++)
        if (strcmp(c->kase, PLOTTED[i].kase) == 0) {
            c->plotted = 1;
            snprintf(c->figure_bar, sizeof(c->figure_bar), "%s", PLOTTED[i].bar);
            return;
        }
}

int hhb_plan(hhb_cell_t *out, int max)
{
    if (!out || max < HHB_N_CELLS) return -1;
    memset(out, 0, sizeof(*out) * (size_t)HHB_N_CELLS);
    int n = 0;

    /* ---- the 28 HDM Host-Bias demand corners ---------------------------- */
    for (int h = 0; h < 7; h++) {
        for (int o = 0; o < 4; o++) {
            hhb_cell_t *c = &out[n];
            c->idx  = n;
            c->kind = HHB_KIND_DEMAND;
            snprintf(c->cell_id, sizeof(c->cell_id), "H%03d", n + 1);
            snprintf(c->home, sizeof(c->home), "HDM");
            c->target_hdm = 1;
            c->holder = HOLDER[h].hold;
            c->state  = HOLDER[h].st;
            c->op     = HHB_OPS[o];
            c->write_mode  = HHB_WR_PLAIN;
            c->rsf_history = HOLDER[h].hold == CCR_HOLD_RS ? HHB_RSF_HELD
                                                           : HHB_RSF_NA;
            snprintf(c->kase, sizeof(c->kase), "HDM.%s.%s",
                     HOLDER[h].tag, ccr_op_suffix(c->op));
            mark_plotted(c);
            c->phase   = is_phase_b(c->kase) ? 'B' : 'C';
            c->pmon    = 1;
            c->latency = 1;
            n++;
        }
    }

    /* ---- the rsf_history ladder (ds section 4.2) ------------------------- *
     * The same request over a line whose HOST cache state is I in every rung.
     * `held` is the main matrix's RS_E / RS_S rows and is not repeated here. */
    {
        static const hhb_rsf_t HIST[3] =
            { HHB_RSF_NEVER, HHB_RSF_FLUSH, HHB_RSF_SILENT };
        static const ccr_op_t OPS[2] = { CCR_OP_RDCURR, CCR_OP_RDSHARED };
        int k = 0;
        for (int o = 0; o < 2; o++)
            for (int i = 0; i < 3; i++) {
                hhb_cell_t *c = &out[n];
                c->idx  = n;
                c->kind = HHB_KIND_RSF;
                snprintf(c->cell_id, sizeof(c->cell_id), "R%03d", ++k);
                snprintf(c->home, sizeof(c->home), "HDM");
                c->target_hdm = 1;
                c->holder = CCR_HOLD_NONE;
                c->state  = CCR_ST_I;
                c->op     = OPS[o];
                c->write_mode  = HHB_WR_PLAIN;
                c->rsf_history = HIST[i];
                snprintf(c->kase, sizeof(c->kase), "HDM.S0_I.%s",
                         ccr_op_suffix(c->op));
                c->phase   = 'C';
                c->pmon    = 1;
                c->latency = 1;
                n++;
            }
    }

    /* ---- device-cache hit calibration ------------------------------------ *
     * The DEVICE holds the line, seeded by its own earlier request. The seed
     * hint and the observed state are separate facts (ds section 4.2): the
     * DCOH exposes no state read-back, so `state` here is what was ASKED for. */
    {
        static const ccr_state_t ST[3] = { CCR_ST_S, CCR_ST_E, CCR_ST_M };
        static const char *TAG[3] = { "CXL_S", "CXL_E", "CXL_M" };
        for (int i = 0; i < 3; i++) {
            hhb_cell_t *c = &out[n];
            c->idx  = n;
            c->kind = HHB_KIND_DMC;
            snprintf(c->cell_id, sizeof(c->cell_id), "C%03d", i + 1);
            snprintf(c->home, sizeof(c->home), "HDM");
            c->target_hdm = 1;
            c->holder     = CCR_HOLD_NONE;
            c->dev_holder = 1;
            c->state      = ST[i];
            c->op         = CCR_OP_RDCURR;
            c->write_mode = HHB_WR_PLAIN;
            c->rsf_history = HHB_RSF_NA;
            snprintf(c->kase, sizeof(c->kase), "HDM.%s.%s",
                     TAG[i], ccr_op_suffix(c->op));
            c->phase   = 'C';
            c->pmon    = 0;   /* a calibration bar, not a coherence corner */
            c->latency = 1;
            n++;
        }
    }

    /* ---- host-DRAM positive controls (ds section 4.2) --------------------- *
     * WITHOUT these, a zero or an upper bound on the HDM side means nothing:
     * the first two light OSB and the local IPQ, the third the LS request
     * class, the fourth the far-home RRQ. They are host DRAM on purpose. */
    {
        static const struct {
            const char *home; ccr_holder_t hold; ccr_state_t st; ccr_op_t op;
        } P[HHB_N_POS] = {
            { "S1", CCR_HOLD_RS,   CCR_ST_M, CCR_OP_ITOMWR  },
            { "S1", CCR_HOLD_NONE, CCR_ST_I, CCR_OP_ITOMWR  },
            { "S1", CCR_HOLD_RS,   CCR_ST_E, CCR_OP_RDCURR  },
            { "S0", CCR_HOLD_NONE, CCR_ST_I, CCR_OP_RDCURR  },
        };
        for (int i = 0; i < HHB_N_POS; i++) {
            hhb_cell_t *c = &out[n];
            c->idx  = n;
            c->kind = HHB_KIND_POSITIVE;
            snprintf(c->cell_id, sizeof(c->cell_id), "P%03d", i + 1);
            snprintf(c->home, sizeof(c->home), "%s", P[i].home);
            c->target_hdm = 0;
            c->holder = P[i].hold;
            c->state  = P[i].st;
            c->op     = P[i].op;
            c->write_mode  = HHB_WR_PLAIN;
            c->rsf_history = P[i].hold == CCR_HOLD_RS ? HHB_RSF_HELD : HHB_RSF_NA;
            snprintf(c->kase, sizeof(c->kase), "%s.S0_%s.%s", P[i].home,
                     ccr_state_name(P[i].st), ccr_op_suffix(c->op));
            c->phase   = 'B';   /* phase A/B cannot be believed without them */
            c->pmon    = 1;
            c->latency = 1;
            n++;
        }
    }

    /* ---- single-line HDM flush calibration ------------------------------- *
     * Latency only, and each one is followed by a SECOND flush of the same
     * line -- the empty floor is the instrument's own cost. */
    {
        static const ccr_state_t ST[HHB_N_FLUSH] =
            { CCR_ST_I, CCR_ST_S, CCR_ST_E, CCR_ST_M };
        static const char *TAG[HHB_N_FLUSH] = { "CXL_I", "CXL_S", "CXL_E", "CXL_M" };
        for (int i = 0; i < HHB_N_FLUSH; i++) {
            hhb_cell_t *c = &out[n];
            c->idx  = n;
            c->kind = HHB_KIND_FLUSH;
            snprintf(c->cell_id, sizeof(c->cell_id), "F%03d", i + 1);
            snprintf(c->home, sizeof(c->home), "HDM");
            c->target_hdm = 1;
            c->holder     = CCR_HOLD_NONE;
            c->dev_holder = 1;
            c->state      = ST[i];
            c->op         = CCR_OP_RDCURR;   /* unused; the op is the flush */
            c->write_mode = HHB_WR_PLAIN;
            c->rsf_history = HHB_RSF_NA;
            snprintf(c->kase, sizeof(c->kase), "HDM.%s.FLUSH_LINE", TAG[i]);
            c->phase   = 'C';
            c->pmon    = 0;
            c->latency = 1;
            n++;
        }
    }

    /* ---- the legacy fenced write twins ----------------------------------- *
     * The SAME four corners as the plain writes above, measured the
     * historical way. They exist to explain the timing scope, not to be
     * merged into it (ds sections 2 and 4.1). */
    {
        static const struct { const char *tag; ccr_holder_t hold; ccr_state_t st;
                              ccr_op_t op; } T[HHB_N_FENCED] = {
            { "S0_I", CCR_HOLD_NONE, CCR_ST_I, CCR_OP_ITOMWR   },
            { "S0_M", CCR_HOLD_RS,   CCR_ST_M, CCR_OP_ITOMWR   },
            { "S0_I", CCR_HOLD_NONE, CCR_ST_I, CCR_OP_WOWRINVF },
            { "S0_M", CCR_HOLD_RS,   CCR_ST_M, CCR_OP_WOWRINVF },
        };
        for (int i = 0; i < HHB_N_FENCED; i++) {
            hhb_cell_t *c = &out[n];
            c->idx  = n;
            c->kind = HHB_KIND_FENCED;
            snprintf(c->cell_id, sizeof(c->cell_id), "T%03d", i + 1);
            snprintf(c->home, sizeof(c->home), "HDM");
            c->target_hdm = 1;
            c->holder = T[i].hold;
            c->state  = T[i].st;
            c->op     = T[i].op;
            c->write_mode  = HHB_WR_FENCED;
            c->rsf_history = T[i].hold == CCR_HOLD_RS ? HHB_RSF_HELD : HHB_RSF_NA;
            snprintf(c->kase, sizeof(c->kase), "HDM.%s.%s", T[i].tag,
                     ccr_op_suffix(c->op));
            c->phase   = 'C';
            c->pmon    = 0;
            c->latency = 1;
            n++;
        }
    }

    return n;
}
