/**
 * File: src/experiments/imc_pa_mapping/ipm_vector.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md (§2, §5.2).
 *
 *   THE PURE HALF of the PA->iMC classifier: everything that turns a per-box
 *   CAS vector into a target label, and the pool bookkeeping that decides
 *   whether the four downstream address pools are actually constructible.
 *
 *   It touches no hardware, opens no counter and allocates nothing, which is
 *   the point: tests/unit drives it with synthetic vectors, so the gate
 *   arithmetic ("is this cell pure enough to publish a dominant_box") is
 *   tested without the rig.
 *
 *   THE ONE RULE WORTH REPEATING. `purity` is an INPUT THRESHOLD, not a
 *   result (ds §5.2). A cell below the bar does not get a target label -- it
 *   keeps its raw vector and its gate bit and is retried once with more
 *   classifier ops. Nothing here ever picks a winner "anyway".
 */

#ifndef __IPM_VECTOR_H__
#define __IPM_VECTOR_H__

#include <stdint.h>

#include "platform/plat_pmon_imc.h"

#define IPM_MAX_BOX  PLAT_IMC_MAX_BOX

/* ---- gate bits ------------------------------------------------------------
 * SAME CONVENTION AS hi_plan.h: a SET bit means that gate FAILED. A clean
 * cell writes gate_flags = 0. Widening this list never touches the frozen CSV
 * header, because gate_flags is one integer column. */
#define IPM_G_TOPOLOGY   0x001  /* box/M2M census changed, or an fd is dead   */
#define IPM_G_BOX_MAP    0x002  /* imc_box -> imc_id/channel_id not proven    */
#define IPM_G_SIGNAL     0x004  /* WORK CAS not above matched IDLE, or ops 0  */
#define IPM_G_PURITY     0x008  /* purity below the arm's threshold           */
#define IPM_G_STABLE     0x010  /* dominant box differed across reps          */
#define IPM_G_CHA        0x020  /* measured CHA disagreed with the map        */
#define IPM_G_HOLDOUT    0x040  /* pa_model failed its holdout window         */
#define IPM_G_POOL       0x080  /* pool overlap, or a class came up short     */

/* ds §5.2 thresholds. Single-line classification is held to a stricter bar
 * than a batch pool, because a batch legitimately mixes lines. */
#define IPM_PURITY_SINGLE  0.95
#define IPM_PURITY_BATCH   0.90

/* ds §5.2 G_SIGNAL: the WORK window must stand clear of the matched IDLE one.
 * Both conditions, not either -- a big absolute delta and a big ratio are each
 * on their own a way to label nothing.
 *
 * THE RATIO IS PER DOMINANT BOX, NOT PER SOCKET. Ambient DRAM traffic spreads
 * over every populated channel while the classifier's traffic sits on ONE, so
 * a socket-total ratio is diluted by the channel count and rejects cells whose
 * labelled box is in fact carrying an order of magnitude more than its own
 * ambient. The statement the gate has to make is "on the box we are about to
 * label, the classifier dominates", and that is what this measures. */
#define IPM_SIGNAL_MIN_CAS   256     /* net dominant CAS, absolute floor     */
#define IPM_SIGNAL_MIN_RATIO 4.0     /* dominant work / max(dominant idle,1) */

/* One classified window: the WORK vector, its matched IDLE vector, and the
 * difference the label is read off. Box rows are handle slots, mapped to
 * uncore_imc_N by plat_imc_box_id(). */
typedef struct {
    int      nbox;
    int64_t  work[IPM_MAX_BOX];    /* CAS_COUNT.RD during the classifier    */
    int64_t  work_wr[IPM_MAX_BOX]; /* CAS_COUNT.WR, carried for the raw dump */
    int64_t  work_rpq[IPM_MAX_BOX];/* RPQ_INSERTS, corroboration only        */
    int64_t  idle[IPM_MAX_BOX];    /* matched-wall-time ambient CAS_COUNT.RD */
    int64_t  idle_wr[IPM_MAX_BOX];
    int64_t  net[IPM_MAX_BOX];     /* work - idle, clamped at 0              */
} ipm_vec_t;

/* net = work - idle, clamped at 0 per box. Idempotent. PURE. */
void ipm_vec_net(ipm_vec_t *v);

/* Sum of @net (call ipm_vec_net first). PURE. */
int64_t ipm_vec_total(const ipm_vec_t *v);

/* Sum of @work / @idle. PURE. */
int64_t ipm_vec_work_total(const ipm_vec_t *v);
int64_t ipm_vec_idle_total(const ipm_vec_t *v);

/* Box slot with the largest @net, or -1 when every box is 0. @dom / @runner
 * (may be NULL) receive the winning and runner-up values. PURE. */
int ipm_vec_dominant(const ipm_vec_t *v, int64_t *dom, int64_t *runner);

/* dominant_net / total_net, or 0.0 when the total is 0. This is a
 * CLASSIFICATION CONFIDENCE, not a traffic share -- ds §2. PURE. */
double ipm_vec_purity(const ipm_vec_t *v);

/* The gate bits @v earns on its own: IPM_G_SIGNAL when the window did not
 * stand clear of ambient (or @completed_ops is 0), IPM_G_PURITY when purity
 * is below @purity_min. Returns the OR; never inspects anything else. PURE. */
unsigned ipm_vec_gates(const ipm_vec_t *v, uint64_t completed_ops,
                       double purity_min);

/* ---- stability across reps (ds §5.2 G_STABLE) ---------------------------- */

/* Do all @n dominant labels agree, ignoring the -1 "no label" entries?
 * Returns the agreed label, or -1 when they disagree or none is valid. @nvalid
 * (may be NULL) receives how many entries carried a label. PURE. */
int ipm_label_agree(const int *label, int n, int *nvalid);

/* ---- pool bookkeeping (ds §4 Phase D, gate G_POOL_DISJOINT) --------------- */

/* Do the sorted-or-unsorted PA lists @a and @b share any address?
 * O(n*m) on purpose: the pools this gates are hundreds of lines, and a sort
 * that reorders a caller's list would be a surprise. PURE. */
int ipm_pool_overlap(const uint64_t *a, int na, const uint64_t *b, int nb);

/* Does @a contain the same PA twice? A nominal pool padded with duplicates is
 * exactly what ds §4 Phase D forbids. PURE. */
int ipm_pool_has_dup(const uint64_t *a, int na);

#endif /* __IPM_VECTOR_H__ */
