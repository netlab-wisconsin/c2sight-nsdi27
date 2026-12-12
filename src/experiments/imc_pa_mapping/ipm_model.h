/**
 * File: src/experiments/imc_pa_mapping/ipm_model.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md (§3.5, M3).
 *
 *   `pa_model` in its GF(2) form: predict a candidate's `imc_box` from the PA
 *   bits, as an XOR of per-bit deltas measured one flip at a time.
 *
 *       box(pa) = base_box XOR   XOR    delta[b]
 *                              b in bits(pa ^ base_pa)
 *
 *   THE XOR FORM IS A HYPOTHESIS, exactly as it is for the slice map in
 *   include/platform/plat_addr_map.h -- and it is the SAME hypothesis, so this
 *   deliberately mirrors that module's shape rather than inventing a second
 *   idiom. `linear` records whether the composition tests (ds §3.5 step 3)
 *   agreed; when they did not, the model is WITHDRAWN and the run falls back
 *   to the empirical per-PA table (ds §3.5 step 5). A caller must never use a
 *   prediction from a model with linear == 0.
 *
 *   NO EXTRAPOLATION. delta[b] stays -1 for every bit the run did not flip, and
 *   ipm_model_box_of() returns -1 rather than a guess when a PA sets such a
 *   bit. A 1 GiB window pins PA[63:30], so a model fitted inside one window
 *   answers only for that window unless the high bits were separately measured.
 *
 *   PURE: no hardware, no I/O, no allocation. tests/unit drives it directly.
 */

#ifndef __IPM_MODEL_H__
#define __IPM_MODEL_H__

#include <stdint.h>

typedef struct {
    uint64_t base_pa;      /* the PA whose box is base_box                   */
    int      base_box;     /* -1 until measured                              */
    int      delta[64];    /* delta[b] = box(base ^ 1<<b) ^ base_box; -1 unset */
    int      nbox_seen;    /* distinct boxes the fit ever observed            */
    int      linear;       /* 1 = every composition test matched the XOR      */
    int      lin_tested;   /* compositions tested                             */
    int      lin_ok;       /* compositions that matched                       */
} ipm_model_t;

/* base_box = -1, every delta = -1. */
void ipm_model_init(ipm_model_t *m);

/* The XOR-composed box of @pa, or -1 when the model is empty or a needed
 * delta was never measured. Does NOT consult `linear` -- the caller decides
 * whether a non-linear model may be asked. PURE. */
int ipm_model_box_of(const ipm_model_t *m, uint64_t pa);

/* Record one composition observation: @pa was measured to sit on @box.
 * Increments lin_tested, and lin_ok when the model already agreed. Returns 1
 * on agreement, 0 on disagreement, -1 when the model could not answer (the
 * observation is then counted in neither). PURE. */
int ipm_model_check(ipm_model_t *m, uint64_t pa, int box);

/* Set `linear` from the tallies: 1 only when at least @min_tested
 * compositions ran and every one matched. Nothing here "mostly" passes --
 * ds §3.5 step 3 says a failed composition WITHDRAWS the XOR model. */
void ipm_model_settle(ipm_model_t *m, int min_tested);

#endif /* __IPM_MODEL_H__ */
