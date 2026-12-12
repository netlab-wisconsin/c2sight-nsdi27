/**
 * File: tests/unit/dcoh_geom_test.c
 * Pins dg_family (spec 2026-08-24-dcoh-geometry-ds §3.2, §5.3 G-A): the
 * families the probe hands to the walker are exactly the affine subspaces the
 * spec names, every address stays inside the 1 GiB window, and the golden
 * digest is plat_walk_acc's.  No hardware.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "experiments/dcoh_geometry/dg_family.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) {                                                     \
            fails++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

#define WIN 0x21c0000000ull            /* a 1 GiB-aligned window, like the assoc run */
#define GIB (1ull << 30)

static int popcount64(uint64_t x) { int n = 0; while (x) { n += (int)(x & 1); x >>= 1; } return n; }

static void t_bits(void)
{
    dg_family_t f; int bits[3] = { 29, 28, 27 };
    CHECK(dg_family_bits(&f, "T29.28.27", WIN + 0x1000, bits, 3) == 0, "bits ok");
    CHECK(f.w.m == 3 && f.nlines == 8, "m=%d n=%u", f.w.m, f.nlines);
    CHECK(f.w.basis[0] == (1ull << 29) && f.w.basis[2] == (1ull << 27), "masks");
    CHECK(strcmp(f.name, "T29.28.27") == 0, "name %s", f.name);
    CHECK(dg_family_check(&f, WIN, GIB) == 0, "G-A");
    /* every address = base with only bits {29,28,27} changed */
    const uint64_t three = (1ull << 29) | (1ull << 28) | (1ull << 27);
    for (uint32_t i = 0; i < 8; i++) {
        uint64_t a = dg_family_addr(&f, i);
        CHECK(((a ^ (WIN + 0x1000)) & ~three) == 0, "addr %u touches a bit outside {29,28,27}", i);
        CHECK(a == plat_walk_addr(&f.w, i, 0), "addr==golden");
    }
    CHECK(dg_family_acc(&f, 8) == plat_walk_acc(&f.w, 8, 0), "acc==golden");
}

static void t_flip(void)
{
    dg_family_t f; int fixed[3] = { 29, 28, 27 };
    CHECK(dg_family_flip(&f, WIN, fixed, 3, 12) == 0, "flip ok");
    CHECK(f.w.m == 4 && f.nlines == 16, "m=%d", f.w.m);
    CHECK(strcmp(f.name, "b12") == 0, "name %s", f.name);
    int with = 0;
    for (uint32_t i = 0; i < 16; i++) if (dg_family_addr(&f, i) & (1ull << 12)) with++;
    CHECK(with == 8, "PA[12] set in %d of 16 (want 8)", with);
    /* a flip bit inside the fixed set is refused, so is one outside [6,29] */
    CHECK(dg_family_flip(&f, WIN, fixed, 3, 28) != 0, "dup bit refused");
    CHECK(f.nlines == 0 && dg_family_check(&f, WIN, GIB) != 0, "refused family must not pass G-A");
    CHECK(dg_family_flip(&f, WIN, fixed, 3, 30) != 0, "bit 30 refused");
    CHECK(f.nlines == 0 && dg_family_check(&f, WIN, GIB) != 0, "refused family must not pass G-A");
    CHECK(dg_family_flip(&f, WIN, fixed, 3, 5) != 0, "bit 5 refused");
    CHECK(f.nlines == 0 && dg_family_check(&f, WIN, GIB) != 0, "refused family must not pass G-A");
}

static void t_pair(void)
{
    dg_family_t f; int fixed[3] = { 29, 28, 27 };
    CHECK(dg_family_pair(&f, WIN, fixed, 3, 12, 20) == 0, "pair ok");
    CHECK(f.w.basis[3] == ((1ull << 12) | (1ull << 20)), "pair mask 0x%" PRIx64, f.w.basis[3]);
    CHECK(strcmp(f.name, "b12^b20") == 0, "name %s", f.name);
    /* the pair mask flips PA[12] and PA[20] TOGETHER: each bit is set on exactly
     * 8 of the 16 lines, and PA[12] ^ PA[20] is the same on every line as on BASE */
    int n12 = 0, n20 = 0, par0 = (int)((WIN >> 12) & 1) ^ (int)((WIN >> 20) & 1);
    for (uint32_t i = 0; i < 16; i++) {
        uint64_t a = dg_family_addr(&f, i);
        n12 += (int)((a >> 12) & 1); n20 += (int)((a >> 20) & 1);
        int par = (int)((a >> 12) & 1) ^ (int)((a >> 20) & 1);
        CHECK(par == par0, "PA[12]^PA[20] changed at i=%u", i);
    }
    CHECK(n12 == 8 && n20 == 8, "PA[12] set on %d, PA[20] on %d of 16 (want 8/8)", n12, n20);
    CHECK(dg_family_check(&f, WIN, GIB) == 0, "G-A pair");
    char s[128]; CHECK(dg_family_masks_str(&f, s, sizeof s) == 0, "masks_str");
    CHECK(strcmp(s, "0x20000000;0x10000000;0x8000000;0x101000") == 0, "masks_str = %s", s);
    /* pair with a bit that is already fixed is refused */
    CHECK(dg_family_pair(&f, WIN, fixed, 3, 28, 12) != 0, "pair with a fixed bit refused");
    CHECK(f.nlines == 0 && dg_family_check(&f, WIN, GIB) != 0, "refused family must not pass G-A");
}

static void t_prefix(void)
{
    dg_family_t f; int bits[4] = { 29, 28, 27, 26 };
    CHECK(dg_family_prefix(&f, WIN, bits, 4, 5) == 0, "prefix ok");
    CHECK(f.w.m == 4 && f.nlines == 5, "m=%d n=%u", f.w.m, f.nlines);
    CHECK(strcmp(f.name, "W5") == 0, "name %s", f.name);
    /* the 5 prefix addresses are pairwise distinct (fpga_spec 4.13.3) */
    for (uint32_t i = 0; i < 5; i++) for (uint32_t j = i + 1; j < 5; j++)
        CHECK(dg_family_addr(&f, i) != dg_family_addr(&f, j), "dup %u %u", i, j);
    /* n > 2^m is refused, as is n = 0 */
    CHECK(dg_family_prefix(&f, WIN, bits, 4, 17) != 0, "n > 2^m refused");
    CHECK(f.nlines == 0 && dg_family_check(&f, WIN, GIB) != 0, "refused family must not pass G-A");
    CHECK(dg_family_prefix(&f, WIN, bits, 4, 0) != 0, "n = 0 refused");
    CHECK(f.nlines == 0 && dg_family_check(&f, WIN, GIB) != 0, "refused family must not pass G-A");
}

static void t_calib0_and_check(void)
{
    dg_family_t f;
    CHECK(dg_family_bits(&f, "C0", WIN + 64, NULL, 0) == 0, "C0 ok");
    CHECK(f.w.m == 0 && f.nlines == 1 && dg_family_addr(&f, 0) == WIN + 64, "C0 shape");
    CHECK(dg_family_check(&f, WIN, GIB) == 0, "C0 G-A");
    /* G-A refusals: misaligned base, base outside the window, hand-poked bad masks */
    dg_family_t g = f; g.w.base = WIN + 8;
    CHECK(dg_family_check(&g, WIN, GIB) != 0, "misaligned base refused");
    g = f; g.w.base = WIN + GIB;
    CHECK(dg_family_check(&g, WIN, GIB) != 0, "base outside refused");
    g = f; g.w.m = 1; g.w.basis[0] = 1ull << 30; g.nlines = 2;
    CHECK(dg_family_check(&g, WIN, GIB) != 0, "bit 30 mask refused");
    g = f; g.w.m = 1; g.w.basis[0] = (1ull << 10) | (1ull << 11) | (1ull << 12); g.nlines = 2;
    CHECK(dg_family_check(&g, WIN, GIB) != 0, "3-bit mask refused");
    g = f; g.w.m = 2; g.w.basis[0] = 1ull << 10; g.w.basis[1] = 1ull << 10; g.nlines = 4;
    CHECK(dg_family_check(&g, WIN, GIB) != 0, "duplicate mask refused");
}

static void t_base_offset(void)
{
    uint64_t a = dg_base_offset(20260824, 1), b = dg_base_offset(20260824, 2), c = dg_base_offset(20260824, 1);
    CHECK(a == c, "deterministic");
    CHECK(a != b, "rounds differ");
    CHECK(a < GIB && (a & 63) == 0, "in window, aligned: 0x%" PRIx64, a);
    CHECK(b < GIB && (b & 63) == 0, "in window, aligned: 0x%" PRIx64, b);
    CHECK(popcount64(a ^ b) > 0, "offsets differ");
}

int main(void)
{
    t_bits(); t_flip(); t_pair(); t_prefix(); t_calib0_and_check(); t_base_offset();
    if (fails) { fprintf(stderr, "dcoh_geom_test: %d FAILED\n", fails); return 1; }
    printf("dcoh_geom_test: ok\n");
    return 0;
}
