/**
 * File: src/experiments/host_directory/hitme_maskscan_gf2.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Implementation of the HitMe flip-mask scan's pure half. See the header for
 *   the model and for why this is a separate file.
 *
 *   Design spec: doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md section 4
 *   (verdict rules), section 5 (closure_gate), section 6 (H-A / H-C).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hitme_maskscan_gf2.h"

msgf_verdict_t msgf_mask_verdict(double flip_evict_pct, int have_self,
                                 double self_evict_pct)
{
    if (flip_evict_pct >= MSGF_KERNEL_CUT) return MSGF_V_KERNEL;
    if (flip_evict_pct <= MSGF_NONKERNEL_CUT) {
        if (have_self && self_evict_pct >= MSGF_SELF_CUT)
            return MSGF_V_NONKERNEL;
        return MSGF_V_BUILD_BROKEN;
    }
    return MSGF_V_AMBIGUOUS;
}

const char *msgf_verdict_name(msgf_verdict_t v)
{
    switch (v) {
    case MSGF_V_KERNEL:       return "mask_kernel";
    case MSGF_V_NONKERNEL:    return "mask_nonkernel";
    case MSGF_V_AMBIGUOUS:    return "mask_ambiguous";
    case MSGF_V_BUILD_BROKEN: return "flip_build_broken";
    case MSGF_V_INVALID:      return "mask_invalid";
    case MSGF_V_THIN_BUCKET:  return "thin_bucket";
    default:                  return "mask_unmeasured";
    }
}

int msgf_parse_masks(const char *s, uint32_t *out, int max, int nbits,
                     const char *what)
{
    if (!s || !*s) { fprintf(stderr, "%s: empty list\n", what); return -1; }
    if (nbits < 1 || nbits > MSGF_MAX_BITS) {
        fprintf(stderr, "%s: nbits %d outside 1..%d\n", what, nbits,
                MSGF_MAX_BITS);
        return -1;
    }
    char *copy = strdup(s);
    if (!copy) return -1;
    int n = 0, rc = 0;
    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        while (*tok == ' ' || *tok == '\t') tok++;
        if (!*tok) continue;
        char *end = NULL;
        unsigned long v = strtoul(tok, &end, 0);   /* 0 = 0x hex or decimal */
        while (end && (*end == ' ' || *end == '\t')) end++;
        if (end == tok || *end) {
            fprintf(stderr, "%s: '%s' is not a number\n", what, tok);
            rc = -1; break;
        }
        if (v == 0) {
            fprintf(stderr, "%s: mask 0 is the anchor arm, not a flip\n", what);
            rc = -1; break;
        }
        if (v >> nbits) {
            fprintf(stderr, "%s: mask 0x%lx does not fit in %d set-index "
                    "bits\n", what, v, nbits);
            rc = -1; break;
        }
        if (n >= max) {
            fprintf(stderr, "%s: more than %d masks\n", what, max);
            rc = -1; break;
        }
        out[n++] = (uint32_t)v;
    }
    free(copy);
    if (rc) return -1;
    if (!n) { fprintf(stderr, "%s: no masks\n", what); return -1; }
    return n;
}

void msgf_basis_init(msgf_basis_t *B) { memset(B, 0, sizeof *B); }

/* Gaussian elimination, one descending pass over the pivots. */
int msgf_basis_add(msgf_basis_t *B, uint32_t v)
{
    for (int k = MSGF_MAX_BITS - 1; k >= 0; k--) {
        if (!((v >> k) & 1u)) continue;
        if (!B->piv[k]) { B->piv[k] = v; B->n++; return 1; }
        v ^= B->piv[k];
    }
    return 0;                                   /* v was 0, or already spanned */
}

int msgf_in_span(const msgf_basis_t *B, uint32_t v)
{
    for (int k = MSGF_MAX_BITS - 1; k >= 0; k--) {
        if (!((v >> k) & 1u)) continue;
        if (!B->piv[k]) return 0;
        v ^= B->piv[k];
    }
    return 1;
}

int msgf_rank(const msgf_basis_t *B, int nbits)
{
    int r = nbits - B->n;
    return r > 0 ? r : 0;
}

uint64_t msgf_classes(int rank)
{
    if (rank < 0) rank = 0;
    if (rank > 63) rank = 63;
    return (uint64_t)1 << rank;
}

int msgf_pairs(const uint32_t *v, int n, uint32_t *out, int max)
{
    int k = 0;
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            if (k >= max) return -1;
            out[k++] = v[i] ^ v[j];
        }
    return k;
}

int msgf_closure_ok(const msgf_basis_t *kernel, const uint32_t *mask,
                    const msgf_verdict_t *verdict, int n, int *first_bad)
{
    if (first_bad) *first_bad = -1;
    for (int i = 0; i < n; i++) {
        if (verdict[i] != MSGF_V_KERNEL && verdict[i] != MSGF_V_NONKERNEL)
            continue;                       /* only definite verdicts bind */
        int pred = msgf_in_span(kernel, mask[i]);
        int meas = (verdict[i] == MSGF_V_KERNEL);
        if (pred != meas) {
            if (first_bad) *first_bad = i;
            return 0;
        }
    }
    return 1;
}
