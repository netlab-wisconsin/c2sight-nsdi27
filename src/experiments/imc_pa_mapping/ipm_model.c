/**
 * File: src/experiments/imc_pa_mapping/ipm_model.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The GF(2) PA -> imc_box model -- see ipm_model.h for the contract and for
 *   why a failed composition withdraws it rather than degrading it.
 */

#include "ipm_model.h"

void ipm_model_init(ipm_model_t *m)
{
    if (!m) return;
    m->base_pa = 0;
    m->base_box = -1;
    for (int b = 0; b < 64; b++) m->delta[b] = -1;
    m->nbox_seen = 0;
    m->linear = 0;
    m->lin_tested = 0;
    m->lin_ok = 0;
}

int ipm_model_box_of(const ipm_model_t *m, uint64_t pa)
{
    if (!m || m->base_box < 0) return -1;
    uint64_t diff = pa ^ m->base_pa;
    int acc = m->base_box;
    while (diff) {
        int b = __builtin_ctzll(diff);
        diff &= diff - 1;
        if (m->delta[b] < 0) return -1;   /* never measured: no guess */
        acc ^= m->delta[b];
    }
    return acc;
}

int ipm_model_check(ipm_model_t *m, uint64_t pa, int box)
{
    if (!m || box < 0) return -1;
    int pred = ipm_model_box_of(m, pa);
    if (pred < 0) return -1;
    m->lin_tested++;
    if (pred == box) { m->lin_ok++; return 1; }
    return 0;
}

void ipm_model_settle(ipm_model_t *m, int min_tested)
{
    if (!m) return;
    m->linear = (m->lin_tested >= min_tested && m->lin_ok == m->lin_tested);
}
