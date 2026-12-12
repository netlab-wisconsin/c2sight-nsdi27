/**
 * File: tests/unit/cha_sieve_test.c
 * Author: Peichen Guo
 * Description:
 *   The pure half of the CHA sieve (coherence/cha_sieve.h), spec
 *   doc/specs/done/2026-08-21-cha-sieve-ds.zh.md §8. No root, no FPGA, no PMON --
 *   plat_cha_open() is never called, only the objects it references link.
 *
 *   Pins:
 *     (1) cha_sieve_heur_pa16_6 over a 1 GiB page emits EXACTLY 8191 lines,
 *         every one sharing PA[16:6] with X, none of them X, ascending and
 *         inside the page. 8191 not 8192 is the whole point: X is never its
 *         own candidate, and a pool that contains X would evict it by hand
 *         and report k = 1.
 *     (2) an X outside the page yields 8192 -- the heuristic is about the
 *         PA bits, not about where X lives.
 *     (3) a too-small @max is an ERROR, not a short pool. A silently
 *         truncated pool reads downstream as "the heuristic is wrong".
 *     (4) the gate_flags encoding (S1=1 .. S5=16, set = PASSED).
 *     (5) k_spread ignores the walks that found no k and needs two samples.
 *     (6) cha_sieve_pick's two-part clarity gate, including the
 *         min_ratio == 0 escape the CHA-bucket caller depends on.
 *     (7) cha_sieve_enumerate against the MEASURED map checked into
 *         results/addr_map_cha_20260821/ -- every line it emits predicts to
 *         the requested (set, CHA), it never emits the victim, and the count
 *         matches the window arithmetic. This is the v2 replacement for (1),
 *         and unlike (1) it is tied to a table that was measured on this SKU.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "coherence/cha_sieve.h"
#include "platform/plat_addr_map.h"

#define GIB (1024ULL * 1024ULL * 1024ULL)

/* The map this repo measured on 2026-08-21 and checked in, so the test runs
 * on a fresh clone with no hardware. */
#define FIXTURE_MAP "results/addr_map_cha_20260821/nail/addr_map.txt"

static void test_heur(void)
{
    const uint64_t page = 4ULL * GIB;           /* 1 GiB aligned */
    static uint64_t out[8192];

    /* X at page offset 0 -> PA[16:6] all zero, the tool's default victim. */
    int n = cha_sieve_heur_pa16_6(page, page, (size_t)GIB, out, 8192);
    assert(n == 8191);
    for (int i = 0; i < n; i++) {
        assert(((out[i] ^ page) & CHA_SIEVE_HEUR_MASK) == 0);
        assert((out[i] & 63ULL) == 0);
        assert(out[i] != page);                  /* never X itself */
        assert(out[i] >= page && out[i] + 64 <= page + GIB);
        if (i) assert(out[i] > out[i - 1]);      /* ascending */
    }
    assert(out[0] == page + CHA_SIEVE_HEUR_STRIDE);

    /* X somewhere in the middle with a non-zero PA[16:6]; the candidates
     * follow X's bits, not the page's. */
    const uint64_t x = page + 0x00ABCDC0ULL;
    n = cha_sieve_heur_pa16_6(x, page, (size_t)GIB, out, 8192);
    assert(n == 8191);
    for (int i = 0; i < n; i++) {
        assert(((out[i] ^ x) & CHA_SIEVE_HEUR_MASK) == 0);
        assert(out[i] != (x & ~63ULL));
    }

    /* X outside the page: nothing to exclude, so the full 8192. */
    n = cha_sieve_heur_pa16_6(9ULL * GIB + 0x1840ULL, page, (size_t)GIB,
                              out, 8192);
    assert(n == 8192);

    /* No silent truncation. */
    assert(cha_sieve_heur_pa16_6(page, page, (size_t)GIB, out, 100) == -1);
    assert(cha_sieve_heur_pa16_6(page, page, (size_t)GIB, NULL, 8192) == -1);
    assert(cha_sieve_heur_pa16_6(page, page, 8, out, 8192) == -1);

    /* A 2 MiB page holds only 16 same-PA[16:6] lines (15 with X in it) --
     * the arithmetic behind the spec's "no 2 MiB fallback". */
    n = cha_sieve_heur_pa16_6(page, page, 2ULL * 1024 * 1024, out, 8192);
    assert(n == 15);
}

static void test_gates(void)
{
    assert(cha_sieve_gate_flags(0, 0, 0, 0, 0) == 0);
    assert(cha_sieve_gate_flags(1, 0, 0, 0, 0) == CHA_SIEVE_S1);
    assert(cha_sieve_gate_flags(0, 1, 0, 0, 0) == CHA_SIEVE_S2);
    assert(cha_sieve_gate_flags(0, 0, 1, 0, 0) == CHA_SIEVE_S3);
    assert(cha_sieve_gate_flags(0, 0, 0, 1, 0) == CHA_SIEVE_S4);
    assert(cha_sieve_gate_flags(0, 0, 0, 0, 1) == CHA_SIEVE_S5);
    assert(cha_sieve_gate_flags(1, 1, 1, 1, 1) == CHA_SIEVE_GATES_ALL);
    assert(CHA_SIEVE_GATES_ALL == 31);
    /* any nonzero counts as "passed", not just 1 */
    assert(cha_sieve_gate_flags(7, 0, -3, 0, 0) == (CHA_SIEVE_S1 | CHA_SIEVE_S3));
}

static void test_k_spread(void)
{
    const int all[5]  = { 24, 25, 23, 26, 24 };
    const int one[5]  = { 24, -1, -1, -1, -1 };
    const int none[5] = { -1, -1, -1, -1, -1 };
    const int part[5] = { 24, -1, 40, 0, 25 };   /* 0 and -1 both mean "no k" */

    assert(cha_sieve_k_spread(all, 5) == 3);
    assert(cha_sieve_k_spread(one, 5) == -1);    /* one sample is not a spread */
    assert(cha_sieve_k_spread(none, 5) == -1);
    assert(cha_sieve_k_spread(part, 5) == 16);
    assert(cha_sieve_k_spread(NULL, 5) == -1);
    assert(cha_sieve_k_spread(all, 0) == -1);
}

static void test_pick(void)
{
    uint64_t best = 0, second = 0;
    uint64_t c[8] = { 0, 3, 64, 0, 1, 0, 0, 0 };

    /* K = 64 -> min_best 16, runner-up factor 2. 64 vs 3 is clear. */
    assert(cha_sieve_pick(c, 8, 16, 2, &best, &second) == 2);
    assert(best == 64 && second == 3);

    /* A close runner-up fails the 2x test but still reports the raw pair. */
    uint64_t d[4] = { 40, 30, 0, 0 };
    assert(cha_sieve_pick(d, 4, 16, 2, &best, &second) == -1);
    assert(best == 40 && second == 30);
    /* ... and min_ratio == 0 is the escape the CHA-bucket caller relies on. */
    assert(cha_sieve_pick(d, 4, 16, 0, &best, &second) == 0);

    /* Too few inserts: the hammer never landed. */
    uint64_t e[4] = { 8, 0, 0, 0 };
    assert(cha_sieve_pick(e, 4, 16, 2, &best, &second) == -1);
    assert(best == 8 && second == 0);

    /* An all-zero column has no winner, even with the gate wide open. */
    uint64_t z[4] = { 0, 0, 0, 0 };
    assert(cha_sieve_pick(z, 4, 0, 0, &best, &second) == -1);
    assert(best == 0 && second == 0);
    assert(cha_sieve_pick(NULL, 4, 0, 0, &best, &second) == -1);
    assert(cha_sieve_pick(c, 0, 0, 0, &best, &second) == -1);
}

static void test_enumerate(void)
{
    plat_addr_map_t m;
    static volatile uint64_t *out[2048];
    static uint64_t ids[2048];

    plat_addr_map_init(&m);
    if (plat_addr_map_load(&m, FIXTURE_MAP) != 0) {
        /* Run from somewhere other than the repo root. Say so rather than
         * passing quietly: a skipped test that prints PASS is worse than no
         * test at all. */
        printf("cha_sieve_test: SKIP test_enumerate (%s not readable from cwd)\n",
               FIXTURE_MAP);
        return;
    }
    assert(m.set_lo == 6 && m.set_hi == 16);   /* the fixture is a VERIFIED map */
    assert(m.linear == 1);

    /* A fake window base: enumerate does pointer arithmetic and never
     * dereferences, so no memory has to exist behind it. */
    char *page = (char *)0x100000000ULL;

    const uint64_t vid  = 1024;
    const uint64_t pa_x = m.base_pa + vid * 64ULL;
    const int      cha  = plat_addr_cha_of(&m, pa_x);
    const uint32_t set  = plat_addr_set_of(&m, pa_x);
    assert(cha >= 0);
    assert(set != 0xFFFFFFFFu);

    int n = cha_sieve_enumerate(&m, page, (size_t)GIB, set, cha,
                                m.set_lo, m.set_hi, vid, out, ids, 2048);
    /* 1 GiB / 64 B = 2^24 lines; one set index repeats every 2^11 lines, so
     * 8192 lines share the set, and nslice of them share the slice. */
    const int expect = 8192 / m.nslice;
    assert(n > expect - 40 && n < expect + 40);

    for (int i = 0; i < n; i++) {
        uint64_t pa = m.base_pa + ids[i] * 64ULL;
        assert(plat_addr_cha_of(&m, pa) == cha);      /* the slice it claims  */
        assert(plat_addr_set_of(&m, pa) == set);      /* the set it claims    */
        assert(ids[i] != vid);                        /* never the victim     */
        assert(out[i] == (volatile uint64_t *)(page + ids[i] * 64ULL));
        if (i) assert(ids[i] > ids[i - 1]);           /* ascending            */
    }

    /* @max is a cap, not a demand: a caller that wants 32 lines gets 32. */
    assert(cha_sieve_enumerate(&m, page, (size_t)GIB, set, cha,
                               m.set_lo, m.set_hi, vid, out, ids, 32) == 32);

    /* Bad arguments are errors, not empty pools. */
    assert(cha_sieve_enumerate(NULL, page, (size_t)GIB, set, cha,
                               m.set_lo, m.set_hi, vid, out, ids, 32) == -1);
    assert(cha_sieve_enumerate(&m, page, (size_t)GIB, set, -1,
                               m.set_lo, m.set_hi, vid, out, ids, 32) == -1);
    assert(cha_sieve_enumerate(&m, page, (size_t)GIB, set, cha,
                               5, m.set_hi, vid, out, ids, 32) == -1);
}

int main(void)
{
    test_heur();
    test_enumerate();
    test_gates();
    test_k_spread();
    test_pick();
    printf("cha_sieve_test: PASS\n");
    return 0;
}
