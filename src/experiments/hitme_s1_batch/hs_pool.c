/**
 * File: src/experiments/hitme_s1_batch/hs_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The placement arithmetic behind hs_pool.h. Pure over a measured
 *   plat_addr_map_t and the measured PA -> iMC XOR table.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hs_pool.h"
#include "../hitme_bwlat/hb_pool.h"   /* hb_pool_imc_box: ONE measured table */

#define HS_LINE 64ULL

/* plat_addr_set_of() returns this when the set-index range was never
 * verified. plat_addr_map.h documents the value but exports no name for it;
 * a caller that silently fell back to a guessed PA[16:6] would merge visible
 * sets with no diagnostic, so it is spelled out here once. */
#define HS_SET_UNKNOWN 0xFFFFFFFFu

int hs_pool_init(hs_pool_t *p, size_t cap)
{
    if (!p || cap == 0) return -1;
    memset(p, 0, sizeof *p);
    p->virt = calloc(cap, sizeof *p->virt);
    p->phys = calloc(cap, sizeof *p->phys);
    p->set  = calloc(cap, sizeof *p->set);
    p->box  = calloc(cap, sizeof *p->box);
    p->core = calloc(cap, sizeof *p->core);
    if (!p->virt || !p->phys || !p->set || !p->box || !p->core) {
        hs_pool_free(p);
        return -1;
    }
    p->cap   = cap;
    p->cha   = -1;
    p->depth = 0;
    for (size_t i = 0; i < cap; i++) p->core[i] = -1;
    return 0;
}

void hs_pool_free(hs_pool_t *p)
{
    if (!p) return;
    free(p->virt); free(p->phys); free(p->set); free(p->box); free(p->core);
    memset(p, 0, sizeof *p);
}

static int in_skip(const uint64_t *skip, size_t n, uint64_t pa)
{
    for (size_t i = 0; i < n; i++) if (skip[i] == pa) return 1;
    return 0;
}

size_t hs_pool_fill(hs_pool_t *p, const plat_addr_map_t *m,
                    void *vbase, uint64_t pbase, uint64_t bytes,
                    const hs_pool_req_t *req,
                    const uint64_t *skip_phys, size_t nskip)
{
    if (!p || !m || !vbase || !req) return 0;
    if (req->depth <= 0 || req->depth > HS_MAX_DEPTH) return 0;
    if (req->only_set >= 0 && req->exclude_set >= 0) return 0;

    uint64_t step = req->step ? req->step : HS_LINE;
    if (step % HS_LINE) return 0;

    uint32_t nsets = plat_addr_nsets(m);
    if (nsets == 0 || nsets > HS_MAX_SETS) return 0;

    /* Per-set accounting. The box cap is the balanced share, rounded up: with
     * the CHA fixed the pool sees exactly two boxes, so this is d/2 each. */
    int  *cnt   = calloc(nsets, sizeof *cnt);
    int (*cbox)[8] = calloc(nsets, sizeof *cbox);
    if (!cnt || !cbox) { free(cnt); free(cbox); return 0; }

    size_t before = p->n;

    /* Two passes over the window. Pass 0 enforces the per-box cap, so the
     * mixture is a CONSTRUCTION; pass 1 tops up any set the cap left short,
     * so a window whose boxes are not evenly represented still reaches depth
     * d -- and the audit then reports the imbalance instead of hiding it. */
    for (int pass = 0; pass < 2 && p->n < p->cap; pass++) {
        for (uint64_t off = 0; off + HS_LINE <= bytes && p->n < p->cap;
             off += step) {
            uint64_t pa = pbase + off;
            int c = plat_addr_cha_of(m, pa);
            if (c < 0 || c != req->cha) continue;

            uint32_t s = plat_addr_set_of(m, pa);
            if (s == HS_SET_UNKNOWN || s >= nsets) continue;
            if (req->only_set    >= 0 && (int)s != req->only_set)    continue;
            if (req->exclude_set >= 0 && (int)s == req->exclude_set) continue;
            if (cnt[s] >= req->depth) continue;

            int box = hb_pool_imc_box(pa);
            if (box < 0 || box > 7) continue;
            if (pass == 0) {
                int cap_box = (req->depth + 1) / 2;   /* two reachable boxes */
                if (cbox[s][box] >= cap_box) continue;
            }
            if (nskip && in_skip(skip_phys, nskip, pa)) continue;

            /* pass 1 must not re-add a line pass 0 already took */
            int dup = 0;
            for (size_t i = before; i < p->n && pass == 1; i++)
                if (p->phys[i] == pa) { dup = 1; break; }
            if (dup) continue;

            p->virt[p->n] = (char *)vbase + off;
            p->phys[p->n] = pa;
            p->set[p->n]  = s;
            p->box[p->n]  = (int8_t)box;
            p->core[p->n] = -1;
            p->n++;
            cnt[s]++;
            cbox[s][box]++;
        }
    }

    p->cha   = req->cha;
    p->depth = req->depth;
    p->nsets = 0;
    p->nsets_short = 0;
    for (uint32_t s = 0; s < nsets; s++) {
        if (cnt[s] == 0) continue;
        if (cnt[s] >= req->depth) p->nsets++;
        else                      p->nsets_short++;
    }

    free(cnt); free(cbox);
    return p->n - before;
}

int hs_pool_shard(hs_pool_t *p, int ncores)
{
    if (!p || ncores <= 0 || ncores > HS_MAX_CORES) return -1;
    if (p->n == 0) return -1;

    /* Round-robin WITHIN each visible set, from a START THAT ROTATES WITH THE
     * SET. Two properties have to hold at once and only the rotation gives
     * both:
     *   - a set's d lines land on min(d, ncores) different cores, so no core's
     *     private cache holds a whole set (the dirty-evict trap of ds 3.7);
     *   - every core gets lines even when d < ncores. Without the rotation,
     *     d = 4 over 8 cores would leave slots 4..7 with EMPTY shards, and the
     *     batch would refuse to start -- which is exactly what the first run
     *     of 2026-08-28 hit.
     * A global round-robin gives neither: it puts a whole set on one core
     * whenever ncores divides d. */
    uint32_t nsets = HS_MAX_SETS;
    int *next = calloc(nsets, sizeof *next);
    int *rot  = calloc(nsets, sizeof *rot);
    int (*per)[HS_MAX_CORES] = calloc(nsets, sizeof *per);
    if (!next || !rot || !per) { free(next); free(rot); free(per); return -1; }
    for (uint32_t s = 0; s < nsets; s++) rot[s] = -1;

    /* The rotation is by the set's RANK among the contributing sets, not by
     * its index. Set indices on one CHA are not dense -- with the CHA hash
     * reading bits inside PA[16:6] they can be congruent modulo the core
     * count, and a rotation by the index would then land every set on the
     * same few slots. Ranking makes consecutive contributing sets start on
     * consecutive cores, so every core is covered as long as there are at
     * least @ncores contributing sets. */
    int rank = 0, worst = 0;
    for (size_t i = 0; i < p->n; i++) {
        uint32_t s = p->set[i];
        if (s >= nsets) { p->core[i] = -1; continue; }
        if (rot[s] < 0) rot[s] = rank++;
        int slot = (rot[s] + next[s]) % ncores;
        next[s]++;
        p->core[i] = (int16_t)slot;
        if (++per[s][slot] > worst) worst = per[s][slot];
    }
    free(next); free(rot); free(per);
    return worst;
}

size_t hs_pool_core_lines(const hs_pool_t *p, int slot,
                          uint32_t *out, size_t max)
{
    if (!p || !out) return 0;
    size_t k = 0;
    for (size_t i = 0; i < p->n && k < max; i++)
        if (p->core[i] == slot) out[k++] = (uint32_t)i;
    return k;
}

void hs_pool_audit(const hs_pool_t *p, const plat_addr_map_t *m,
                   hs_pool_audit_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->depth_min = -1;
    out->depth_max = -1;
    out->max_per_core_set = -1;
    if (!p || !m) return;

    out->n = p->n;
    int *cnt = calloc(HS_MAX_SETS, sizeof *cnt);
    int (*per)[HS_MAX_CORES] = calloc(HS_MAX_SETS, sizeof *per);

    for (size_t i = 0; i < p->n; i++) {
        if (plat_addr_cha_of(m, p->phys[i]) == p->cha) out->n_cha_ok++;
        uint32_t s = plat_addr_set_of(m, p->phys[i]);
        if (s != HS_SET_UNKNOWN) out->n_set_ok++;
        int b = p->box[i];
        if (b >= 0 && b < 8) out->box_count[b]++;
        if (cnt && s < HS_MAX_SETS) cnt[s]++;
        if (per && s < HS_MAX_SETS && p->core[i] >= 0 &&
            p->core[i] < HS_MAX_CORES) {
            int v = ++per[s][p->core[i]];
            if (v > out->max_per_core_set) out->max_per_core_set = v;
        }
    }

    for (int b = 0; b < 8; b++) if (out->box_count[b]) out->nbox_seen++;
    if (out->nbox_seen && out->n) {
        double share = 1.0 / out->nbox_seen;
        for (int b = 0; b < 8; b++) {
            if (!out->box_count[b]) continue;
            double d = (double)out->box_count[b] / (double)out->n - share;
            if (d < 0) d = -d;
            if (d > out->box_imbalance) out->box_imbalance = d;
        }
    }
    if (cnt) {
        for (int s = 0; s < HS_MAX_SETS; s++) {
            if (!cnt[s]) continue;
            if (out->depth_min < 0 || cnt[s] < out->depth_min) out->depth_min = cnt[s];
            if (cnt[s] > out->depth_max) out->depth_max = cnt[s];
        }
    }
    free(cnt); free(per);
}

char *hs_pool_box_vector(const hs_pool_audit_t *a, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    buf[0] = '\0';
    if (!a) return buf;
    size_t k = 0;
    for (int b = 0; b < 8; b++) {
        if (!a->box_count[b]) continue;
        int w = snprintf(buf + k, n - k, "%s%d:%zu", k ? ";" : "", b,
                         a->box_count[b]);
        if (w < 0 || (size_t)w >= n - k) break;
        k += (size_t)w;
    }
    return buf;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

int hs_pool_disjoint(const hs_pool_t *a, const hs_pool_t *b, uint64_t *scratch)
{
    if (!a || !b || !scratch) return 0;
    size_t n = 0;
    for (size_t i = 0; i < a->n; i++) scratch[n++] = a->phys[i];
    for (size_t i = 0; i < b->n; i++) scratch[n++] = b->phys[i];
    if (n < 2) return 1;
    qsort(scratch, n, sizeof *scratch, cmp_u64);
    for (size_t i = 1; i < n; i++)
        if (scratch[i] == scratch[i-1]) return 0;
    return 1;
}

int hs_pool_imc_match(const hs_pool_audit_t *a, const hs_pool_audit_t *b,
                      double tol)
{
    if (!a || !b || a->n == 0 || b->n == 0) return 0;
    for (int box = 0; box < 8; box++) {
        double sa = (double)a->box_count[box] / (double)a->n;
        double sb = (double)b->box_count[box] / (double)b->n;
        double d = sa - sb;
        if (d < 0) d = -d;
        if (d > tol) return 0;
    }
    return 1;
}
