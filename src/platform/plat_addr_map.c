/**
 * File: src/platform/plat_addr_map.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description: see include/platform/plat_addr_map.h.
 */

#include <immintrin.h>
#include <stdio.h>
#include <string.h>

#include "platform/plat_addr_map.h"

void plat_addr_map_init(plat_addr_map_t *m)
{
    if (!m) return;
    memset(m, 0, sizeof *m);
    m->base_cha = -1;
    m->sock = -1;
    m->node = -1;
    m->c0 = -1;
    for (int b = 0; b < 64; b++) { m->delta[b] = -1; m->hi_delta[b] = -1; }
}

int plat_addr_low_xor(const plat_addr_map_t *m, uint64_t pa)
{
    if (!m) return -1;
    uint64_t low = pa & PLAT_ADDR_WIN_MASK;
    int x = 0;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        if (low & (1ULL << b)) {
            if (m->delta[b] < 0) return -1;
            x ^= m->delta[b];
        }
    return x;
}

int plat_addr_base_cha_of(const plat_addr_map_t *m, uint64_t pa)
{
    if (!m || m->c0 < 0) return -1;
    int c = m->c0;
    for (int b = PLAT_ADDR_BIT_HI + 1; b < 64; b++)
        if (pa & (1ULL << b)) {
            /* -1 here is "this bit never varied over the covered windows",
             * so the fit has nothing to say about it. Refuse rather than
             * extrapolate: an address above the DRAM the fit was taken from
             * is exactly the case this must not answer. */
            if (m->hi_delta[b] < 0) return -1;
            c ^= m->hi_delta[b];
        }
    return c;
}

int plat_addr_map_rebase(const plat_addr_map_t *in, uint64_t window_pa,
                         plat_addr_map_t *out)
{
    if (!in || !out || in->c0 < 0 || in->base_cha < 0) return -1;
    uint64_t base = window_pa & ~((1ULL << (PLAT_ADDR_BIT_HI + 1)) - 1);
    int cha = plat_addr_base_cha_of(in, base);
    if (cha < 0) return -1;
    *out = *in;
    out->base_pa  = base;
    out->base_cha = cha;
    return 0;
}

int plat_addr_cha_of(const plat_addr_map_t *m, uint64_t pa)
{
    if (!m || m->base_cha < 0) return -1;

    /* With a fitted high table the window is no longer a limit: the base of
     * @pa's OWN window is computable. Without one, keep the single-window
     * contract every caller written before the fit existed relies on. */
    int base;
    if (m->c0 >= 0) {
        base = plat_addr_base_cha_of(m, pa);
        if (base < 0) return -1;
        int low = plat_addr_low_xor(m, pa);
        if (low < 0) return -1;
        return base ^ low;
    }

    uint64_t diff = pa ^ m->base_pa;
    /* The 64 B line offset is not part of any slice or set decision, and a
     * caller that hands us a byte address inside a line must not get -1 for
     * it. Everything ABOVE the window is a different 1 GiB page. */
    diff &= ~((1ULL << PLAT_ADDR_BIT_LO) - 1);
    if (diff & ~PLAT_ADDR_WIN_MASK) return -1;
    base = m->base_cha;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        if (diff & (1ULL << b)) {
            if (m->delta[b] < 0) return -1;
            base ^= m->delta[b];
        }
    return base;
}

uint32_t plat_addr_set_of(const plat_addr_map_t *m, uint64_t pa)
{
    if (!m || m->set_hi < m->set_lo || m->set_lo <= 0) return 0xFFFFFFFFu;
    int w = m->set_hi - m->set_lo + 1;
    if (w <= 0 || w > 31) return 0xFFFFFFFFu;
    return (uint32_t)((pa >> m->set_lo) & (((uint64_t)1 << w) - 1));
}

uint32_t plat_addr_nsets(const plat_addr_map_t *m)
{
    if (!m || m->set_hi < m->set_lo || m->set_lo <= 0) return 0;
    int w = m->set_hi - m->set_lo + 1;
    if (w <= 0 || w > 31) return 0;
    return 1u << w;
}

int plat_addr_map_save(const plat_addr_map_t *m, const char *path)
{
    if (!m || !path) return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "# plat_addr_map v1 -- measured PA->CHA slice map, one 1 GiB window\n");
    fprintf(f, "base_pa 0x%llx\n", (unsigned long long)m->base_pa);
    fprintf(f, "base_cha %d\n", m->base_cha);
    fprintf(f, "sock %d\n", m->sock);
    fprintf(f, "node %d\n", m->node);
    fprintf(f, "nslice %d\n", m->nslice);
    fprintf(f, "linear %d\n", m->linear);
    fprintf(f, "lin_tested %d\n", m->lin_tested);
    fprintf(f, "lin_ok %d\n", m->lin_ok);
    fprintf(f, "set_lo %d\n", m->set_lo);
    fprintf(f, "set_hi %d\n", m->set_hi);
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        fprintf(f, "delta %d %d\n", b, m->delta[b]);
    /* The high table is written only when a fit produced one, so a map from
     * a slice-scan keeps byte-for-byte the v1 shape it always had. */
    if (m->c0 >= 0) {
        fprintf(f, "c0 %d\n", m->c0);
        fprintf(f, "hi_windows %d\n", m->hi_windows);
        fprintf(f, "hi_residual %d\n", m->hi_residual);
        for (int b = PLAT_ADDR_BIT_HI + 1; b < 64; b++)
            if (m->hi_delta[b] >= 0)
                fprintf(f, "hidelta %d %d\n", b, m->hi_delta[b]);
    }
    int rc = ferror(f) ? -1 : 0;
    if (fclose(f) != 0) rc = -1;
    return rc;
}

int plat_addr_map_load(plat_addr_map_t *m, const char *path)
{
    if (!m || !path) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    plat_addr_map_init(m);
    char line[256];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char key[64];
        long long v;
        int b, d;
        if (sscanf(line, "delta %d %d", &b, &d) == 2) {
            if (b >= 0 && b < 64) m->delta[b] = d;
            continue;
        }
        if (sscanf(line, "hidelta %d %d", &b, &d) == 2) {
            if (b >= 0 && b < 64) m->hi_delta[b] = d;
            continue;
        }
        if (sscanf(line, "%63s %lli", key, &v) != 2) { fclose(f); return -1; }
        if      (!strcmp(key, "base_pa"))    m->base_pa    = (uint64_t)v;
        else if (!strcmp(key, "base_cha"))   m->base_cha   = (int)v;
        else if (!strcmp(key, "sock"))       m->sock       = (int)v;
        else if (!strcmp(key, "node"))       m->node       = (int)v;
        else if (!strcmp(key, "nslice"))     m->nslice     = (int)v;
        else if (!strcmp(key, "linear"))     m->linear     = (int)v;
        else if (!strcmp(key, "lin_tested")) m->lin_tested = (int)v;
        else if (!strcmp(key, "lin_ok"))     m->lin_ok     = (int)v;
        else if (!strcmp(key, "set_lo"))     m->set_lo     = (int)v;
        else if (!strcmp(key, "set_hi"))     m->set_hi     = (int)v;
        else if (!strcmp(key, "c0"))         m->c0          = (int)v;
        else if (!strcmp(key, "hi_windows")) m->hi_windows  = (int)v;
        else if (!strcmp(key, "hi_residual"))m->hi_residual = (int)v;
        else { fclose(f); return -1; }
    }
    int rc = ferror(f) ? -1 : 0;
    fclose(f);
    return rc;
}

/* Read one slot's raw per-CHA counters and mask them exactly the way
 * plat_cha_delta() does. plat_cha_snap_slot() is the cheap sibling of a full
 * snapshot (64 preads instead of ~1 ms) and hands back RAW read-backs, so the
 * 48-bit mask that plat_cha_delta() owns has to be applied here -- this is
 * the one place in the repo that is allowed to, and it is why the primitive
 * lives in a module instead of in each probe. */
static void slot_delta(const uint64_t *a, const uint64_t *b, int64_t *out)
{
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        uint64_t d = (b[i] - a[i]) & 0xFFFFFFFFFFFFULL;
        /* A backwards difference (a glitched read above bit 47, or another
         * process reprogramming the box) shows up as a near-2^48 value. Same
         * trade-off plat_cha_delta() documents: clamp it rather than let it
         * win an argmax. */
        out[i] = (d >> 44) ? 0 : (int64_t)d;
    }
}

int plat_addr_cha_probe(plat_cha_t *h, int sock, int slot,
                        volatile uint64_t *va, int k,
                        int64_t *hit, int64_t *runner)
{
    uint64_t s0[PLAT_CHA_MAX], s1[PLAT_CHA_MAX];
    int64_t  d[PLAT_CHA_MAX];
    volatile uint64_t sink = 0;

    if (!h || !va || k < 4) return -1;

    plat_cha_snap_slot(h, sock, slot, s0);
    plat_cha_shutter(h, 0);
    for (int i = 0; i < k; i++) {
        sink += *va;
        _mm_clflush((const void *)va);
        _mm_mfence();
    }
    plat_cha_shutter(h, 1);
    plat_cha_snap_slot(h, sock, slot, s1);
    (void)sink;

    slot_delta(s0, s1, d);
    int best = -1;
    int64_t bv = 0, sv = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        if (d[i] > bv)      { sv = bv; bv = d[i]; best = i; }
        else if (d[i] > sv) { sv = d[i]; }
    }
    if (hit)    *hit = bv;
    if (runner) *runner = sv;
    if (best < 0 || bv < k / 4 || bv < 2 * sv) return -1;
    return best;
}
