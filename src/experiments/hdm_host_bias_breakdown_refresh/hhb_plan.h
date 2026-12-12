/**
 * File: src/experiments/hdm_host_bias_breakdown_refresh/hhb_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md
 *   (sections 2, 4.1, 4.2, 7). Execution sheet:
 *   doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-plan.zh.md.
 *
 *   THE MATRIX, AS PURE LOGIC. 7 holders x 4 demand opcodes = 28 HDM
 *   Host-Bias corners, plus the controls ds section 4.2 makes a PRECONDITION
 *   rather than an extra: the rsf_history ladder, the host-DRAM OSB/IPQ/RRQ
 *   positives, the device-cache-hit calibration, the single-line HDM flush
 *   calibration, and the legacy fenced write twins.
 *
 *   ONE VOCABULARY. The opcode enum, the state enum and the holder enum are
 *   cxl_corner_pmon_refresh's (ccr_plan.h) -- this experiment restricts the
 *   six device opcodes to four and re-homes them on HDM, it does not invent a
 *   second spelling for the same wire opcode. The case strings therefore read
 *   exactly like the ones the figure's frozen July csv uses,
 *   `HDM.S0_M.CXL_W-nc_push`, which is what lets a promotion join case to case
 *   instead of by date (ds section 7).
 *
 *   WHAT IS NOT AN AXIS. `rsf_history` and `write_mode` are their OWN columns,
 *   not decorations on the case string: ds section 7 joins a pointer on
 *   case + home/bias + opcode/hint + construction + timing_scope, and a
 *   history baked into the case name would make `HDM.S0_I.CXL_R-nc` mean two
 *   different constructions in two rows.
 *
 *   PURE: no hardware, no I/O, no allocation. tests/unit drives it directly.
 */

#ifndef HHB_PLAN_H
#define HHB_PLAN_H

#include <stddef.h>
#include <stdint.h>

#include "../cxl_corner_pmon_refresh/ccr_plan.h"

/* Bump on ANY column change in the frozen CSV schema (ds section 7). */
#define HHB_SCHEMA_VERSION 1

#define HHB_N_DEMAND   28   /* 7 holders x 4 opcodes                        */
#define HHB_N_RSF       6   /* 2 read opcodes x 3 non-`held` histories      */
#define HHB_N_DMC       3   /* device-cache S/E/M hit calibration           */
#define HHB_N_POS       4   /* host-DRAM OSB / IPQ / far-RRQ positives      */
#define HHB_N_FLUSH     4   /* single-line HDM flush, device I/S/E/M seed   */
#define HHB_N_FENCED    4   /* legacy fenced write twins                    */
#define HHB_N_CELLS   (HHB_N_DEMAND + HHB_N_RSF + HHB_N_DMC + HHB_N_POS + \
                       HHB_N_FLUSH + HHB_N_FENCED)
#define HHB_N_PLOTTED   9   /* the figure's nine HDM demand bars            */

typedef enum {
    HHB_KIND_DEMAND = 0,  /* the 28; `plotted` marks the nine figure bars   */
    HHB_KIND_RSF,         /* same request, different RS address history     */
    HHB_KIND_DMC,         /* the device reads a line its OWN cache holds    */
    HHB_KIND_POSITIVE,    /* host DRAM: the OSB / IPQ / far-RRQ positives   */
    HHB_KIND_FLUSH,       /* single-line device flush + its empty floor     */
    HHB_KIND_FENCED,      /* the write twin measured the historical way     */
    HHB_KIND_N
} hhb_kind_t;

/* ds section 2: the main measurement injects NO barrier. `legacy_fenced` is
 * kept as an independent mode purely so the historical totals stay
 * comparable -- the two must never be reduced together. */
typedef enum { HHB_WR_PLAIN = 0, HHB_WR_FENCED = 1, HHB_WR_N } hhb_wr_t;

/* ds section 2: host cache I is NOT "the RSF has no entry". */
typedef enum {
    HHB_RSF_NA = 0,       /* no RS involvement in the construction at all   */
    HHB_RSF_NEVER,        /* a PA the RS has never touched in this process  */
    HHB_RSF_HELD,         /* the RS holder is still there (the main matrix) */
    HHB_RSF_FLUSH,        /* the RS core CLFLUSHed its copy                 */
    HHB_RSF_SILENT,       /* the RS core dropped a CLEAN copy by capacity   */
    HHB_RSF_N
} hhb_rsf_t;

typedef struct {
    int          idx;             /* 0..HHB_N_CELLS-1, matrix.csv row order */
    char         cell_id[16];     /* H001.. R001.. C001.. P001.. F001.. T001.. */
    char         kase[56];        /* "HDM.S0_M.CXL_W-nc_push"               */
    hhb_kind_t   kind;
    char         home[8];         /* "HDM" | "S1" | "S0"                    */
    int          target_hdm;      /* 1 for every HDM PA. Never guessed.     */
    ccr_holder_t holder;          /* host holder socket; NONE for I and DMC */
    ccr_state_t  state;           /* the HOST state, or the DEVICE state on
                                   * a DMC cell (`dev_holder` says which)   */
    int          dev_holder;      /* 1 = the holder is the DEVICE cache     */
    ccr_op_t     op;
    hhb_wr_t     write_mode;
    hhb_rsf_t    rsf_history;
    int          plotted;         /* 1 for the nine figure bars             */
    char         figure_bar[12];  /* "RS M NCP"; empty when not plotted     */
    char         phase;           /* 'B' priority, 'C' the rest             */
    int          pmon;            /* 1 = swept by the PMON passes           */
    int          latency;         /* 1 = swept by the latency phase         */
} hhb_cell_t;

/* ---- names, all stable CSV spellings ------------------------------------ */
const char *hhb_kind_name(hhb_kind_t k);
const char *hhb_wr_name(hhb_wr_t w);
const char *hhb_rsf_name(hhb_rsf_t r);
/* "cafu_r" for a read, "cafu_b" for a write: the FPGA-side completion the
 * latency actually ends on. ds section 2 refuses to call either one "the
 * media commit". */
const char *hhb_scope_name(const hhb_cell_t *c);

/* Parse a CSV spelling back. -1 when unknown -- callers must FAIL on -1 and
 * never fall through to a default. */
int hhb_rsf_parse(const char *s, hhb_rsf_t *out);
int hhb_wr_parse(const char *s, hhb_wr_t *out);

/* Write the whole matrix into @out in matrix.csv order. Returns the number
 * written, or -1 when @max < HHB_N_CELLS -- never a truncated matrix, because
 * a silently short sweep looks exactly like a finished one. */
int hhb_plan(hhb_cell_t *out, int max);

/* The four demand opcodes of this experiment, in figure order. */
extern const ccr_op_t HHB_OPS[4];

#endif /* HHB_PLAN_H */
