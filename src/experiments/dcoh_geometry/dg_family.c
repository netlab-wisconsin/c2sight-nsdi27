/**
 * File: src/experiments/dcoh_geometry/dg_family.c
 * Description: see dg_family.h. Design spec: doc/specs/2026-08-24-dcoh-geometry-ds.zh.md §3.2-3.5.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "experiments/dcoh_geometry/dg_family.h"

static int bit_ok(int b) { return b >= DG_BIT_LO && b <= DG_BIT_HI; }

static void init(dg_family_t *f, const char *name, uint64_t base)
{
    memset(f, 0, sizeof *f);
    snprintf(f->name, sizeof f->name, "%s", name);
    f->w.base = base;
    f->w.cha = -1;
    f->w.set = PLAT_WALK_SET_FREE;
}

static int add_mask(dg_family_t *f, uint64_t mask)
{
    if (f->w.m >= PLAT_WALK_MAX_M) return -1;
    for (int j = 0; j < f->w.m; j++) if (f->w.basis[j] == mask) return -1;
    f->w.basis[f->w.m++] = mask;
    return 0;
}

int dg_family_bits(dg_family_t *f, const char *name, uint64_t base, const int *bits, int nbits)
{
    if (!f || nbits < 0 || nbits > PLAT_WALK_MAX_M || (nbits > 0 && !bits)) return -1;
    init(f, name, base);
    for (int j = 0; j < nbits; j++) {
        if (!bit_ok(bits[j]) || add_mask(f, 1ull << bits[j]) != 0) return -1;
    }
    f->w.m_full = f->w.m;
    f->nlines = 1u << f->w.m;
    return 0;
}

int dg_family_flip(dg_family_t *f, uint64_t base, const int *fixed, int nfixed, int b)
{
    char name[32]; snprintf(name, sizeof name, "b%d", b);
    if (dg_family_bits(f, name, base, fixed, nfixed) != 0) return -1;
    if (!bit_ok(b) || add_mask(f, 1ull << b) != 0) { memset(f, 0, sizeof *f); return -1; }
    f->w.m_full = f->w.m; f->nlines = 1u << f->w.m;
    return 0;
}

int dg_family_pair(dg_family_t *f, uint64_t base, const int *fixed, int nfixed, int b1, int b2)
{
    char name[32]; snprintf(name, sizeof name, "b%d^b%d", b1, b2);
    if (b1 == b2 || !bit_ok(b1) || !bit_ok(b2)) return -1;
    if (dg_family_bits(f, name, base, fixed, nfixed) != 0) return -1;
    for (int j = 0; j < f->w.m; j++)                  /* neither bit may be a fixed bit */
        if (f->w.basis[j] == (1ull << b1) || f->w.basis[j] == (1ull << b2)) { memset(f, 0, sizeof *f); return -1; }
    if (add_mask(f, (1ull << b1) | (1ull << b2)) != 0) { memset(f, 0, sizeof *f); return -1; }
    f->w.m_full = f->w.m; f->nlines = 1u << f->w.m;
    return 0;
}

int dg_family_prefix(dg_family_t *f, uint64_t base, const int *bits, int nbits, uint32_t n)
{
    char name[32]; snprintf(name, sizeof name, "W%u", n);
    if (dg_family_bits(f, name, base, bits, nbits) != 0) return -1;
    if (n == 0 || n > (1u << f->w.m)) { memset(f, 0, sizeof *f); return -1; }
    f->nlines = n;
    return 0;
}

static int popcount(uint64_t x) { int c = 0; while (x) { c += (int)(x & 1); x >>= 1; } return c; }

int dg_family_check(const dg_family_t *f, uint64_t win_pa, uint64_t win_bytes)
{
    const uint64_t allowed = ((1ull << (DG_BIT_HI + 1)) - 1) & ~((1ull << DG_BIT_LO) - 1);
    if (!f || f->w.m < 0 || f->w.m > PLAT_WALK_MAX_M) return -1;
    if (f->w.base & 63) return -1;
    if (f->w.base < win_pa || f->w.base >= win_pa + win_bytes) return -1;
    if (f->nlines == 0 || f->nlines > (1u << f->w.m)) return -1;
    for (int j = 0; j < f->w.m; j++) {
        uint64_t k = f->w.basis[j];
        int pc = popcount(k);
        if (k == 0 || (k & ~allowed) || pc > 2) return -1;
        for (int i = 0; i < j; i++) if (f->w.basis[i] == k) return -1;
    }
    for (uint32_t i = 0; i < f->nlines; i++) {
        uint64_t a = dg_family_addr(f, i);
        if (a < win_pa || a >= win_pa + win_bytes || (a & 63)) return -1;
    }
    return 0;
}

uint64_t dg_family_addr(const dg_family_t *f, uint32_t i) { return plat_walk_addr(&f->w, i, 0); }
uint64_t dg_family_acc(const dg_family_t *f, uint32_t n)  { return plat_walk_acc(&f->w, n, 0); }

int dg_family_masks_str(const dg_family_t *f, char *out, size_t n)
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

uint64_t dg_base_offset(uint64_t seed, int round)
{
    uint64_t z = seed * 0x9E3779B97F4A7C15ull + (uint64_t)round * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return (z & ((1ull << 30) - 1)) & ~63ull;
}
