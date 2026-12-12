/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_dev.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description: See ccr_dev.h.
 */

#include "ccr_dev.h"

#include <string.h>

uint8_t ccr_dev_hint(ccr_op_t op)
{
    switch (op) {
    case CCR_OP_RDCURR:       return TGEN_HINT_RD_NC;
    case CCR_OP_RDSHARED:     return TGEN_HINT_RD_SHARED;
    case CCR_OP_RDOWN:        return TGEN_HINT_RD_OWNED;
    case CCR_OP_RDOWNNODATA:  return TGEN_HINT_WR_OWNED;
    case CCR_OP_WOWRINVF:     return TGEN_HINT_WR_NC;
    case CCR_OP_ITOMWR:       return TGEN_HINT_WR_NC_PUSH;
    default:                  return TGEN_HINT_RD_NC;
    }
}

int ccr_dev_is_write(ccr_op_t op) { return ccr_op_is_write(op); }

static void fill(ccr_dev_res_t *out, int rc, tgen_status_t st, uint32_t cyc)
{
    memset(out, 0, sizeof(*out));
    out->rc        = rc;
    out->status    = st;
    out->cycles    = cyc;
    out->ns        = tgen_cycles_to_ns(cyc);
    out->completed = (rc == 0 && st == TGEN_STATUS_SUCCESS);
}

int ccr_dev_op(tgen_handle_t *h, ccr_op_t op, uint64_t pa, int target_hdm,
               uint64_t pattern, ccr_dev_res_t *out)
{
    if (!h || !out) return -1;
    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t cyc = 0;
    int rc;

    if (ccr_dev_is_write(op))
        rc = tgen_run_write_fence_timed(h, pa, pattern, ccr_dev_hint(op),
                                        target_hdm, &st, &cyc);
    else
        rc = tgen_run_read_timed(h, pa, ccr_dev_hint(op), target_hdm, &st, &cyc);

    fill(out, rc, st, cyc);
    return rc;
}

int ccr_dev_barrier(tgen_handle_t *h, ccr_dev_res_t *out)
{
    if (!h || !out) return -1;
    tgen_status_t st = TGEN_STATUS_INVALID;
    int rc = tgen_ext_barrier(h, &st);
    fill(out, rc, st, 0);
    return rc;
}

int ccr_dev_flush(tgen_handle_t *h, ccr_flush_t f, uint64_t pa, int target_hdm,
                  ccr_dev_res_t *out)
{
    if (!h || !out) return -1;
    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t cyc = 0;
    int rc;

    switch (f) {
    case CCR_FL_LINE:
        rc = tgen_ext_flush_line_timed(h, pa, target_hdm, &st, &cyc);
        break;
    case CCR_FL_HOST:
        /* Addressless. The helper writes address 0 / target_hdm 0 itself. */
        rc = tgen_ext_flush_host_timed(h, &st, &cyc);
        break;
    case CCR_FL_DEV:
        rc = tgen_ext_flush_dev_timed(h, &st, &cyc);
        break;
    default:
        return -1;
    }
    fill(out, rc, st, cyc);
    return rc;
}

int ccr_dev_seed_state(tgen_handle_t *h, ccr_state_t st, const uint64_t *pa,
                       int n, int target_hdm)
{
    if (!h || !pa || n <= 0) return 0;
    if (st == CCR_ST_I) return 0;       /* I is the EMPTY cache, not a fill */

    ccr_op_t op;
    switch (st) {
    case CCR_ST_S: op = CCR_OP_RDSHARED;    break;  /* CS read  */
    case CCR_ST_E: op = CCR_OP_RDOWN;       break;  /* CO read  */
    case CCR_ST_M: op = CCR_OP_RDOWNNODATA; break;  /* CO write */
    default:       return 0;
    }

    int ok = 0;
    for (int i = 0; i < n; i++) {
        ccr_dev_res_t r;
        if (ccr_dev_op(h, op, pa[i], target_hdm,
                       0x5EED0000ull + (uint64_t)i, &r) == 0 && r.completed)
            ok++;
    }
    return ok;
}
