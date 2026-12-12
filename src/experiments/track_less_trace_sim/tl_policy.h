/* tl_policy.h — ds s3.3: one line_access plus the logical device cache decide
 * what the device does.  This module is a pure decision table: it reads the
 * cache and the predictor and returns a decision; it changes no host state and
 * knows nothing about time. */
#ifndef TL_POLICY_H
#define TL_POLICY_H
#include "tl_types.h"
#include "tl_trace.h"
#include "tl_dcache.h"
#include "tl_predictor.h"

typedef enum {
    TL_DEC_READY_HIT = 0,   /* no transaction; completes at issue */
    TL_DEC_PENDING_HIT,     /* park on gen; completes at its ready_tick */
    TL_DEC_LOCAL_WRITE,     /* C store on E/M: local modify, state M, no transaction */
    TL_DEC_TXN              /* one transaction: opcode / alloc / evict-first below */
} tl_dec_kind_t;

typedef struct {
    tl_dec_kind_t kind; tl_opcode_t opcode; int full_line;
    int alloc; tl_dstate_t alloc_state;     /* alloc=1: tl_dcache_alloc(line, alloc_state) before issuing */
    int upgrade;                            /* RdOwnNoData on an S hit: no alloc, SF update instead of insert */
    int evict_first;                        /* NC store on a device-held line (ds s3.3): evict, then WOWrInv* */
    tl_dstate_t final_state;                /* the state the device line holds once the txn completes */
    uint64_t gen;                           /* hit / upgrade: the existing generation */
    int predictor_hot;                      /* mix only, for counters */
} tl_decision_t;

/* @pred may be NULL for nc / c.  @now is only used for the predictor epoch. */
void tl_policy_decide(tl_policy_t policy, tl_predictor_t *pred, tl_dcache_t *dc,
                      const tl_line_access_t *la, tl_tick_t now, tl_decision_t *out);
/* The same table applied to a pending hit that has just become ready: the
 * access was parked, and a store must now be re-decided against the state the
 * fill actually granted (ds s3.5). */
void tl_policy_redecide_ready(tl_policy_t policy, tl_dcache_t *dc,
                              const tl_line_access_t *la, tl_dstate_t st, uint64_t gen,
                              tl_decision_t *out);
#endif
