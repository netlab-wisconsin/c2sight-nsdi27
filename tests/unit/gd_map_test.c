/**
 * File: tests/unit/gd_map_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The seed-relative PA -> imc_box model of cha_imc_bottleneck's legacy
 *   InterC implementation, driven with SYNTHETIC windows.
 *   Spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.1; execution plan
 *   §7. No root, no PMU, no FPGA, no page ever touched.
 *
 *   WHY THIS FILE EXISTS. gd_map is the one place in this experiment where a
 *   wrong answer is INVISIBLE on the rig. Every cell that mislabels a PA still
 *   allocates, still paces, still fills its counters and still passes every
 *   placement gate -- because the gates measure the share of the traffic that
 *   landed on the box the model NAMED, not on the box the ds meant. A model
 *   that is off by one XOR term therefore produces a complete, plausible,
 *   entirely wrong SS/SD/DS/DD figure. There is no hardware check for that,
 *   so the check is here.
 *
 *   What is pinned:
 *     1. The term-set spelling round-trips, and the three ways a term set can
 *        be malformed are REFUSALS: too few fields, too many fields, and a
 *        bad bit list ("8,,22", "8,x", "8,64", "8,8").
 *     2. imc_model_id is stable for one term set and differs for another --
 *        it is the CSV column that stops two runs with different models from
 *        being pooled.
 *     3. gd_map_set_seed refuses a negative box and an ODD box while term[0]
 *        is empty (this rig populates boxes 0/2/4/6 only).
 *     4. gd_map_box_of on the ds terms moves the way ds §3.1 says: PA[14] by
 *        2, PA[25] by 4, PA[8] by 6 (it is in BOTH terms), PA[6]/PA[7] not at
 *        all -- the 256 B interleave.
 *     5. box_of agrees with the direct XOR formula on 4096 random PAs.
 *     6. gd_map_shadow_pick returns distinct, line-aligned, in-window PAs that
 *        are never the seed, and its leading entries cover BOTH parities of
 *        every term with a free bit -- a window "verified" without both
 *        parities was never asked to flip that term.
 */
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/cha_imc_bottleneck/gd_map.h"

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

/* The test's own PRNG, so the check does not depend on the module's. */
static uint64_t trand(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* ------------------------------------------------------------ spelling -- */

static void test_terms(void)
{
    gd_map_t a, b;
    char buf[64];

    /* Round trip: the compiled-in ds set, its CLI spelling, and back. */
    CHECK(gd_map_parse_terms(GD_MAP_TERMS_DS, &a) == 0, "the ds spec must parse");
    CHECK(a.term[0] == 0, "box bit 0 is never spelled, term[0] = 0x%llx",
          (unsigned long long)a.term[0]);
    CHECK(a.term[1] == GD_MAP_TERM_B1, "term[1] = 0x%llx",
          (unsigned long long)a.term[1]);
    CHECK(a.term[2] == GD_MAP_TERM_B2, "term[2] = 0x%llx",
          (unsigned long long)a.term[2]);
    CHECK(a.seed_box == -1, "a parsed term set carries no seed");

    gd_map_terms_str(&a, buf, sizeof buf);
    CHECK(strcmp(buf, GD_MAP_TERMS_DS) == 0, "terms_str round trip: '%s'", buf);

    gd_map_init_ds(&b);
    CHECK(gd_map_terms_equal(&a, &b), "parsed ds set == compiled-in ds set");

    /* A second round trip through the string the module itself produced -- the
     * shape a manifest replay takes. */
    gd_map_t c;
    CHECK(gd_map_parse_terms(buf, &c) == 0, "re-parse of terms_str output");
    CHECK(gd_map_terms_equal(&a, &c), "re-parse is lossless");

    /* An EMPTY field is legal ("this box bit is constant in a window") and
     * still gets its '|' back. */
    gd_map_t e;
    CHECK(gd_map_parse_terms("|8,11,17,25", &e) == 0, "an empty field is legal");
    CHECK(e.term[1] == 0 && e.term[2] == GD_MAP_TERM_B2, "empty field -> empty mask");
    gd_map_terms_str(&e, buf, sizeof buf);
    CHECK(strcmp(buf, "|8,11,17,25") == 0, "empty field round trip: '%s'", buf);

    /* ONE field and THREE fields are both refused. A machine needing a term
     * set for box bit 0 is a different interleave and needs a schema bump, so
     * the third field may not be silently dropped (gd_map.h). */
    gd_map_t bad;
    gd_map_init_ds(&bad);
    CHECK(gd_map_parse_terms("8,14,22", &bad) == -1, "one field must be refused");
    CHECK(gd_map_parse_terms("8,14,22|8,11,17,25|1,2", &bad) == -1,
          "three fields must be refused");
    CHECK(gd_map_terms_equal(&bad, &a), "*out is untouched on a refusal");

    /* A malformed bit list, in each of its four shapes. */
    CHECK(gd_map_parse_terms("8,,22|8,11", &bad) == -1, "'8,,22' must be refused");
    CHECK(gd_map_parse_terms("8,x|8,11", &bad) == -1,   "'8,x' must be refused");
    CHECK(gd_map_parse_terms("8,64|8,11", &bad) == -1,  "'8,64' is not a PA bit");
    CHECK(gd_map_parse_terms("8,8|8,11", &bad) == -1,   "a repeated bit is ambiguous");
    CHECK(gd_map_parse_terms(" 8|8,11", &bad) == -1,    "leading space must be refused");
    CHECK(gd_map_parse_terms("+8|8,11", &bad) == -1,    "a sign must be refused");
    CHECK(gd_map_parse_terms("8,14,|8,11", &bad) == -1, "a trailing comma must be refused");
    CHECK(gd_map_parse_terms(NULL, &bad) == -1,         "NULL spec must be refused");
    CHECK(gd_map_terms_equal(&bad, &a), "*out is still untouched after all of them");

    /* imc_model_id: stable for one set, different for another. This is the
     * column that stops two runs with different models being pooled. */
    uint64_t id_a = gd_map_terms_id(&a);
    CHECK(id_a == gd_map_terms_id(&b), "terms_id is a function of the term set alone");
    CHECK(id_a == gd_map_terms_id(&c), "terms_id survives a string round trip");
    CHECK(id_a != gd_map_terms_id(&e), "a different term set must get a different id");

    gd_map_t d1, d2;
    CHECK(gd_map_parse_terms("8,14,23|8,11,17,25", &d1) == 0, "one bit moved in term 1");
    CHECK(id_a != gd_map_terms_id(&d1), "a moved bit in term 1 must change the id");
    /* Term 2 alone, because an id that hashed only the first term would still
     * pass every check above and would silently pool two different models. */
    CHECK(gd_map_parse_terms("8,14,22|8,11,17,26", &d2) == 0, "one bit moved in term 2");
    CHECK(id_a != gd_map_terms_id(&d2), "a moved bit in term 2 must change the id");
    CHECK(gd_map_terms_id(&d1) != gd_map_terms_id(&d2), "the two differ from each other");
    CHECK(gd_map_terms_id(&a) != 0, "the id is never the degenerate 0");
}

/* ---------------------------------------------------------------- seed -- */

static void test_seed(void)
{
    gd_map_t m;
    gd_map_init_ds(&m);

    CHECK(gd_map_box_of(&m, 0x40000000ull) == -1, "no seed -> no classification");

    CHECK(gd_map_set_seed(&m, 0x40000000ull, -1) == -1, "a negative box is refused");
    CHECK(gd_map_set_seed(&m, 0x40000000ull, 8)  == -1, "a box past GD_MAP_BOXBITS is refused");
    /* term[0] is empty on this rig, so an odd box is unreachable by the model
     * and anchoring on one would label the whole window with a box the
     * hardware does not populate. */
    CHECK(gd_map_set_seed(&m, 0x40000000ull, 1) == -1, "an odd box is refused (term[0] empty)");
    CHECK(gd_map_set_seed(&m, 0x40000000ull, 3) == -1, "...and so is 3");
    CHECK(gd_map_set_seed(&m, 0x40000000ull, 5) == -1, "...and 5");
    CHECK(gd_map_set_seed(&m, 0x40000000ull, 7) == -1, "...and 7");
    CHECK(m.seed_box == -1, "a refused seed leaves the model unanchored");

    /* The four boxes this rig actually populates. */
    for (int box = 0; box < 8; box += 2)
        CHECK(gd_map_set_seed(&m, 0x40000000ull, box) == 0, "box %d must be accepted", box);

    /* With a term set for bit 0, an odd box becomes legal. */
    gd_map_t o;
    gd_map_init_ds(&o);
    o.term[0] = 1ull << 12;
    CHECK(gd_map_set_seed(&o, 0x40000000ull, 1) == 0,
          "an odd box is legal once term[0] is non-empty");
}

/* ------------------------------------------------------- classification -- */

/* The ds §3.1 formula, written out independently of gd_map.c. */
static int direct_box(uint64_t seed_pa, int seed_box, uint64_t pa)
{
    uint64_t d = pa ^ seed_pa;
    int b0 = ((seed_box >> 0) & 1) ^ __builtin_parityll(d & GD_MAP_TERM_B0);
    int b1 = ((seed_box >> 1) & 1) ^ __builtin_parityll(d & GD_MAP_TERM_B1);
    int b2 = ((seed_box >> 2) & 1) ^ __builtin_parityll(d & GD_MAP_TERM_B2);
    return b0 | (b1 << 1) | (b2 << 2);
}

static void test_box_of(void)
{
    const uint64_t seed = 0x100000000ull + (17ull << 6);   /* 4 GiB + line 17 */
    gd_map_t m;

    /* seed_box 0, so every move below reads as a plain distance. */
    gd_map_init_ds(&m);
    CHECK(gd_map_set_seed(&m, seed, 0) == 0, "seed must anchor");
    CHECK(gd_map_box_of(&m, seed) == 0, "the seed classifies as its own box");

    /* PA[14] is in term[1] only -> box bit 1 -> the box moves by 2. */
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 14)) == 2,
          "PA[14] alone must move the box by 2, got %d",
          gd_map_box_of(&m, seed ^ (1ull << 14)));
    /* PA[22] is the other bit-1-only term member. */
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 22)) == 2, "PA[22] alone must move it by 2");

    /* PA[25] is in term[2] only -> box bit 2 -> the box moves by 4. */
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 25)) == 4,
          "PA[25] alone must move the box by 4, got %d",
          gd_map_box_of(&m, seed ^ (1ull << 25)));
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 11)) == 4, "PA[11] alone must move it by 4");
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 17)) == 4, "PA[17] alone must move it by 4");

    /* PA[8] is in BOTH terms -> both box bits flip -> the box moves by 6. */
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 8)) == 6,
          "PA[8] is in both terms and must move the box by 6, got %d",
          gd_map_box_of(&m, seed ^ (1ull << 8)));

    /* PA[7:6] take no part: the 256 B interleave means the next three lines
     * are on the SAME controller. A model that moved here would predict a
     * per-line stripe that this machine does not have. */
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 6)) == 0, "PA[6] must not move the box");
    CHECK(gd_map_box_of(&m, seed ^ (1ull << 7)) == 0, "PA[7] must not move the box");
    CHECK(gd_map_box_of(&m, seed ^ (3ull << 6)) == 0, "PA[7:6] together must not move it");

    /* The box index is never odd while term[0] is empty. */
    for (int b = 0; b < 26; b++)
        CHECK((gd_map_box_of(&m, seed ^ (1ull << b)) & 1) == 0,
              "bit %d produced an odd box", b);

    /* A non-zero seed box: every prediction is the seed's box XOR the term
     * parities, so the same four moves are XORs, not additions. */
    gd_map_t m4;
    gd_map_init_ds(&m4);
    CHECK(gd_map_set_seed(&m4, seed, 4) == 0, "seed box 4 must anchor");
    CHECK(gd_map_box_of(&m4, seed) == 4, "seed box is reproduced");
    CHECK(gd_map_box_of(&m4, seed ^ (1ull << 14)) == 6, "4 XOR 2");
    CHECK(gd_map_box_of(&m4, seed ^ (1ull << 25)) == 0, "4 XOR 4");
    CHECK(gd_map_box_of(&m4, seed ^ (1ull << 8))  == 2, "4 XOR 6");

    /* Exhaustive-enough: 4096 random PAs against the direct formula, for both
     * anchors. */
    uint64_t st = 0xC0FFEEull;
    int bad = 0;
    for (int i = 0; i < 4096; i++) {
        uint64_t pa = trand(&st) & 0x00003fffffffffc0ull;   /* 46-bit, line aligned */
        if (gd_map_box_of(&m,  pa) != direct_box(seed, 0, pa)) bad++;
        if (gd_map_box_of(&m4, pa) != direct_box(seed, 4, pa)) bad++;
    }
    CHECK(bad == 0, "%d of 8192 classifications disagree with the direct formula", bad);
}

/* -------------------------------------------------------------- shadow -- */

/* The term masks, ds §3.1. */
static const uint64_t GDT_TERM[GD_MAP_BOXBITS] = {
    GD_MAP_TERM_B0, GD_MAP_TERM_B1, GD_MAP_TERM_B2
};

/* Verify the PAIR structure of the leading shadow entries for one draw. */
static void check_cover(uint64_t base, uint64_t bytes, uint64_t seed, uint64_t rseed)
{
    uint64_t out[64];
    long n = gd_map_shadow_pick(base, bytes, seed, 24, rseed, out);
    CHECK(n >= 16, "rseed %llu: only %ld lines", (unsigned long long)rseed, n);

    long i = 0;
    for (int k = 0; k < GD_MAP_BOXBITS; k++) {
        uint64_t freeb = GDT_TERM[k] & ~63ull & (bytes - 1);
        if (!freeb) continue;                       /* term[0] is empty here */
        CHECK(i + 1 < n, "rseed %llu: term %d has no covering pair",
              (unsigned long long)rseed, k);
        if (i + 1 >= n) return;
        int p0 = gd_map_parity(out[i]     ^ seed, GDT_TERM[k]);
        int p1 = gd_map_parity(out[i + 1] ^ seed, GDT_TERM[k]);
        CHECK(p0 == 1 && p1 == 0,
              "rseed %llu: term %d pair has parities %d/%d, want 1/0",
              (unsigned long long)rseed, k, p0, p1);
        i += 2;
    }
    CHECK(i == 4, "on this rig exactly two terms are covered, got %ld lines", i);
}

static void test_shadow(void)
{
    const uint64_t base  = 0x100000000ull;   /* 4 GiB, 1 GiB aligned */
    const uint64_t bytes = 1ull << 30;
    const uint64_t seed  = base + (5ull << 6);
    const long     want  = 24;
    uint64_t out[64];

    long n = gd_map_shadow_pick(base, bytes, seed, want, 0xABCDEF01ull, out);
    CHECK(n >= 16, "the ds asks for at least 16 shadow lines, got %ld", n);
    CHECK(n == want, "a 1 GiB window is not short, got %ld of %ld", n, want);

    for (long i = 0; i < n; i++) {
        CHECK((out[i] & 63ull) == 0, "shadow[%ld] = 0x%llx is not line aligned",
              i, (unsigned long long)out[i]);
        CHECK(out[i] >= base && out[i] < base + bytes,
              "shadow[%ld] = 0x%llx is outside the window",
              i, (unsigned long long)out[i]);
        CHECK(out[i] != seed, "shadow[%ld] is the seed itself", i);
        for (long j = 0; j < i; j++)
            CHECK(out[i] != out[j], "shadow[%ld] duplicates shadow[%ld]", i, j);
    }

    /* COVERAGE, and it must hold for EVERY draw, not for a lucky one -- so the
     * property is re-checked on eight manifest seeds. The leading entries come
     * in a PAIR per term that has a free bit in the window: one line whose
     * parity under that term differs from the seed's and one whose parity
     * matches it. A window "verified" without both was never asked to flip
     * that term, and the model would pass on a window it cannot classify. */
    for (uint64_t rs = 1; rs <= 8; rs++)
        check_cover(base, bytes, seed, rs);

    /* Reproducible from the manifest seed, and a different seed moves it. */
    uint64_t again[64], other[64];
    CHECK(gd_map_shadow_pick(base, bytes, seed, want, 0xABCDEF01ull, again) == n,
          "same rseed -> same count");
    CHECK(memcmp(out, again, (size_t)n * sizeof out[0]) == 0,
          "same rseed -> same lines");
    long n2 = gd_map_shadow_pick(base, bytes, seed, want, 0x99ull, other);
    CHECK(n2 == n, "a different rseed still fills the window");
    CHECK(memcmp(out, other, (size_t)n * sizeof out[0]) != 0,
          "a different rseed must draw a different set");

    /* Bad arguments are refusals, not short returns. */
    CHECK(gd_map_shadow_pick(base, bytes, seed, 0, 1, out) == -1, "want 0 is refused");
    CHECK(gd_map_shadow_pick(base, bytes, seed, want, 1, NULL) == -1, "NULL out is refused");
    CHECK(gd_map_shadow_pick(base, 1024, seed, want, 1, out) == -1, "a sub-page window is refused");
    CHECK(gd_map_shadow_pick(base, 3ull << 20, seed, want, 1, out) == -1,
          "a non-power-of-two window is refused");
    CHECK(gd_map_shadow_pick(base + 8, bytes, seed, want, 1, out) == -1,
          "a base that is not line aligned is refused");

    /* A window ASKED FOR EVERY LINE IT HAS. A 4 KiB window holds 64 lines and
     * one of them is the seed, so the honest answer is 63 -- the header's
     * "may be < want" is a statement about the window being full, never a
     * licence to hand back the seed or a duplicate. This is also the only
     * shape in which the seed exclusion is deterministically observable: the
     * chooser's fallback sweeps every line, so a missing exclusion WOULD emit
     * the seed. */
    uint64_t small[64];
    long ns = gd_map_shadow_pick(base, 4096, seed, 64, 7ull, small);
    CHECK(ns == 63, "a 64-line window minus the seed is 63 lines, got %ld", ns);
    for (long i = 0; i < ns; i++) {
        CHECK(small[i] >= base && small[i] < base + 4096 && (small[i] & 63ull) == 0,
              "small[%ld] = 0x%llx", i, (unsigned long long)small[i]);
        CHECK(small[i] != seed, "small[%ld] is the seed itself", i);
        for (long j = 0; j < i; j++)
            CHECK(small[i] != small[j], "small[%ld] duplicates small[%ld]", i, j);
    }
}

int main(void)
{
    test_terms();
    test_seed();
    test_box_of();
    test_shadow();
    if (fails) { fprintf(stderr, "gd_map_test: %d FAILURES\n", fails); return 1; }
    printf("gd_map_test: all checks passed\n");
    return 0;
}
