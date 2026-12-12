/**
 * File: src/experiments/hitme_bwlat/hb_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The placement arithmetic declared in hb_pool.h. PURE -- no hardware, no
 *   privilege, no globals.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hb_pool.h"

#define HB_LINE 64ULL

static int par(uint64_t pa, const int *bits, int n)
{
    int v = 0;
    for (int i = 0; i < n; i++) v ^= (int)((pa >> bits[i]) & 1u);
    return v;
}

int hb_pool_imc_box(uint64_t pa)
{
    static const int B1[] = { 8, 14, 22 };
    static const int B2[] = { 8, 11, 17, 25 };
    int b1 = par(pa, B1, 3);
    int b2 = par(pa, B2, 4);
    return (b2 << 2) | (b1 << 1);      /* bit 0 is always 0 */
}

int hb_pool_cha_half(int cha)
{
    if (cha < 0) return -1;
    return (cha >= 16) ? 1 : 0;
}

int hb_pool_diff_cha_ok(int x, int y)
{
    if (x < 0 || y < 0 || x == y) return 0;
    return hb_pool_cha_half(x) == hb_pool_cha_half(y);
}

int hb_pool_set_half(const plat_addr_map_t *m, uint64_t pa)
{
    if (!m || m->set_hi <= m->set_lo) return -1;   /* range never verified */
    uint32_t s = plat_addr_set_of(m, pa);
    if (s == 0xFFFFFFFFu) return -1;
    uint32_t nsets = plat_addr_nsets(m);
    if (nsets < 2) return -1;
    return (s >= nsets / 2) ? 1 : 0;
}

int hb_pool_init(hb_pool_t *p, size_t cap)
{
    if (!p || cap == 0) return -1;
    memset(p, 0, sizeof *p);
    p->virt = calloc(cap, sizeof *p->virt);
    p->phys = calloc(cap, sizeof *p->phys);
    if (!p->virt || !p->phys) { hb_pool_free(p); return -1; }
    p->cap = cap;
    return 0;
}

void hb_pool_free(hb_pool_t *p)
{
    if (!p) return;
    free(p->virt); free(p->phys);
    memset(p, 0, sizeof *p);
}

static int match(const plat_addr_map_t *m, uint64_t pa, const hb_pool_req_t *r)
{
    if (r->cha >= 0) {
        int c = plat_addr_cha_of(m, pa);
        if (c < 0 || c != r->cha) return 0;
    }
    if (r->set_half >= 0) {
        int h = hb_pool_set_half(m, pa);
        if (h < 0 || h != r->set_half) return 0;
    }
    if (r->imc_box >= 0 && hb_pool_imc_box(pa) != r->imc_box) return 0;
    return 1;
}

size_t hb_pool_fill(hb_pool_t *p, const plat_addr_map_t *m,
                    void *vbase, uint64_t pbase, uint64_t bytes,
                    const hb_pool_req_t *req)
{
    if (!p || !m || !vbase || !req) return 0;
    uint64_t step = req->step ? req->step : HB_LINE;
    if (step % HB_LINE) step = HB_LINE;
    size_t added = 0;
    for (uint64_t off = 0; off + HB_LINE <= bytes && p->n < p->cap; off += step) {
        uint64_t pa = pbase + off;
        if (!match(m, pa, req)) continue;
        p->virt[p->n] = (char *)vbase + off;
        p->phys[p->n] = pa;
        p->n++; added++;
    }
    return added;
}

static int u64cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static int in_sorted(const uint64_t *v, size_t n, uint64_t k)
{
    if (!v || !n) return 0;
    return bsearch(&k, v, n, sizeof k, u64cmp) != NULL;
}

size_t hb_pool_fill_balanced(hb_pool_t *p, const plat_addr_map_t *m,
                             void *vbase, uint64_t pbase, uint64_t bytes,
                             int cha, int set_half, uint64_t step,
                             const int *boxes, int nbox, size_t want,
                             const uint64_t *skip_phys, size_t nskip)
{
    if (!p || !m || !vbase || !boxes || nbox <= 0 || want == 0) return 0;
    if (nbox > 8) nbox = 8;
    uint64_t st = step ? step : HB_LINE;
    if (st % HB_LINE) st = HB_LINE;

    /* per-box quota, round-robin so a short window truncates every box
     * equally rather than filling box 0 and starving box 2. */
    size_t quota = (want + (size_t)nbox - 1) / (size_t)nbox;
    size_t got[8] = { 0 };
    size_t added = 0;

    hb_pool_req_t r = { .cha = cha, .set_half = set_half, .imc_box = -1, .step = st };
    for (uint64_t off = 0; off + HB_LINE <= bytes && added < want && p->n < p->cap;
         off += st) {
        uint64_t pa = pbase + off;
        if (!match(m, pa, &r)) continue;
        if (in_sorted(skip_phys, nskip, pa)) continue;
        int box = hb_pool_imc_box(pa);
        int slot = -1;
        for (int i = 0; i < nbox; i++) if (boxes[i] == box) { slot = i; break; }
        if (slot < 0) continue;                 /* box outside the plan     */
        if (got[slot] >= quota) continue;
        p->virt[p->n] = (char *)vbase + off;
        p->phys[p->n] = pa;
        p->n++; got[slot]++; added++;
    }
    return added;
}

size_t hb_pool_take(hb_pool_t *p, size_t *cursor, size_t n,
                    void **out_virt, uint64_t *out_phys)
{
    if (!p || !cursor || !out_virt || !out_phys) return 0;
    size_t got = 0;
    while (got < n && *cursor < p->n) {
        out_virt[got] = p->virt[*cursor];
        out_phys[got] = p->phys[*cursor];
        (*cursor)++; got++;
    }
    return got;
}

void hb_pool_audit(const hb_pool_t *p, const plat_addr_map_t *m,
                   int cha, int set_half, hb_pool_audit_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!p || !m) return;
    out->n = p->n;
    for (size_t i = 0; i < p->n; i++) {
        uint64_t pa = p->phys[i];
        if (cha < 0 || plat_addr_cha_of(m, pa) == cha) out->n_cha_ok++;
        if (set_half < 0 || hb_pool_set_half(m, pa) == set_half) out->n_half_ok++;
        int b = hb_pool_imc_box(pa);
        if (b >= 0 && b < 8) out->box_count[b]++;
    }
    int seen = 0;
    for (int b = 0; b < 8; b++) if (out->box_count[b]) seen++;
    if (seen && p->n) {
        double want = 1.0 / (double)seen, worst = 0.0;
        for (int b = 0; b < 8; b++) {
            if (!out->box_count[b]) continue;
            double share = (double)out->box_count[b] / (double)p->n;
            double d = share > want ? share - want : want - share;
            if (d > worst) worst = d;
        }
        out->box_imbalance = worst;
    }
}

char *hb_pool_box_vector(const hb_pool_audit_t *a, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    buf[0] = '\0';
    if (!a) return buf;
    size_t used = 0;
    for (int b = 0; b < 8; b++) {
        if (!a->box_count[b]) continue;
        char tmp[48];
        int k = snprintf(tmp, sizeof tmp, "%s%d:%zu", used ? ";" : "", b,
                         a->box_count[b]);
        if (k < 0 || used + (size_t)k + 1 >= n) break;
        memcpy(buf + used, tmp, (size_t)k);
        used += (size_t)k;
        buf[used] = '\0';
    }
    if (used == 0 && n > 1) { buf[0] = '-'; buf[1] = '\0'; }
    return buf;
}

int hb_pool_disjoint(const hb_pool_t *a, const hb_pool_t *b, uint64_t *scratch)
{
    if (!a || !b || !scratch) return 0;
    size_t n = 0;
    for (size_t i = 0; i < a->n; i++) scratch[n++] = a->phys[i];
    for (size_t i = 0; i < b->n; i++) scratch[n++] = b->phys[i];
    if (n < 2) return 1;
    qsort(scratch, n, sizeof *scratch, u64cmp);
    for (size_t i = 1; i < n; i++) if (scratch[i] == scratch[i - 1]) return 0;
    return 1;
}
