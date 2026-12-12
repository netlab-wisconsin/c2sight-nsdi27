/**
 * File: tests/unit/setcount_enum_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the HitMe set-count scan
 *   (doc/specs/2026-08-22-hitme-set-count-ds.zh.md section 8.7): the two
 *   enumerators, the phase-A verdict rule table, the A2 fold rule, the
 *   `2^(nbits + h_A + h_C)` class reduction, and the phase-B2 bisection
 *   bookkeeping.
 *
 *   WHY THESE AND NOT THE REST. Two of the run's failure modes are pure
 *   logic and no hardware gate can see them: a fill list that is silently
 *   short reads as "no aliasing" (the headline result), and an off-by-one in
 *   the class exponent reads as a measurement. Both live here. The
 *   measurement half -- PMON windows, the two-core build, the eviction
 *   oracle -- needs the rig and stays in hitme_warm_cold_probe.c.
 *
 *   The address map used below is the one MEASURED on this rig
 *   (log/hitme_setxways/confirm_20260822/addr_map.txt), so the half-split
 *   property the probe's half_split_gate checks at run time is also pinned
 *   here at build time. No root, no FPGA, no MSR, no memory touched: every
 *   predicate is arithmetic on physical addresses that are never mapped.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/host_directory/hitme_setcount_enum.h"

static int fails;
#define CHECK(cond, ...) do {                                             \
        if (!(cond)) { fails++;                                           \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                 \
            printf(__VA_ARGS__); printf("\n"); }                          \
    } while (0)

/* the measured table: base_cha 5, 16 slices, set index PA[16:6] */
static const int RIG_DELTA[30] = {
    [6]=1,  [7]=2,  [8]=4,  [9]=8,  [10]=1, [11]=2, [12]=13, [13]=6,
    [14]=1, [15]=2, [16]=13, [17]=11, [18]=1, [19]=14, [20]=3, [21]=10,
    [22]=15, [23]=14, [24]=3, [25]=9, [26]=15, [27]=13, [28]=3, [29]=10,
};

static void rig_map(plat_addr_map_t *M, int set_hi)
{
    plat_addr_map_init(M);
    M->base_pa  = 0xf80000000ULL;
    M->base_cha = 5;
    M->sock = 0; M->node = 0; M->nslice = 16; M->linear = 1;
    M->set_lo = 6; M->set_hi = set_hi;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        M->delta[b] = RIG_DELTA[b];
}

/* ---- the phase-A rule table (spec section 4 phase A) -------------------- */
static void t_bit_verdict(void)
{
    /* the self arm is a precondition, not a tie-breaker: without it a flat
     * flip arm is a broken build, never a discovery */
    CHECK(hsc_bit_verdict(0.0, 79.9) == HSC_BIT_FLIP_BUILD_BROKEN,
          "self below the cut must void the arm");
    CHECK(hsc_bit_verdict(100.0, -1.0) == HSC_BIT_FLIP_BUILD_BROKEN,
          "no self arm at all must void the arm");

    CHECK(hsc_bit_verdict(100.0, 100.0) == HSC_BIT_NONINDEX, "100 vs 100");
    CHECK(hsc_bit_verdict(50.0, 100.0) == HSC_BIT_NONINDEX, "exactly half");
    CHECK(hsc_bit_verdict(49.0, 100.0) == HSC_BIT_AMBIGUOUS, "just under half");
    CHECK(hsc_bit_verdict(5.0, 100.0) == HSC_BIT_INDEX, "at the index cut");
    CHECK(hsc_bit_verdict(5.1, 100.0) == HSC_BIT_AMBIGUOUS, "just over it");
    CHECK(hsc_bit_verdict(0.0, 100.0) == HSC_BIT_INDEX, "flat with a good self");
    /* the nonindex rule is RELATIVE, so a weak-but-working self arm still
     * resolves a flip arm that tracks it */
    CHECK(hsc_bit_verdict(45.0, 80.0) == HSC_BIT_NONINDEX, "45 vs 80");

    CHECK(!strcmp(hsc_bit_verdict_name(HSC_BIT_INDEX), "bit_inindex"), "name");
    CHECK(!strcmp(hsc_bit_verdict_name(HSC_BIT_FOLDED), "folded"), "name");
}

/* ---- A2, whose direction the spec had inverted until 2026-08-22 --------- */
static void t_fold(void)
{
    /* EVICT means the pair mask kept the conflict, i.e. flipping both bits
     * left the index unchanged, i.e. b is XORed into index bit i */
    CHECK(hsc_fold_says_folded(100.0), "a kept conflict is a fold");
    CHECK(hsc_fold_says_folded(50.0), "at the cut");
    CHECK(!hsc_fold_says_folded(49.9), "under the cut is an independent bit");
    CHECK(!hsc_fold_says_folded(0.0), "flat is an independent bit");
}

static void t_classes(void)
{
    CHECK(hsc_classes(11, 0, 0) == 2048, "H1: PA[16:6] and nothing else");
    CHECK(hsc_classes(11, 1, 0) == 4096, "one extra in-index hi bit");
    CHECK(hsc_classes(11, 2, 3) == (1ULL << 16), "h_A and h_C both count");
    CHECK(hsc_classes(11, -1, 0) == 1024, "an A2 fold subtracts");
    CHECK(hsc_classes(11, -12, 0) == 0, "a negative exponent is not reported");
    CHECK(hsc_classes(11, 60, 0) == 0, "an absurd exponent is not reported");
}

/* ---- hsc_enum_bit: the half split half_split_gate checks at run time ---- */
static void t_enum_bit(void)
{
    plat_addr_map_t M;
    rig_map(&M, 16);
    const uint64_t pa0 = M.base_pa;
    const size_t nline = 1u << 22;          /* 256 MiB of PA, never mapped  */
    const int    cha   = 5;
    const uint32_t set = 0;

    size_t *all = malloc(4096 * sizeof *all);
    size_t *lo  = malloc(4096 * sizeof *lo);
    size_t *hi  = malloc(4096 * sizeof *hi);
    if (!all || !lo || !hi) { CHECK(0, "oom"); free(all); free(lo); free(hi); return; }

    size_t n_all = hsc_enum_bit(&M, pa0, nline, cha, set, -1, 0,
                                (size_t)-1, all, 4096);
    CHECK(n_all > 0, "the bucket must not be empty");
    /* 2^22 lines / 16 slices / 2048 sets */
    CHECK(n_all == 128, "bucket holds %zu lines, expected 128", n_all);

    for (size_t i = 0; i < n_all; i++) {
        uint64_t pa = pa0 + all[i] * 64ULL;
        CHECK(plat_addr_cha_of(&M, pa) == cha, "id %zu off-slice", all[i]);
        CHECK(plat_addr_set_of(&M, pa) == set, "id %zu off-set", all[i]);
    }

    for (int b = 17; b <= 21; b++) {        /* the hi bits 2^22 lines reach */
        size_t n0 = hsc_enum_bit(&M, pa0, nline, cha, set, b, 0,
                                 (size_t)-1, lo, 4096);
        size_t n1 = hsc_enum_bit(&M, pa0, nline, cha, set, b, 1,
                                 (size_t)-1, hi, 4096);
        CHECK(n0 + n1 == n_all, "bit %d: %zu + %zu != %zu", b, n0, n1, n_all);
        CHECK(n0 == n1, "bit %d does not halve the bucket: %zu vs %zu",
              b, n0, n1);
        for (size_t i = 0; i < n0; i++)
            CHECK((((pa0 + lo[i] * 64ULL) >> b) & 1) == 0,
                  "bit %d: id %zu is in the wrong half", b, lo[i]);
        for (size_t i = 0; i < n1; i++)
            CHECK((((pa0 + hi[i] * 64ULL) >> b) & 1) == 1,
                  "bit %d: id %zu is in the wrong half", b, hi[i]);
    }

    /* the victim never appears in its own candidate list */
    size_t skip = all[0];
    size_t n_sk = hsc_enum_bit(&M, pa0, nline, cha, set, -1, 0, skip,
                               lo, 4096);
    CHECK(n_sk == n_all - 1, "skip_id dropped %zu lines", n_all - n_sk);
    for (size_t i = 0; i < n_sk; i++)
        CHECK(lo[i] != skip, "skip_id came back anyway");

    /* @max is a hard cap, not a suggestion */
    CHECK(hsc_enum_bit(&M, pa0, nline, cha, set, -1, 0, (size_t)-1, lo, 7) == 7,
          "max not honoured");

    free(all); free(lo); free(hi);
}

/* ---- hsc_enum_all_sets: the two properties phase B depends on ----------- */
static void t_enum_all_sets(void)
{
    plat_addr_map_t M;
    /* a 6-bit set index (64 sets) keeps the test instant while exercising the
     * same rotation; the probe runs it at 11 bits */
    rig_map(&M, 11);
    const uint64_t pa0 = M.base_pa;
    const size_t nline = 1u << 22;
    const int    cha   = 5;
    const uint32_t nsets = plat_addr_nsets(&M);
    const uint32_t skip  = 0;
    const int    fill_k  = 4;

    CHECK(nsets == 64, "nsets=%u", nsets);
    size_t max = (size_t)nsets * (size_t)fill_k;
    size_t *out = malloc(max * sizeof *out);
    if (!out) { CHECK(0, "oom"); return; }

    hsc_fill_t st;
    CHECK(hsc_enum_all_sets(&M, pa0, nline, cha, skip, fill_k, 0, 0,
                            out, max, &st) == 0, "enum_all_sets failed");
    CHECK(st.n_sets == (int)nsets - 1, "n_sets=%d", st.n_sets);
    CHECK(st.n_sets_short == 0, "%d sets were short", st.n_sets_short);
    CHECK(st.truncated == 0, "truncated");
    CHECK(st.n_lines == (size_t)st.n_sets * (size_t)fill_k,
          "n_lines=%zu planned=%zu", st.n_lines,
          (size_t)st.n_sets * (size_t)fill_k);

    /* property 1: every line is on the target slice, and never on the
     * victim's set */
    for (size_t i = 0; i < st.n_lines; i++) {
        uint64_t pa = pa0 + out[i] * 64ULL;
        CHECK(plat_addr_cha_of(&M, pa) == cha, "off-slice line");
        CHECK(plat_addr_set_of(&M, pa) != skip, "the victim's set got filled");
    }

    /* property 2 -- the one the chunk size rests on: any n_sets consecutive
     * entries hold each set at most once */
    int *seen = calloc(nsets, sizeof *seen);
    if (!seen) { CHECK(0, "oom"); free(out); return; }
    for (size_t w = 0; w + (size_t)st.n_sets <= st.n_lines; w += (size_t)st.n_sets) {
        memset(seen, 0, (size_t)nsets * sizeof *seen);
        for (int i = 0; i < st.n_sets; i++) {
            uint32_t s = plat_addr_set_of(&M, pa0 + out[w + (size_t)i] * 64ULL);
            CHECK(!seen[s], "set %u appears twice inside one chunk", s);
            seen[s] = 1;
        }
    }
    free(seen);

    /* no duplicates anywhere */
    for (size_t i = 1; i < st.n_lines; i++)
        for (size_t j = 0; j < i; j++)
            if (out[i] == out[j]) { CHECK(0, "duplicate line id"); i = st.n_lines; break; }

    /* the B2 group filter: one bit fixed halves the set count */
    CHECK(hsc_enum_all_sets(&M, pa0, nline, cha, skip, fill_k, 1u, 0u,
                            out, max, &st) == 0, "group filter failed");
    CHECK(st.n_sets == (int)nsets / 2 - 1, "even half: n_sets=%d", st.n_sets);
    CHECK(hsc_enum_all_sets(&M, pa0, nline, cha, skip, fill_k, 1u, 1u,
                            out, max, &st) == 0, "group filter failed");
    CHECK(st.n_sets == (int)nsets / 2, "odd half: n_sets=%d", st.n_sets);

    /* THE ONE THAT MATTERS: a short @max must SAY it truncated. A fill that
     * silently stops looks exactly like "no aliasing" (spec section 9.2). */
    CHECK(hsc_enum_all_sets(&M, pa0, nline, cha, skip, fill_k, 0, 0,
                            out, 10, &st) == 0, "truncated call still returns 0");
    CHECK(st.truncated == 1, "truncation not reported");
    CHECK(st.n_lines <= 10, "wrote past max");

    free(out);
}

/* ---- B2 bookkeeping ------------------------------------------------------ */
static void t_bisect(void)
{
    const int nbits = 11;
    const uint32_t victim = 0x2a5;
    const uint32_t alias  = 0x155;      /* the set the search must land on   */

    hsc_bisect_t B;
    hsc_bisect_init(&B);
    CHECK(!hsc_bisect_done(&B, nbits), "fresh state is not done");

    int guard = 0;
    while (!hsc_bisect_done(&B, nbits) && guard++ < 64) {
        int bit; uint32_t m, vs, vd;
        CHECK(hsc_bisect_next(&B, victim, nbits, &bit, &m, &vs, &vd) == 1,
              "next failed at depth %d", B.depth);
        CHECK((vs & (1u << bit)) == (victim & (1u << bit)), "same half");
        CHECK((vd & (1u << bit)) != (victim & (1u << bit)), "diff half");
        CHECK(m == (B.mask | (1u << bit)), "mask did not grow by one bit");
        /* the oracle: whichever half still contains @alias is the one that
         * evicts */
        hsc_bisect_take(&B, m, (alias & m));
    }
    CHECK(guard == nbits, "converged in %d layers, expected %d", guard, nbits);
    CHECK(B.mask == ((1u << nbits) - 1u), "mask=0x%x", B.mask);
    CHECK(B.val == alias, "landed on 0x%x, expected 0x%x", B.val, alias);
    CHECK(hsc_bisect_next(&B, victim, nbits, NULL, NULL, NULL, NULL) == 0,
          "next must stop once every bit is decided");
}

int main(void)
{
    printf("== setcount_enum_test ==\n");
    t_bit_verdict();
    t_fold();
    t_classes();
    t_enum_bit();
    t_enum_all_sets();
    t_bisect();
    if (fails) { printf("FAILED (%d)\n", fails); return 1; }
    printf("ok\n");
    return 0;
}
