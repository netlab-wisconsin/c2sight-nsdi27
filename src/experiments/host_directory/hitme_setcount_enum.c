/**
 * File: src/experiments/host_directory/hitme_setcount_enum.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description: see hitme_setcount_enum.h.
 */

#include <stdlib.h>
#include <string.h>

#include "hitme_setcount_enum.h"

/* ---- phase A verdicts --------------------------------------------------- */

hsc_bit_verdict_t hsc_bit_verdict(double flip_pct, double self_pct)
{
    if (self_pct < HSC_SELF_CUT) return HSC_BIT_FLIP_BUILD_BROKEN;
    /* Order matters and it is the spec's. "Kept the conflict" is judged
     * RELATIVE to the positive control, because the self arm is what this
     * bucket can do at all; "killed the conflict" is judged ABSOLUTELY,
     * because a few percent of ambient eviction is not evidence of an index
     * bit. Anything between the two is not a verdict. */
    if (flip_pct >= HSC_NONINDEX_FRAC * self_pct) return HSC_BIT_NONINDEX;
    if (flip_pct <= HSC_INDEX_CUT)                return HSC_BIT_INDEX;
    return HSC_BIT_AMBIGUOUS;
}

const char *hsc_bit_verdict_name(hsc_bit_verdict_t v)
{
    switch (v) {
    case HSC_BIT_NONINDEX:          return "bit_nonindex";
    case HSC_BIT_INDEX:             return "bit_inindex";
    case HSC_BIT_FOLDED:            return "folded";
    case HSC_BIT_AMBIGUOUS:         return "ambiguous";
    case HSC_BIT_FLIP_BUILD_BROKEN: return "flip_build_broken";
    case HSC_BIT_N:                 break;
    }
    return "?";
}

int hsc_fold_says_folded(double pair_evict_pct)
{
    return pair_evict_pct >= HSC_FOLD_CUT;
}

uint64_t hsc_classes(int nbits, int h_a, int h_c)
{
    int e = nbits + h_a + h_c;
    if (e < 0 || e > 62) return 0;
    return (uint64_t)1 << e;
}

/* ---- the enumerators ---------------------------------------------------- */

size_t hsc_enum_bit(const plat_addr_map_t *M, uint64_t pa0, size_t nline,
                    int cha, uint32_t set, int bit, int val,
                    size_t skip_id, size_t *out, size_t max)
{
    size_t n = 0;
    if (!M || !out) return 0;
    for (size_t id = 0; id < nline && n < max; id++) {
        uint64_t pa = pa0 + id * 64ULL;
        if (id == skip_id) continue;
        if (bit >= 0 && (int)((pa >> bit) & 1ULL) != (val ? 1 : 0)) continue;
        if (plat_addr_set_of(M, pa) != set) continue;
        if (plat_addr_cha_of(M, pa) != cha) continue;
        out[n++] = id;
    }
    return n;
}

int hsc_enum_all_sets(const plat_addr_map_t *M, uint64_t pa0, size_t nline,
                      int cha, uint32_t skip_set, int fill_k,
                      uint32_t set_mask, uint32_t set_val,
                      size_t *out, size_t max, hsc_fill_t *st)
{
    hsc_fill_t z;
    memset(&z, 0, sizeof z);
    if (st) *st = z;
    if (!M || !out || fill_k < 1) return -1;
    uint32_t nsets = plat_addr_nsets(M);
    if (!nsets) return -1;

    /* One scan of the window fills a per-set slot table; a second pass
     * rotates it into the caller's array. The slot table is heap-allocated
     * because 2048 sets x fill_k is far past anything that belongs on a
     * stack, and because a static array here is exactly the silent
     * truncation spec section 9.2 says manufactures the headline result. */
    size_t nslot = (size_t)nsets * (size_t)fill_k;
    size_t *slot = calloc(nslot, sizeof *slot);
    int    *cnt  = calloc(nsets, sizeof *cnt);
    char   *want = calloc(nsets, 1);
    if (!slot || !cnt || !want) { free(slot); free(cnt); free(want); return -1; }

    int n_sets = 0;
    for (uint32_t s = 0; s < nsets; s++) {
        if (s == skip_set) continue;
        if ((s & set_mask) != set_val) continue;
        want[s] = 1;
        n_sets++;
    }

    for (size_t id = 0; id < nline; id++) {
        uint64_t pa = pa0 + id * 64ULL;
        uint32_t s  = plat_addr_set_of(M, pa);
        if (s >= nsets || !want[s]) continue;
        if (cnt[s] >= fill_k) continue;
        if (plat_addr_cha_of(M, pa) != cha) continue;
        slot[(size_t)s * (size_t)fill_k + (size_t)cnt[s]++] = id;
    }

    size_t n = 0;
    int truncated = 0;
    for (int r = 0; r < fill_k && !truncated; r++)
        for (uint32_t s = 0; s < nsets; s++) {
            if (!want[s] || cnt[s] <= r) continue;
            if (n >= max) { truncated = 1; break; }
            out[n++] = slot[(size_t)s * (size_t)fill_k + (size_t)r];
        }

    int short_sets = 0;
    for (uint32_t s = 0; s < nsets; s++)
        if (want[s] && cnt[s] < fill_k) short_sets++;

    if (st) {
        st->n_lines      = n;
        st->n_sets       = n_sets;
        st->n_sets_short = short_sets;
        st->truncated    = truncated;
    }
    free(slot); free(cnt); free(want);
    return 0;
}

/* ---- phase B2 bisection -------------------------------------------------- */

void hsc_bisect_init(hsc_bisect_t *B)
{
    if (!B) return;
    B->mask = 0; B->val = 0; B->depth = 0;
}

int hsc_bisect_next(const hsc_bisect_t *B, uint32_t victim_set, int nbits,
                    int *bit_out, uint32_t *mask_out,
                    uint32_t *val_same, uint32_t *val_diff)
{
    if (!B || nbits < 1 || nbits > 31) return 0;
    for (int j = 0; j < nbits; j++) {
        uint32_t bit = 1u << j;
        if (B->mask & bit) continue;
        uint32_t vs = victim_set & bit;
        if (bit_out)  *bit_out  = j;
        if (mask_out) *mask_out = B->mask | bit;
        if (val_same) *val_same = B->val | vs;
        if (val_diff) *val_diff = B->val | (vs ^ bit);
        return 1;
    }
    return 0;
}

void hsc_bisect_take(hsc_bisect_t *B, uint32_t mask, uint32_t val)
{
    if (!B) return;
    B->mask = mask; B->val = val;
    B->depth = __builtin_popcount(mask);
}

int hsc_bisect_done(const hsc_bisect_t *B, int nbits)
{
    if (!B || nbits < 1 || nbits > 31) return 0;
    return B->depth >= nbits;
}
