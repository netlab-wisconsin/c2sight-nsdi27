/**
 * File: src/experiments/device_admission/da_addr.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description: see da_addr.h. Design spec:
 *   doc/specs/2026-09-08-device-allocation-replacement-ds.zh.md sections 2, 3, 5.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "experiments/device_admission/da_addr.h"

/* ---- small helpers -------------------------------------------------------- */

static void why_set(char *why, size_t n, const char *fmt, ...)
{
    va_list ap;
    if (!why || n == 0) return;
    va_start(ap, fmt);
    vsnprintf(why, n, fmt, ap);
    va_end(ap);
}

static int has_bit(const int *v, int n, int b)
{
    for (int i = 0; i < n; i++) if (v[i] == b) return 1;
    return 0;
}

/* ---- CLI bit lists -------------------------------------------------------- */

int da_bits_parse(const char *s, int *out, int max, int lo, int hi)
{
    int n = 0;
    if (!out || max <= 0 || lo > hi) return -1;
    if (!s || !*s) return 0;
    while (*s) {
        char *end;
        long v = strtol(s, &end, 10);
        if (end == s) return -1;
        if (v < lo || v > hi) return -1;
        if (n >= max) return -1;
        if (has_bit(out, n, (int)v)) return -1;   /* a repeated bit is a typo, not a set */
        out[n++] = (int)v;
        s = end;
        if (*s == ',') s++;
        else if (*s) return -1;
    }
    return n;
}

/* ---- geometry ------------------------------------------------------------- */

int da_geom_init(da_geom_t *g, const char *bucket_list, const char *tag_list,
                 int ways, int hmc_lines, char *why, size_t why_len)
{
    if (!g) return -1;
    memset(g, 0, sizeof *g);
    g->nbucket_bits = da_bits_parse(bucket_list, g->bucket_bits, DA_MAX_BITS,
                                    PLAT_ADDR_BIT_LO, PLAT_ADDR_BIT_HI);
    if (g->nbucket_bits <= 0) {
        why_set(why, why_len, "bad --bucket-bits (want a distinct list inside PA[%d:%d])",
                PLAT_ADDR_BIT_HI, PLAT_ADDR_BIT_LO);
        return -1;
    }
    g->ntag_bits = da_bits_parse(tag_list, g->tag_bits, DA_MAX_BITS,
                                 PLAT_ADDR_BIT_LO, PLAT_ADDR_BIT_HI);
    if (g->ntag_bits <= 0) {
        why_set(why, why_len, "bad --tag-bits (want a distinct list inside PA[%d:%d])",
                PLAT_ADDR_BIT_HI, PLAT_ADDR_BIT_LO);
        return -1;
    }
    for (int i = 0; i < g->ntag_bits; i++)
        if (has_bit(g->bucket_bits, g->nbucket_bits, g->tag_bits[i])) {
            why_set(why, why_len, "PA[%d] is in BOTH --bucket-bits and --tag-bits", g->tag_bits[i]);
            return -1;
        }
    if (g->nbucket_bits > 16) {   /* DA_MAX_BUCKET */
        why_set(why, why_len, "%d bucket bits is more than the %d-bucket histogram holds",
                g->nbucket_bits, DA_MAX_BUCKET);
        return -1;
    }
    if (ways <= 0 || hmc_lines <= 0) {
        why_set(why, why_len, "--ways and --hmc-lines must both be positive");
        return -1;
    }
    /* The dcoh_geometry consistency gate, re-checked here so a mistyped CLI
     * cannot silently describe a cache that does not exist. */
    if ((long long)ways << g->nbucket_bits != (long long)hmc_lines) {
        why_set(why, why_len, "geometry does not mesh: ways %d << %d bucket bits = %lld, not --hmc-lines %d",
                ways, g->nbucket_bits, (long long)ways << g->nbucket_bits, hmc_lines);
        return -1;
    }
    g->ways = ways;
    g->hmc_lines = hmc_lines;
    return 0;
}

uint32_t da_bucket_of(const da_geom_t *g, uint64_t pa)
{
    uint32_t b = 0;
    for (int i = 0; i < g->nbucket_bits; i++)
        if (pa & (1ull << g->bucket_bits[i])) b |= 1u << i;
    return b;
}

/* ---- families ------------------------------------------------------------- */

uint64_t da_fam_addr(const da_fam_t *f, uint32_t i) { return plat_walk_addr(&f->w, i, 0); }
uint64_t da_fam_acc(const da_fam_t *f, uint32_t n)  { return plat_walk_acc(&f->w, n, 0); }

int da_fam_masks_str(const da_fam_t *f, char *out, size_t n)
{
    size_t used = 0;
    if (!out || n == 0) return -1;
    out[0] = '\0';
    for (int j = 0; j < f->w.m; j++) {
        int w = snprintf(out + used, n - used, "%s0x%" PRIx64, j ? ";" : "", f->w.basis[j]);
        if (w < 0 || (size_t)w >= n - used) return -1;
        used += (size_t)w;
    }
    return 0;
}

static void fam_init(da_fam_t *f, const char *name, uint64_t base)
{
    memset(f, 0, sizeof *f);
    snprintf(f->name, sizeof f->name, "%s", name);
    f->w.base = base;
    f->w.cha  = -1;
    f->w.set  = PLAT_WALK_SET_FREE;
}

/* Append one basis mask. The ORDER is load-bearing: the walker's counter puts
 * basis[0] in the least significant position, so listing every bucket bit
 * before any tag bit makes one pass sweep all the buckets before it returns to
 * the first one. That spacing is what keeps a bucket's own targets far apart
 * inside the batch. */
static int fam_add(da_fam_t *f, uint64_t mask)
{
    if (f->w.m >= PLAT_WALK_MAX_M) return -1;
    for (int j = 0; j < f->w.m; j++) if (f->w.basis[j] == mask) return -1;
    f->w.basis[f->w.m++] = mask;
    f->w.m_full = f->w.m;
    f->nlines = 1u << f->w.m;
    return 0;
}

/* ---- the plan ------------------------------------------------------------- */

static int ilog2_exact(uint32_t v)
{
    int k = 0;
    if (v == 0 || (v & (v - 1))) return -1;
    while (v > 1) { v >>= 1; k++; }
    return k;
}

int da_plan_build(da_plan_t *pl, const da_geom_t *g,
                  uint64_t win_pa, uint64_t win_bytes,
                  uint32_t batch_lines, uint64_t seed,
                  char *why, size_t why_len)
{
    uint32_t nbuckets;
    int tT, tP, need, split_bit, sep_bit;
    uint64_t base_t;

    if (!pl || !g || g->nbucket_bits <= 0) return -1;
    memset(pl, 0, sizeof *pl);
    nbuckets = 1u << g->nbucket_bits;

    if (batch_lines == 0 || (batch_lines % nbuckets) != 0) {
        why_set(why, why_len, "B=%u does not spread evenly over %u buckets", batch_lines, nbuckets);
        return -1;
    }
    pl->per_bucket = (int)(batch_lines / nbuckets);
    tT = ilog2_exact((uint32_t)pl->per_bucket);
    if (tT < 0) {
        why_set(why, why_len, "B/buckets = %d is not a power of two", pl->per_bucket);
        return -1;
    }
    if (pl->per_bucket > g->ways) {
        why_set(why, why_len,
                "B=%u puts %d targets in a %d-way bucket: the empty arm would replace (ds section 2)",
                batch_lines, pl->per_bucket, g->ways);
        return -1;
    }
    tP = ilog2_exact((uint32_t)g->ways);
    if (tP < 0) {
        why_set(why, why_len, "--ways %d is not a power of two", g->ways);
        return -1;
    }
    /* tag budget: max(tT,tP) within-bucket bits, one separator, at least one
     * seed bit so different seeds are different lines. */
    need = (tT > tP ? tT : tP) + 2;
    if (g->ntag_bits < need) {
        why_set(why, why_len,
                "only %d verified tag bits; B=%u with %d ways needs %d (%d within-bucket + separator + seed)",
                g->ntag_bits, batch_lines, g->ways, need, tT > tP ? tT : tP);
        return -1;
    }
    /* Split the two ports on the HIGHEST bucket bit: each engine then owns a
     * disjoint half of the buckets, so the per-bucket way budget is a per-port
     * property and the two engines never race for a way. */
    split_bit = g->bucket_bits[g->nbucket_bits - 1];
    sep_bit   = g->tag_bits[tT > tP ? tT : tP];

    /* The seed rides on the tag bits above the separator: same constant in T
     * and P, so a new seed moves both sets to new LINES of the SAME buckets. */
    base_t = win_pa;
    {
        uint64_t z = seed * 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        for (int i = (tT > tP ? tT : tP) + 1; i < g->ntag_bits; i++, z >>= 1)
            if (z & 1) base_t |= 1ull << g->tag_bits[i];
    }
    pl->base_t = base_t;
    pl->base_p = base_t | (1ull << sep_bit);
    pl->batch_lines   = batch_lines;
    pl->prefill_lines = (uint32_t)g->ways * nbuckets;
    pl->split_bit = split_bit;
    pl->sep_bit   = sep_bit;
    pl->seed      = seed;

    for (int p = 0; p < DA_NPORT; p++) {
        char nm[24];
        uint64_t off = (p == 1) ? (1ull << split_bit) : 0;   /* index 1 == port 0 */

        snprintf(nm, sizeof nm, "T_p%d", p == 0 ? 1 : 0);
        fam_init(&pl->t[p], nm, pl->base_t | off);
        snprintf(nm, sizeof nm, "P_p%d", p == 0 ? 1 : 0);
        fam_init(&pl->p[p], nm, pl->base_p | off);

        for (int i = 0; i < g->nbucket_bits - 1; i++) {
            if (fam_add(&pl->t[p], 1ull << g->bucket_bits[i]) ||
                fam_add(&pl->p[p], 1ull << g->bucket_bits[i])) {
                why_set(why, why_len, "walker basis overflow on bucket bit PA[%d]", g->bucket_bits[i]);
                return -1;
            }
        }
        for (int i = 0; i < tT; i++)
            if (fam_add(&pl->t[p], 1ull << g->tag_bits[i])) {
                why_set(why, why_len, "walker basis overflow on T tag bit PA[%d]", g->tag_bits[i]);
                return -1;
            }
        for (int i = 0; i < tP; i++)
            if (fam_add(&pl->p[p], 1ull << g->tag_bits[i])) {
                why_set(why, why_len, "walker basis overflow on P tag bit PA[%d]", g->tag_bits[i]);
                return -1;
            }
    }
    if (pl->t[0].nlines + pl->t[1].nlines != batch_lines) {
        why_set(why, why_len, "internal: the two ports cover %u lines, not B=%u",
                pl->t[0].nlines + pl->t[1].nlines, batch_lines);
        return -1;
    }
    (void)win_bytes;
    return 0;
}

/* ---- R_GEOM --------------------------------------------------------------- */

/* One flat histogram entry per bucket. `t` and `p` are line counts; `mark`
 * carries the T addresses so the disjointness test needs no second pass over
 * a sorted list. */
typedef struct { uint16_t t, p; } da_hist_t;

static int addr_ok(uint64_t a, uint64_t win_pa, uint64_t win_bytes)
{
    return (a & 63ull) == 0 && a >= win_pa && a < win_pa + win_bytes;
}

int da_plan_check(const da_plan_t *pl, const da_geom_t *g,
                  uint64_t win_pa, uint64_t win_bytes,
                  da_geom_qc_t *qc, char *why, size_t why_len)
{
    da_hist_t *h = NULL;
    uint64_t *tset = NULL;
    uint32_t nbuckets, nt = 0, np = 0;
    da_geom_qc_t q;
    int rc = -1;

    if (!pl || !g) return -1;
    memset(&q, 0, sizeof q);
    nbuckets = 1u << g->nbucket_bits;
    q.n_buckets = nbuckets;
    q.disjoint = 1;
    q.p_fills = 1;
    q.t_min_per_bucket = q.p_min_per_bucket = 1 << 30;

    h = calloc(nbuckets, sizeof *h);
    tset = calloc(pl->batch_lines ? pl->batch_lines : 1, sizeof *tset);
    if (!h || !tset) { why_set(why, why_len, "out of memory in R_GEOM"); goto out; }

    for (int p = 0; p < DA_NPORT; p++) {
        const da_fam_t *f = &pl->t[p];
        for (uint32_t i = 0; i < f->nlines; i++) {
            uint64_t a = da_fam_addr(f, i);
            if (!addr_ok(a, win_pa, win_bytes)) {
                why_set(why, why_len, "R_GEOM: target 0x%016" PRIx64 " is unaligned or outside the window", a);
                goto out;
            }
            if (nt >= pl->batch_lines) { why_set(why, why_len, "R_GEOM: more targets than B"); goto out; }
            tset[nt++] = a;
            h[da_bucket_of(g, a)].t++;
        }
    }
    for (int p = 0; p < DA_NPORT; p++) {
        const da_fam_t *f = &pl->p[p];
        for (uint32_t i = 0; i < f->nlines; i++) {
            uint64_t a = da_fam_addr(f, i);
            if (!addr_ok(a, win_pa, win_bytes)) {
                why_set(why, why_len, "R_GEOM: prefill 0x%016" PRIx64 " is unaligned or outside the window", a);
                goto out;
            }
            np++;
            h[da_bucket_of(g, a)].p++;
        }
    }
    /* Disjointness. The separator tag bit makes it true by construction, so
     * this is the check that the construction was actually applied -- an O(B)
     * bit test, not an O(B^2) comparison. */
    for (uint32_t i = 0; i < nt; i++)
        if (tset[i] & (1ull << pl->sep_bit)) { q.disjoint = 0; break; }
    for (int p = 0; p < DA_NPORT && q.disjoint; p++) {
        const da_fam_t *f = &pl->p[p];
        for (uint32_t i = 0; i < f->nlines; i++)
            if (!(da_fam_addr(f, i) & (1ull << pl->sep_bit))) { q.disjoint = 0; break; }
    }
    /* T must issue every address exactly once (R_MISS's address half). Within
     * one family the walker cannot repeat -- the masks are independent -- so
     * the only way to duplicate is for the two ports to overlap, which the
     * split bit forbids. Check it rather than assert it. */
    for (uint32_t i = 0; i < nt; i++)
        if (!!(tset[i] & (1ull << pl->split_bit)) != (i >= pl->t[0].nlines)) q.t_dupes++;

    for (uint32_t b = 0; b < nbuckets; b++) {
        if (h[b].t) {
            q.t_buckets_touched++;
            if (h[b].t > q.t_max_per_bucket) q.t_max_per_bucket = h[b].t;
            if (h[b].t < q.t_min_per_bucket) q.t_min_per_bucket = h[b].t;
            if (h[b].p != g->ways) q.p_fills = 0;
        }
        if (h[b].p) {
            q.p_buckets_touched++;
            if (h[b].p > q.p_max_per_bucket) q.p_max_per_bucket = h[b].p;
            if (h[b].p < q.p_min_per_bucket) q.p_min_per_bucket = h[b].p;
        }
    }
    if (q.t_min_per_bucket == 1 << 30) q.t_min_per_bucket = 0;
    if (q.p_min_per_bucket == 1 << 30) q.p_min_per_bucket = 0;

    if (nt != pl->batch_lines) {
        why_set(why, why_len, "R_GEOM: T holds %u lines, not B=%u", nt, pl->batch_lines); goto out;
    }
    if (np != pl->prefill_lines) {
        why_set(why, why_len, "R_GEOM: P holds %u lines, not %u", np, pl->prefill_lines); goto out;
    }
    if (!q.disjoint) { why_set(why, why_len, "R_GEOM: T and P are not disjoint"); goto out; }
    if (q.t_dupes)   { why_set(why, why_len, "R_GEOM: %u targets fall on the wrong port", q.t_dupes); goto out; }
    if (q.t_max_per_bucket > g->ways) {
        why_set(why, why_len, "R_GEOM: a bucket holds %d targets but only %d ways",
                q.t_max_per_bucket, g->ways); goto out;
    }
    if (q.t_buckets_touched != nbuckets || q.t_max_per_bucket != q.t_min_per_bucket) {
        why_set(why, why_len, "R_GEOM: T is not spread evenly (%u/%u buckets, %d..%d per bucket)",
                q.t_buckets_touched, nbuckets, q.t_min_per_bucket, q.t_max_per_bucket); goto out;
    }
    if (!q.p_fills) {
        why_set(why, why_len, "R_GEOM: P does not fill every target bucket to %d ways", g->ways); goto out;
    }
    rc = 0;
out:
    if (qc) *qc = q;
    free(h);
    free(tset);
    return rc;
}
