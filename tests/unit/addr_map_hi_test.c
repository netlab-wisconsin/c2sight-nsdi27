/**
 * File: tests/unit/addr_map_hi_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Pure unit test (no hardware, no root) for the OPTIONAL high table that
 *   doc/specs/2026-08-22-cha-hash-verify-ds.zh.md added to
 *   include/platform/plat_addr_map.h: `c0` + `hi_delta[30..63]`, the pieces
 *   that let plat_addr_cha_of() answer across 1 GiB windows instead of only
 *   inside the one it was measured in.
 *
 *   What each case pins, and what breaks if it stops holding:
 *
 *     - BACKWARD COMPATIBILITY. A v1 addr_map.txt -- no `c0`, no `hidelta` --
 *       still loads, still reports c0 = -1, and plat_addr_cha_of() still
 *       returns -1 outside base_pa's window. Every consumer written before
 *       the fit existed (re_addr_map_probe's congruent-set enumerator,
 *       cha_sieve) depends on that -1 to notice it walked off its page.
 *     - ROUND TRIP. save() then load() reproduces c0 and every hi_delta, and
 *       save() writes NO high-table lines when there is no fit, so a
 *       slice-scan keeps producing byte-identical files.
 *     - THE TWO PATHS AGREE. Inside the measured window, a map WITH a high
 *       table must give exactly the same slice as the same map without one.
 *       If they diverge, one of two published tables is wrong and no
 *       measurement downstream can tell which.
 *     - NO EXTRAPOLATION. A PA that sets a high bit the fit never identified
 *       gets -1, not a guess. This is the one that keeps a map fitted from
 *       256 GiB of installed DRAM from silently answering for an address
 *       above it.
 *
 *   Build/run: make addr_map_hi_test && ./bin/addr_map_hi_test
 */

/* A -DNDEBUG in some other build profile would silently turn every assert()
 * below into a no-op and make this test pass without checking anything. */
#undef NDEBUG

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "platform/plat_addr_map.h"

#define TMP "/tmp/addr_map_hi_test.txt"

/* The measured mnode3 low table (log/addr_map/snc_off_scan_20260822), so the
 * test exercises the real shape rather than a toy 1,2,4,8 identity that would
 * hide an index-off-by-one. */
static const int LOW[24] = {
    1, 2, 20, 8, 1, 18, 13, 6, 1, 2, 13, 27,
    1, 14, 3, 10, 15, 14, 3, 25, 15, 13, 3, 10
};
/* The fit from log/cha_hash_verify/full64_*: c0 = 0, bits 30..37. */
static const int HI[8] = { 5, 14, 9, 3, 6, 7, 13, 14 };

static void fill_low(plat_addr_map_t *m)
{
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        m->delta[b] = LOW[b - PLAT_ADDR_BIT_LO];
}

/* The model, written out by hand -- a second implementation, so a sign or
 * index slip in plat_addr_map.c cannot agree with itself. */
static int model(uint64_t pa)
{
    int c = 0;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        if (pa & (1ULL << b)) c ^= LOW[b - PLAT_ADDR_BIT_LO];
    for (int b = 30; b <= 37; b++)
        if (pa & (1ULL << b)) c ^= HI[b - 30];
    return c;
}

static void test_v1_file_still_loads_and_still_refuses(void)
{
    FILE *f = fopen(TMP, "w");
    assert(f);
    fprintf(f, "# plat_addr_map v1\nbase_pa 0x2180000000\nbase_cha 9\n"
               "sock 1\nnode 1\nnslice 32\nlinear 1\nlin_tested 532\n"
               "lin_ok 532\nset_lo 0\nset_hi 0\n");
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        fprintf(f, "delta %d %d\n", b, LOW[b - PLAT_ADDR_BIT_LO]);
    fclose(f);

    plat_addr_map_t m;
    assert(plat_addr_map_load(&m, TMP) == 0);
    assert(m.base_cha == 9);
    assert(m.c0 == -1);                       /* no fit in a v1 file */
    assert(plat_addr_base_cha_of(&m, 0x2180000000ULL) == -1);

    /* Inside the window: answers. Outside: refuses. */
    assert(plat_addr_cha_of(&m, 0x2180000000ULL) == 9);
    assert(plat_addr_cha_of(&m, 0x2180000040ULL) == (9 ^ LOW[0]));
    assert(plat_addr_cha_of(&m, 0x2200000000ULL) == -1);
    assert(plat_addr_cha_of(&m, 0x0080000000ULL) == -1);

    /* A byte address inside a line is the same line. */
    assert(plat_addr_cha_of(&m, 0x2180000000ULL + 63) == 9);
    printf("  ok v1 file loads, c0 = -1, cha_of still window-scoped\n");
}

static void test_round_trip(void)
{
    plat_addr_map_t m, n;
    plat_addr_map_init(&m);
    m.base_pa = 0x2180000000ULL;
    m.base_cha = 9;
    m.sock = 1; m.node = 1; m.nslice = 32; m.linear = 1;
    fill_low(&m);

    /* No fit -> the file must carry no high-table lines at all. */
    assert(plat_addr_map_save(&m, TMP) == 0);
    {
        char line[256];
        FILE *f = fopen(TMP, "r");
        assert(f);
        while (fgets(line, sizeof line, f))
            assert(strncmp(line, "hidelta", 7) != 0 && strncmp(line, "c0", 2) != 0);
        fclose(f);
    }
    assert(plat_addr_map_load(&n, TMP) == 0);
    assert(n.c0 == -1);

    /* With a fit -> every entry comes back. */
    m.c0 = 0;
    m.hi_windows = 245;
    m.hi_residual = 0;
    for (int b = 30; b <= 37; b++) m.hi_delta[b] = HI[b - 30];
    assert(plat_addr_map_save(&m, TMP) == 0);
    assert(plat_addr_map_load(&n, TMP) == 0);
    assert(n.c0 == 0);
    assert(n.hi_windows == 245 && n.hi_residual == 0);
    for (int b = 30; b <= 37; b++) assert(n.hi_delta[b] == HI[b - 30]);
    for (int b = 38; b < 64; b++) assert(n.hi_delta[b] == -1);
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        assert(n.delta[b] == LOW[b - PLAT_ADDR_BIT_LO]);
    printf("  ok save/load round trip, both with and without a fit\n");
}

static void test_both_paths_agree_inside_the_window(void)
{
    plat_addr_map_t v1, v2;
    plat_addr_map_init(&v1);
    v1.base_pa = 0x2180000000ULL;
    v1.base_cha = model(0x2180000000ULL);
    v1.sock = 1; v1.node = 1; v1.nslice = 32; v1.linear = 1;
    fill_low(&v1);

    v2 = v1;
    v2.c0 = 0;
    for (int b = 30; b <= 37; b++) v2.hi_delta[b] = HI[b - 30];

    unsigned s = 12345;
    for (int i = 0; i < 4096; i++) {
        s = s * 1103515245u + 12345u;
        uint64_t pa = 0x2180000000ULL | ((uint64_t)s & PLAT_ADDR_WIN_MASK);
        int a = plat_addr_cha_of(&v1, pa);
        int b = plat_addr_cha_of(&v2, pa);
        assert(a >= 0 && a == b);
        assert(a == model(pa));
    }
    printf("  ok 4096 in-window addresses: v1 path == high-table path == model\n");
}

static void test_cross_window_and_base(void)
{
    plat_addr_map_t m;
    plat_addr_map_init(&m);
    m.base_pa = 0x2180000000ULL;
    m.base_cha = model(0x2180000000ULL);
    m.sock = 1; m.node = 1; m.nslice = 32; m.linear = 1;
    fill_low(&m);
    m.c0 = 0;
    for (int b = 30; b <= 37; b++) m.hi_delta[b] = HI[b - 30];

    /* Every 1 GiB window the fit covers, at four offsets each. */
    for (uint64_t win = 0; win < 256; win++) {
        uint64_t base = win << 30;
        assert(plat_addr_base_cha_of(&m, base) == model(base));
        for (int i = 0; i < 4; i++) {
            uint64_t pa = base | ((uint64_t)(i * 0x3C0F40) & PLAT_ADDR_WIN_MASK);
            assert(plat_addr_cha_of(&m, pa) == model(pa));
        }
    }
    printf("  ok 256 windows x 4 offsets across window boundaries\n");
}

static void test_no_extrapolation(void)
{
    plat_addr_map_t m;
    plat_addr_map_init(&m);
    m.base_pa = 0;
    m.base_cha = 0;
    m.sock = 1; m.node = 1; m.nslice = 32; m.linear = 1;
    fill_low(&m);
    m.c0 = 0;
    for (int b = 30; b <= 37; b++) m.hi_delta[b] = HI[b - 30];

    /* Bit 38 was never identified: any PA that sets it is refused, at every
     * entry point, however ordinary the rest of the address looks. */
    assert(plat_addr_base_cha_of(&m, 1ULL << 38) == -1);
    assert(plat_addr_cha_of(&m, (1ULL << 38) | 0x40) == -1);
    assert(plat_addr_cha_of(&m, (1ULL << 45)) == -1);
    /* ... and clearing it brings the answer straight back. */
    assert(plat_addr_cha_of(&m, 0x40) == model(0x40));

    /* A missing LOW delta is refused the same way. */
    plat_addr_map_t g = m;
    g.delta[13] = -1;
    assert(plat_addr_cha_of(&g, 1ULL << 13) == -1);
    assert(plat_addr_cha_of(&g, 1ULL << 14) == model(1ULL << 14));
    printf("  ok unidentified high bit and missing low delta both give -1\n");
}

static void test_hdm_bit38_after_fit(void)
{
    plat_addr_map_t m;
    plat_addr_map_init(&m);
    m.base_pa = 0; m.base_cha = 0;
    m.sock = 1; m.node = 1; m.nslice = 32; m.linear = 1;
    fill_low(&m);
    m.c0 = 0;
    for (int b = 30; b <= 37; b++) m.hi_delta[b] = HI[b - 30];
    m.hi_delta[38] = 11;                       /* what the merged fit will add */

    /* The device HDM starts at 0x4080000000 = window 0x102. Window bit i is PA
     * bit 30+i, so 0x102 (bits 1 and 8) means PA bits 31 and 38 -- NOT bit 30.
     * An HDM line is now answered, and equals the hand-computed model. */
    uint64_t pa = (0x102ULL << 30) | 0x40;
    int base = HI[1] ^ 11;
    int want = model(0x40) ^ base;
    assert(plat_addr_base_cha_of(&m, pa) == base);
    assert(plat_addr_cha_of(&m, pa) == want);
    /* Bit 39 is still unknown: refused, not extrapolated. */
    assert(plat_addr_cha_of(&m, pa | (1ULL << 39)) == -1);

    /* Round trip through the file format keeps bit 38. */
    char path[] = "/tmp/addr_map_hi_test_38_XXXXXX";
    int fd = mkstemp(path); assert(fd >= 0); close(fd);
    assert(plat_addr_map_save(&m, path) == 0);
    plat_addr_map_t r; plat_addr_map_init(&r);
    assert(plat_addr_map_load(&r, path) == 0);
    assert(r.hi_delta[38] == 11 && r.hi_delta[39] == -1);
    assert(plat_addr_cha_of(&r, pa) == want);
    unlink(path);
    printf("  ok hidelta 38 makes an HDM PA computable, bit 39 still refused\n");
}

/* plat_addr_map_rebase: the walker solver starts from base_pa, so a family
 * for a window the run allocated needs the map MOVED there -- base_pa to the
 * page base, base_cha from the high table, everything else carried over. */
static void test_rebase(void)
{
    plat_addr_map_t m, r;
    plat_addr_map_init(&m);
    m.base_pa = 0x2180000000ULL;
    m.base_cha = model(0x2180000000ULL);
    m.sock = 1; m.node = 1; m.nslice = 32; m.linear = 1;
    m.set_lo = 6; m.set_hi = 16;
    fill_low(&m);
    m.c0 = 0;
    for (int b = 30; b <= 37; b++) m.hi_delta[b] = HI[b - 30];

    uint64_t w1 = m.base_pa ^ (1ULL << 31);        /* another covered window */
    assert(plat_addr_map_rebase(&m, w1 | 0x12345ULL, &r) == 0);
    assert(r.base_pa == w1);                        /* page base, low bits dropped */
    assert(r.base_cha == plat_addr_base_cha_of(&m, w1));
    assert(r.base_cha == model(w1));
    assert(memcmp(r.delta, m.delta, sizeof m.delta) == 0);
    assert(r.set_lo == 6 && r.set_hi == 16 && r.linear == 1 && r.c0 == 0);
    for (uint64_t off = 0; off < (1ULL << 30); off += 0x3F0C0ULL)
        assert(plat_addr_cha_of(&r, w1 + off) == plat_addr_cha_of(&m, w1 + off));

    /* a window the high table never saw vary is refused, not guessed */
    uint64_t w2 = m.base_pa ^ (1ULL << 40);
    assert(plat_addr_map_rebase(&m, w2, &r) == -1);
    /* no high table -> refused */
    plat_addr_map_t nohi = m; nohi.c0 = -1;
    assert(plat_addr_map_rebase(&nohi, w1, &r) == -1);
    printf("  ok rebase: window moved, low table + set range carried, unreachable refused\n");
}

int main(void)
{
    test_v1_file_still_loads_and_still_refuses();
    test_round_trip();
    test_both_paths_agree_inside_the_window();
    test_cross_window_and_base();
    test_no_extrapolation();
    test_hdm_bit38_after_fit();
    test_rebase();
    unlink(TMP);
    printf("addr_map_hi_test: ALL PASS\n");
    return 0;
}
