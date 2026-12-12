/**
 * File: src/experiments/imc_pa_mapping/ipm_vector.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The pure classifier arithmetic -- see ipm_vector.h for the contract.
 */

#include "ipm_vector.h"

#include <string.h>

void ipm_vec_net(ipm_vec_t *v)
{
    if (!v) return;
    for (int b = 0; b < v->nbox && b < IPM_MAX_BOX; b++) {
        int64_t d = v->work[b] - v->idle[b];
        v->net[b] = d > 0 ? d : 0;
    }
}

static int64_t sum_of(const int64_t *a, int n)
{
    int64_t s = 0;
    for (int i = 0; i < n && i < IPM_MAX_BOX; i++) s += a[i];
    return s;
}

int64_t ipm_vec_total(const ipm_vec_t *v)
{
    return v ? sum_of(v->net, v->nbox) : 0;
}

int64_t ipm_vec_work_total(const ipm_vec_t *v)
{
    return v ? sum_of(v->work, v->nbox) : 0;
}

int64_t ipm_vec_idle_total(const ipm_vec_t *v)
{
    return v ? sum_of(v->idle, v->nbox) : 0;
}

int ipm_vec_dominant(const ipm_vec_t *v, int64_t *dom, int64_t *runner)
{
    if (dom)    *dom = 0;
    if (runner) *runner = 0;
    if (!v) return -1;

    int best = -1;
    int64_t bv = 0, rv = 0;
    for (int b = 0; b < v->nbox && b < IPM_MAX_BOX; b++) {
        int64_t x = v->net[b];
        if (x > bv || best < 0) {
            if (best >= 0 && bv > rv) rv = bv;
            bv = x; best = b;
        } else if (x > rv) {
            rv = x;
        }
    }
    if (best < 0 || bv <= 0) return -1;
    if (dom)    *dom = bv;
    if (runner) *runner = rv;
    return best;
}

double ipm_vec_purity(const ipm_vec_t *v)
{
    int64_t dom = 0;
    if (ipm_vec_dominant(v, &dom, NULL) < 0) return 0.0;
    int64_t tot = ipm_vec_total(v);
    if (tot <= 0) return 0.0;
    return (double)dom / (double)tot;
}

unsigned ipm_vec_gates(const ipm_vec_t *v, uint64_t completed_ops,
                       double purity_min)
{
    unsigned g = 0;
    if (!v) return IPM_G_SIGNAL | IPM_G_PURITY;

    int64_t dom = 0;
    int b = ipm_vec_dominant(v, &dom, NULL);

    /* Both halves of G_SIGNAL, plus the classifier's own liveness: a window
     * whose actor completed nothing has no signal by construction, however
     * the counters happened to move. */
    int fail = (completed_ops == 0 || b < 0 || dom < IPM_SIGNAL_MIN_CAS);
    if (!fail) {
        int64_t dw = v->work[b], di = v->idle[b];
        if ((double)dw < IPM_SIGNAL_MIN_RATIO * (double)(di > 0 ? di : 1)) fail = 1;
    }
    if (fail) g |= IPM_G_SIGNAL;

    if (ipm_vec_purity(v) < purity_min) g |= IPM_G_PURITY;
    return g;
}

int ipm_label_agree(const int *label, int n, int *nvalid)
{
    int seen = -1, nv = 0;
    int ok = 1;
    for (int i = 0; i < n; i++) {
        if (!label || label[i] < 0) continue;
        nv++;
        if (seen < 0) seen = label[i];
        else if (label[i] != seen) ok = 0;
    }
    if (nvalid) *nvalid = nv;
    return (ok && nv > 0) ? seen : -1;
}

int ipm_pool_overlap(const uint64_t *a, int na, const uint64_t *b, int nb)
{
    if (!a || !b) return 0;
    for (int i = 0; i < na; i++)
        for (int j = 0; j < nb; j++)
            if (a[i] == b[j]) return 1;
    return 0;
}

int ipm_pool_has_dup(const uint64_t *a, int na)
{
    if (!a) return 0;
    for (int i = 0; i < na; i++)
        for (int j = i + 1; j < na; j++)
            if (a[i] == a[j]) return 1;
    return 0;
}
