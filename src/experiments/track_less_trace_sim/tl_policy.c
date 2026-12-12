/* tl_policy.c — ds s3.3, as one table.
 *
 * The table's job is narrow: given one line sub-access and the logical device
 * cache, say whether the device needs a host transaction at all, and if so
 * which opcode with which allocation.  It does not touch host state, does not
 * know the clock, and does not decide WHEN anything happens.
 *
 * The one subtlety is the pending hit.  An access that lands on a tag whose
 * fill has not returned cannot be answered yet, and a STORE cannot even be
 * decided yet: whether it becomes a local modify or an ownership upgrade
 * depends on the state the fill eventually grants.  So a pending store is
 * parked and re-decided through tl_policy_redecide_ready(). */
#include <string.h>
#include "tl_policy.h"

static void nc_write(const tl_line_access_t *la, tl_decision_t *out)
{
    out->kind = TL_DEC_TXN;
    out->full_line = (la->byte_mask == TL_FULL_LINE_MASK);
    out->opcode = out->full_line ? TL_OPC_WOWRINVF : TL_OPC_WOWRINV;
    out->final_state = TL_DST_I;          /* NC leaves no device copy */
}

void tl_policy_decide(tl_policy_t policy, tl_predictor_t *pred, tl_dcache_t *dc,
                      const tl_line_access_t *la, tl_tick_t now, tl_decision_t *out)
{
    memset(out, 0, sizeof *out);
    out->full_line = (la->byte_mask == TL_FULL_LINE_MASK);

    /* ds s3.4: the predictor is touched once per line_access, before the cache
     * decision, and a retry / queueing / return / eviction never touches it. */
    int cacheable = (policy == TL_POLICY_C);
    if (policy == TL_POLICY_MIX) {
        out->predictor_hot = tl_predictor_touch(pred, la->line_address, now);
        cacheable = out->predictor_hot;
    }

    tl_dc_hit_t h;
    int hit = tl_dcache_lookup(dc, la->line_address, &h);
    out->gen = hit ? h.gen : 0;

    if (la->op == TL_OP_R) {
        if (hit && h.pending) { out->kind = TL_DEC_PENDING_HIT; return; }
        /* An NC read that hits a line the device already holds is still a
         * local hit, and it keeps that line and its state (ds s3.4). */
        if (hit)              { out->kind = TL_DEC_READY_HIT; return; }
        out->kind = TL_DEC_TXN;
        if (cacheable) { out->opcode = TL_OPC_RDSHARED; out->alloc = 1;
                         out->alloc_state = TL_DST_S; out->final_state = TL_DST_S; }
        else           { out->opcode = TL_OPC_RDCURR;   out->final_state = TL_DST_I; }
        return;
    }

    /* store */
    if (!cacheable) {
        nc_write(la, out);
        /* ds s3.3: a device copy is evicted before the non-cacheable write, so
         * the line is written back once, not twice. */
        out->evict_first = hit;
        return;
    }
    if (hit && h.pending) { out->kind = TL_DEC_PENDING_HIT; return; }
    if (hit) {
        if (h.state == TL_DST_E || h.state == TL_DST_M) {
            out->kind = TL_DEC_LOCAL_WRITE; out->final_state = TL_DST_M; return;
        }
        /* S: ownership upgrade, no data needed */
        out->kind = TL_DEC_TXN; out->opcode = TL_OPC_RDOWNNODATA;
        out->upgrade = 1; out->final_state = TL_DST_M;
        return;
    }
    out->kind = TL_DEC_TXN; out->alloc = 1;
    out->alloc_state = TL_DST_E; out->final_state = TL_DST_M;
    /* A full-line overwrite needs permission but not the old data. */
    out->opcode = out->full_line ? TL_OPC_RDOWNNODATA : TL_OPC_RDOWN;
}

void tl_policy_redecide_ready(tl_policy_t policy, tl_dcache_t *dc,
                              const tl_line_access_t *la, tl_dstate_t st, uint64_t gen,
                              tl_decision_t *out)
{
    (void)dc; (void)policy;
    memset(out, 0, sizeof *out);
    out->full_line = (la->byte_mask == TL_FULL_LINE_MASK);
    out->gen = gen;
    if (la->op == TL_OP_R) { out->kind = TL_DEC_READY_HIT; return; }
    /* Only a cacheable store can have been parked: an NC store always issues
     * its own transaction, hit or miss. */
    if (st == TL_DST_E || st == TL_DST_M) {
        out->kind = TL_DEC_LOCAL_WRITE; out->final_state = TL_DST_M; return;
    }
    out->kind = TL_DEC_TXN; out->opcode = TL_OPC_RDOWNNODATA;
    out->upgrade = 1; out->final_state = TL_DST_M;
}
