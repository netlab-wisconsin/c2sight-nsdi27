/**
 * File: tests/unit/plat_walk_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-08-22
 * Description:
 *   Pure unit test (NO root, NO FPGA) for the walker's host half: the GF(2)
 *   solver, the golden address model, the rotate-XOR digest, the predicate
 *   sweep and the two-port split.
 *
 *   THIS TEST IS THE ONLY GATE ON THE ONE SILENT FAILURE MODE. Everything
 *   else in the walker is checked by hardware: a bank that did not take shows
 *   up as a readback mismatch, a wrong sequence shows up in SHADOW_STEP, a
 *   wrong count shows up in cnt. But a sign error in the elimination produces
 *   addresses that are perfectly self-consistent, that the RTL reproduces
 *   exactly, and that hit the WRONG (CHA, set) bucket. No hardware gate can
 *   see that. Only the predicate sweep here -- and the real-machine spot
 *   check in the probe -- can.
 *
 *   Pinned against the demonstration vectors of
 *   doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md §6.7 (= host guide
 *   §9), then against 1000 random XOR-linear maps.
 *
 *   THE DEMO MAP'S LOW DELTAS. The spec's worked example lists delta[17..29]
 *   and the answer a0 = 0x1_800C_00C0, but not delta[6..16]. Those bits are
 *   pinned by set == 3 so they never enter the elimination -- yet the set
 *   bits DO feed the slice hash, so a0 depends on them. set 3 sets PA[7:6],
 *   so the example is consistent with any pair satisfying
 *   delta[6] ^ delta[7] == 5; this file uses 7 and 2. delta[8..16] are
 *   arbitrary and unused at set 3, and are only exercised by the set == FREE
 *   case, which does not pin a0.
 *
 *   Build/run: make plat_walk_test && ./bin/plat_walk_test  -> PASS
 *   `./bin/plat_walk_test --emit-vectors DIR` writes the Verilator TB's
 *   golden files instead of running the cases.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/plat_walk.h"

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

/* The spec §6.7 demonstration map. NOT a measured table -- see the header. */
static void demo_map(plat_addr_map_t *M)
{
    static const int d17[] = {1,2,4,8,3,5,0,9,6,0xF,0xA,0xC,1};
    plat_addr_map_init(M);
    M->base_pa = 0x180000000ULL; M->base_cha = 4; M->linear = 1;
    M->lin_tested = M->lin_ok = 1; M->nslice = 16; M->set_lo = 6; M->set_hi = 16;
    M->delta[6] = 7; M->delta[7] = 2;                /* ^ == 5; see header */
    for (int b = 8; b <= 16; b++) M->delta[b] = (b * 5) & 0xF;
    for (int b = 17; b <= 29; b++) M->delta[b] = d17[b - 17];
}

/* ================================================================== *
 *  1. The demonstration vectors                                       *
 * ================================================================== */

static void test_demo(void)
{
    static const uint64_t K[9] = {0x00260000,0x004A0000,0x00800000,0x01120000,
                                  0x020C0000,0x041E0000,0x08140000,0x10180000,
                                  0x20020000};
    plat_addr_map_t M; plat_walk_t w; uint32_t bad = 0;
    demo_map(&M);

    CHECK(plat_walk_solve(&M, 7, 3, &w) == 0, "solve");
    CHECK(w.m == 9 && w.m_full == 9 && w.npivot == 4,
          "dims m=%d full=%d piv=%d", w.m, w.m_full, w.npivot);
    for (int j = 0; j < 9; j++)
        CHECK(w.basis[j] == K[j], "K%d = 0x%llx", j,
              (unsigned long long)w.basis[j]);
    CHECK(w.base == 0x1800C00C0ULL, "a0 = 0x%llx",
          (unsigned long long)w.base);
    CHECK(w.cha == 7 && w.set == 3u, "bucket recorded");
    CHECK(plat_walk_verify(&M, &w, &bad), "verify bad=%u", bad);

    /* Every mask carries its own private bit, so no two are equal and the
     * 2^m addresses are distinct by construction. Pin it anyway. */
    for (int i = 0; i < 9; i++)
        for (int j = i + 1; j < 9; j++)
            CHECK(K[i] != K[j], "K%d == K%d", i, j);

    /* The first steps of the Gray walk, spec §6.7. */
    CHECK(plat_walk_addr(&w, 0, 1) == w.base, "g0 is BASE");
    CHECK(plat_walk_addr(&w, 1, 1) == (w.base ^ K[0]), "g1");
    CHECK(plat_walk_addr(&w, 2, 1) == (w.base ^ K[0] ^ K[1]), "g2");
    CHECK(plat_walk_addr(&w, 3, 1) == (w.base ^ K[1]), "g3");
    CHECK(plat_walk_addr(&w, 4, 1) == (w.base ^ K[1] ^ K[2]), "g4");
    /* Binary order: code(i) == i, so bit j of i selects K_j directly. */
    CHECK(plat_walk_addr(&w, 0, 0) == w.base, "b0 is BASE");
    CHECK(plat_walk_addr(&w, 1, 0) == (w.base ^ K[0]), "b1");
    CHECK(plat_walk_addr(&w, 3, 0) == (w.base ^ K[0] ^ K[1]), "b3");
    /* Gray flips exactly one mask per step, over the whole family. */
    for (uint32_t i = 1; i < (1u << w.m); i++) {
        uint64_t d = plat_walk_addr(&w, i, 1) ^ plat_walk_addr(&w, i - 1, 1);
        int hit = 0;
        for (int j = 0; j < w.m; j++) if (d == w.basis[j]) hit++;
        CHECK(hit == 1, "gray step %u flipped %d masks", i, hit);
    }
    /* i >= 2^m walks the family again: still a permutation of the same set. */
    CHECK(plat_walk_addr(&w, 1u << w.m, 0) == w.base, "binary lap 2 repeats");

    /* The emit-vectors anchor, so the acceptance value and the test agree. */
    CHECK(plat_walk_addr(&w, 1, 1) == 0x1802A00C0ULL, "vector line 2");

    /* The two-port split: disjoint cosets whose union is the family. */
    plat_walk_t p1, p0;
    CHECK(plat_walk_split(&w, &p1, &p0) == 0, "split");
    CHECK(p1.m == w.m - 1 && p0.m == w.m - 1, "split m");
    CHECK(p1.base == w.base, "p1 base");
    CHECK(p0.base == (w.base ^ K[w.m - 1]), "p0 base");
    CHECK(plat_walk_verify(&M, &p1, &bad) && plat_walk_verify(&M, &p0, &bad),
          "split verify");
    {
        uint32_t half = 1u << p1.m, n = 1u << w.m, seen = 0;
        for (uint32_t i = 0; i < half; i++) {
            uint64_t a1 = plat_walk_addr(&p1, i, 1);
            uint64_t a0 = plat_walk_addr(&p0, i, 1);
            int in1 = 0, in0 = 0;
            for (uint32_t k = 0; k < n; k++) {
                uint64_t f = plat_walk_addr(&w, k, 1);
                if (f == a1) in1 = 1;
                if (f == a0) in0 = 1;
            }
            CHECK(in1 && in0, "split member %u not in the family", i);
            CHECK(a1 != a0, "split halves overlap at %u", i);
            seen += 2;
        }
        CHECK(seen == n, "split covers %u of %u", seen, n);
    }

    /* Refusals. */
    plat_addr_map_t Mn = M; Mn.linear = 0;
    CHECK(plat_walk_solve(&Mn, 7, 3, &w) == -1, "nonlinear refused");
    plat_addr_map_t Mu = M; Mu.set_lo = 0; Mu.set_hi = 0;
    CHECK(plat_walk_solve(&Mu, 7, 3, &w) == -1, "unverified set range refused");
    plat_addr_map_t Mm = M; Mm.delta[19] = -1;
    CHECK(plat_walk_solve(&Mm, 7, 3, &w) == -1, "missing delta refused");
    demo_map(&M);
    CHECK(plat_walk_solve(&M, 7, 2048u, &w) == -1, "set out of range refused");
    CHECK(plat_walk_solve(&M, -1, 3, &w) == -1, "negative cha refused");
    CHECK(plat_walk_solve(NULL, 7, 3, &w) == -1, "null map refused");
    /* An 8-slice map cannot reach CHA 8: no pivot has bit 3. */
    plat_addr_map_t M8 = M;
    for (int b = 6; b <= 29; b++) M8.delta[b] &= 7;
    CHECK(plat_walk_solve(&M8, 8, 3, &w) == -2, "unreachable");

    /* set == FREE: 24 free bits, rank 4 -> m_full 20, clamped to 16. */
    demo_map(&M);
    CHECK(plat_walk_solve(&M, 7, PLAT_WALK_SET_FREE, &w) == 0 &&
          w.m_full == 20 && w.m == 16, "free m_full=%d m=%d", w.m_full, w.m);
    CHECK(plat_walk_verify(&M, &w, &bad), "free verify bad=%u", bad);
    CHECK(plat_walk_split(&w, &p1, &p0) == 0 && p1.m == 15, "free split");

    /* m == 0 is legal (a single-line hammer) but cannot be split. */
    plat_walk_t z = w; z.m = 0;
    CHECK(plat_walk_addr(&z, 12345, 1) == z.base, "m=0 hammers BASE");
    CHECK(plat_walk_split(&z, &p1, &p0) == -1, "m=0 split refused");
}

/* ================================================================== *
 *  2. ACC degeneracy (host guide §6.3 / fpga_spec §4.13.5)            *
 *                                                                    *
 *  The digest is order-, omission- and duplicate-sensitive, but the  *
 *  rotation has period 64, so a COMPLETE family whose length is a    *
 *  multiple of 128 cancels itself. If this ever stops holding, the   *
 *  guide's "use 2^m - 1 to discriminate" rule is wrong and the       *
 *  bring-up ladder is trusting a witness that says nothing.          *
 * ================================================================== */

static void test_acc_degeneracy(void)
{
    plat_addr_map_t M; plat_walk_t w;
    demo_map(&M);
    CHECK(plat_walk_solve(&M, 7, PLAT_WALK_SET_FREE, &w) == 0, "acc solve");

    for (int gray = 0; gray < 2; gray++) {
        for (int m = 8; m <= 16; m++) {
            plat_walk_t v = w; v.m = m;
            CHECK(plat_walk_acc(&v, 1u << m, gray) == 0,
                  "m=%d gray=%d full acc not 0", m, gray);
        }
        plat_walk_t v7 = w; v7.m = 7;
        uint64_t a7 = plat_walk_acc(&v7, 128, gray);
        CHECK(a7 == 0 || a7 == ~0ULL, "m=7 gray=%d acc 0x%llx", gray,
              (unsigned long long)a7);
        /* m <= 6 discriminates, and so does a non-multiple-of-128 prefix. */
        plat_walk_t v6 = w; v6.m = 6;
        CHECK(plat_walk_acc(&v6, 64, gray) != 0, "m=6 gray=%d degenerate", gray);
        plat_walk_t v9 = w; v9.m = 9;
        CHECK(plat_walk_acc(&v9, 511, gray) != 0, "2^m-1 gray=%d degenerate",
              gray);
        CHECK(plat_walk_acc(&v9, 25, gray) != 0, "25-line prefix gray=%d", gray);
    }

    /* A duplicate or an omission moves it; a plain XOR sum would not. */
    plat_walk_t v = w; v.m = 5;
    CHECK(plat_walk_acc(&v, 25, 1) != plat_walk_acc(&v, 24, 1), "length");
    CHECK(plat_walk_acc(&v, 25, 1) != plat_walk_acc(&v, 25, 0), "order");
}

/* ================================================================== *
 *  3. 1000 random XOR-linear maps                                     *
 * ================================================================== */

static uint64_t rs = 0x9E3779B97F4A7C15ULL;
static uint32_t rnd(void)
{
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)rs;
}

static void test_random(void)
{
    int solved = 0, unreachable = 0, acc_m2 = 0, acc_ord8_blind = 0;

    for (int it = 0; it < 1000; it++) {
        plat_addr_map_t M; plat_addr_map_init(&M);
        M.base_pa = ((uint64_t)(rnd() & 0xFF) << 30) |
                    ((uint64_t)rnd() & PLAT_ADDR_WIN_MASK);
        M.base_cha = rnd() & 0xF; M.linear = 1; M.nslice = 16;
        M.set_lo = 6; M.set_hi = 16;
        for (int b = 6; b <= 29; b++) M.delta[b] = rnd() & 0xF;

        int cha = rnd() & 0xF; uint32_t set = rnd() & 0x7FF;
        plat_walk_t w; int rc = plat_walk_solve(&M, cha, set, &w);
        if (rc == -2) { unreachable++; continue; }   /* rank < 4 maps are legal */
        solved++;
        CHECK(rc == 0, "it %d rc %d", it, rc);
        /* rank-nullity over the 13 free bits PA[29:17]. */
        CHECK(w.m_full + w.npivot == 13, "it %d m_full+piv=%d", it,
              w.m_full + w.npivot);
        CHECK(w.m == w.m_full, "it %d clamped unexpectedly", it);

        uint32_t bad;
        CHECK(plat_walk_verify(&M, &w, &bad), "it %d bad %u", it, bad);

        /* Distinctness: 2^m addresses, all different. */
        if (w.m <= 10) {
            uint32_t n = 1u << w.m;
            uint64_t *v = malloc((size_t)n * 8);
            int dup = 0;
            for (uint32_t i = 0; i < n; i++) v[i] = plat_walk_addr(&w, i, it & 1);
            for (uint32_t i = 0; i < n && !dup; i++)
                for (uint32_t j = i + 1; j < n; j++)
                    if (v[i] == v[j]) { dup = 1; break; }
            CHECK(!dup, "it %d duplicate address", it);
            free(v);
        }

        if (w.m >= 1) {
            plat_walk_t p1, p0;
            CHECK(plat_walk_split(&w, &p1, &p0) == 0, "it %d split", it);
            CHECK(plat_walk_verify(&M, &p1, &bad) &&
                  plat_walk_verify(&M, &p0, &bad), "it %d split verify", it);
            CHECK(plat_walk_addr(&p0, 0, 1) == (w.base ^ w.basis[w.m - 1]),
                  "it %d p0 base", it);
        }

        /* ACC discrimination, measured rather than assumed -- see the
         * counted verdict after the loop. */
        if (w.m >= 2) {
            uint32_t n = 1u << w.m;
            CHECK(plat_walk_acc(&w, 8, 1) != plat_walk_acc(&w, 7, 1),
                  "it %d acc length-blind", it);
            CHECK(plat_walk_acc(&w, n - 1, 1) != plat_walk_acc(&w, n - 1, 0),
                  "it %d acc order-blind at 2^m-1", it);
            CHECK(plat_walk_acc(&w, n - 1, 1) != 0,
                  "it %d acc degenerate at 2^m-1", it);
            acc_m2++;
            if (plat_walk_acc(&w, 8, 1) == plat_walk_acc(&w, 8, 0))
                acc_ord8_blind++;
        }
    }
    /* Both outcomes must actually occur, or the loop is not testing what it
     * claims: a random 4x13 GF(2) matrix is full rank the large majority of
     * the time, and rank-deficient sometimes. */
    CHECK(solved > 900, "only %d/1000 solved", solved);
    CHECK(unreachable > 0, "no rank-deficient map in 1000 draws");

    /* THE DIGEST IS WEAKER THAN "sensitive to order" SUGGESTS, and this is
     * the number that says so: over an 8-address prefix the Gray and binary
     * walks of the SAME family collide in a small but real fraction of maps
     * (12 of 998 at this seed). Over the guide's recommended 2^m - 1 prefix
     * they never did, which is why the per-draw assertions above use that
     * length and this one is only a rate bound. If this ever exceeds 5%, the
     * bring-up ladder's ACC step is checking less than it claims and
     * SHADOW_STEP is the only real witness left. */
    CHECK(acc_m2 > 900, "only %d draws reached m >= 2", acc_m2);
    CHECK(acc_ord8_blind * 20 < acc_m2,
          "acc blind to code order on an 8-prefix in %d of %d draws",
          acc_ord8_blind, acc_m2);
}

/* ================================================================== *
 *  3b. The BAND form (ldir_sf_busy ds 2026-08-21 section 8.5)         *
 *                                                                    *
 *  plat_walk_solve_band() pins a SUBSET of the set-index bits, so one *
 *  family covers 2^k adjacent sets instead of one. Three things have  *
 *  to hold and none of them is visible on hardware:                   *
 *    - the family is inside the band (verify's own predicate);        *
 *    - it is not SHORTER than it should be -- an unpinned set bit     *
 *      that the solver mistakenly drops costs a factor of K in the    *
 *      family size, and every address it still produces is valid, so  *
 *      the only witness is the DIMENSION;                             *
 *    - the two halves of a set_half split are disjoint and their      *
 *      union is the whole-slice family, which is what makes "probe in *
 *      half 0, pressure in half 1" a real separation.                 *
 * ================================================================== */

static void test_band(void)
{
    plat_addr_map_t M; plat_walk_t w; uint32_t bad = 0;
    demo_map(&M);                      /* set_lo 6, set_hi 16 -> 2048 sets   */

    /* The two ends must agree with the two old entry points, bit for bit. */
    plat_walk_t we, wf;
    CHECK(plat_walk_solve(&M, 7, 3, &we) == 0, "exact solve");
    CHECK(plat_walk_solve_band(&M, 7, 0x7FFu, 3, &w) == 0, "band == exact");
    CHECK(w.base == we.base && w.m == we.m && w.m_full == we.m_full,
          "band(full mask) reproduces solve(set)");
    CHECK(plat_walk_solve(&M, 7, PLAT_WALK_SET_FREE, &wf) == 0, "free solve");
    CHECK(plat_walk_solve_band(&M, 7, 0, 0, &w) == 0, "band == free");
    CHECK(w.base == wf.base && w.m_full == wf.m_full,
          "band(mask 0) reproduces solve(SET_FREE)");

    /* RANK-NULLITY IS THE DIMENSION WITNESS. 24 window bits; pinning p of
     * them leaves 24 - p free, and the slice map has rank 4 over the demo
     * table, so m_full == 24 - p - 4.  set_half pins 1 bit -> 19; K = 512
     * pins 2 -> 18; K = 128 pins 4 -> 16; K = 32 pins 6 -> 14. */
    struct { uint32_t mask, val; int pinned; } B[] = {
        { 0x400u, 0x400u, 1 },                  /* set_half = 1              */
        { 0x400u, 0x000u, 1 },                  /* set_half = 0              */
        { 0x600u, 0x600u, 2 },                  /* K = 512                   */
        { 0x780u, 0x300u, 4 },                  /* K = 128                   */
        { 0x7E0u, 0x340u, 6 },                  /* K = 32                    */
    };
    for (size_t i = 0; i < sizeof B / sizeof B[0]; i++) {
        CHECK(plat_walk_solve_band(&M, 7, B[i].mask, B[i].val, &w) == 0,
              "band 0x%x solve", B[i].mask);
        CHECK(w.m_full == 24 - B[i].pinned - 4,
              "band 0x%x m_full=%d, expected %d", B[i].mask, w.m_full,
              24 - B[i].pinned - 4);
        CHECK(w.m == (w.m_full < PLAT_WALK_MAX_M ? w.m_full : PLAT_WALK_MAX_M),
              "band 0x%x clamp", B[i].mask);
        CHECK(plat_walk_verify(&M, &w, &bad), "band 0x%x verify bad=%u",
              B[i].mask, bad);
        /* The verify above is the whole family; spot-check the predicate
         * itself so a verify that silently stopped testing sets would show. */
        for (uint32_t k = 0; k < 64; k++) {
            uint64_t a = plat_walk_addr(&w, k, 0);
            CHECK((plat_addr_set_of(&M, a) & B[i].mask) == B[i].val,
                  "band 0x%x addr %u out of band", B[i].mask, k);
            CHECK(plat_addr_cha_of(&M, a) == 7, "band 0x%x addr %u wrong cha",
                  B[i].mask, k);
        }
        /* A band of K sets must actually REACH more than one set, or it is
         * an exact-set family wearing a band's name. */
        if (B[i].mask != 0x7FFu) {
            uint32_t s0 = plat_addr_set_of(&M, plat_walk_addr(&w, 0, 0));
            int spread = 0;
            for (uint32_t k = 1; k < 256 && !spread; k++)
                spread = plat_addr_set_of(&M, plat_walk_addr(&w, k, 0)) != s0;
            CHECK(spread, "band 0x%x never leaves one set", B[i].mask);
        }
    }

    /* THE SET-HALF SEPARATION, which is what gate G1 rests on: half 0 and
     * half 1 share no address, and every address of each is on the right
     * side of PA[16]. */
    plat_walk_t h0, h1;
    CHECK(plat_walk_solve_band(&M, 7, 0x400u, 0x000u, &h0) == 0, "half0");
    CHECK(plat_walk_solve_band(&M, 7, 0x400u, 0x400u, &h1) == 0, "half1");
    for (uint32_t i = 0; i < 512; i++) {
        uint64_t a0 = plat_walk_addr(&h0, i, 0);
        uint64_t a1 = plat_walk_addr(&h1, i, 0);
        CHECK((a0 & (1ULL << 16)) == 0, "half0 addr %u has PA[16]", i);
        CHECK((a1 & (1ULL << 16)) != 0, "half1 addr %u lacks PA[16]", i);
        CHECK(a0 != a1, "halves collide at %u", i);
    }

    /* Refusals: a mask wider than the verified set field is a caller that
     * thinks the field is bigger than it is, and pinning bits that are not
     * set bits would silently constrain the wrong part of the address. */
    CHECK(plat_walk_solve_band(&M, 7, 0x800u, 0, &w) == -1,
          "mask wider than the set field refused");
    plat_addr_map_t Mu = M; Mu.set_lo = 0; Mu.set_hi = 0;
    CHECK(plat_walk_solve_band(&Mu, 7, 0x400u, 0, &w) == -1,
          "band on an unverified set range refused");
    /* ... but mask 0 needs no set range at all: it is the whole slice. */
    CHECK(plat_walk_solve_band(&Mu, 7, 0, 0, &w) == 0,
          "mask 0 does not need a verified set range");
    CHECK(plat_walk_solve_band(&M, 7, 0x400u, 0xFFFFu, &w) == 0
          && w.set_val == 0x400u, "set_val is masked, not rejected");
}

/* ================================================================== *
 *  4. Golden vectors for the Verilator TB                             *
 * ================================================================== */

static void emit_vectors(const char *dir)
{
    plat_addr_map_t M; plat_walk_t w;
    demo_map(&M);
    if (plat_walk_solve(&M, 7, 3, &w)) { fprintf(stderr, "solve failed\n"); exit(1); }
    for (int gray = 0; gray < 2; gray++) {
        char p[1024]; FILE *f;
        snprintf(p, sizeof p, "%s/walk_vectors_%s.hex", dir, gray ? "gray" : "bin");
        if (!(f = fopen(p, "w"))) { perror(p); exit(1); }
        for (uint32_t i = 0; i < 512; i++)
            fprintf(f, "%016llx\n", (unsigned long long)plat_walk_addr(&w, i, gray));
        fclose(f);
        /* The full-family digest, which the degeneracy pins at 0 for every
         * base and mask set (m = 9 >= 8). Emitted because the TB compares it,
         * but it can only catch a walker that produced a WRONG number -- it
         * cannot distinguish two correct families. */
        snprintf(p, sizeof p, "%s/walk_acc_%s.hex", dir, gray ? "gray" : "bin");
        if (!(f = fopen(p, "w"))) { perror(p); exit(1); }
        fprintf(f, "%016llx\n", (unsigned long long)plat_walk_acc(&w, 512, gray));
        fclose(f);
        /* The one that can fail: 2^m - 1 is not a multiple of 128, so this
         * digest depends on BASE, on every mask and on the code order. It is
         * the length the guide §6.3 tells the bring-up ladder to use. */
        snprintf(p, sizeof p, "%s/walk_acc511_%s.hex", dir, gray ? "gray" : "bin");
        if (!(f = fopen(p, "w"))) { perror(p); exit(1); }
        fprintf(f, "%016llx\n", (unsigned long long)plat_walk_acc(&w, 511, gray));
        fclose(f);
    }
}

/* plat_walk_set_hist: ds 2026-08-21 §12's per-set budget is judged on the
 * measured histogram of the family, never on an assumption of uniformity. */
static void test_set_hist(void)
{
    plat_addr_map_t M; plat_walk_t w; uint32_t hist[2048];
    demo_map(&M);                                /* set range [6,16] -> 2048 sets */

    /* a band of K = 512 sets (mask 0x600, band 0): every hit is in sets 0..511 */
    CHECK(plat_walk_solve_band(&M, 7, 0x600u, 0u, &w) == 0, "solve band");
    long mx = plat_walk_set_hist(&M, &w, 1u << w.m, hist);
    CHECK(mx >= 1, "max bucket %ld", mx);
    long tot = 0;
    for (int s = 0; s < 2048; s++) {
        tot += hist[s];
        if (s >= 512) CHECK(hist[s] == 0, "set %d outside the band is hit", s);
    }
    CHECK(tot == (1L << w.m), "every address counted once: %ld", tot);

    /* an exact-set family puts everything in ONE bucket */
    CHECK(plat_walk_solve(&M, 7, 3, &w) == 0, "solve exact");
    CHECK(plat_walk_set_hist(&M, &w, 1u << w.m, hist) == (1L << w.m)
          && hist[3] == (1u << w.m), "exact set -> one bucket");

    /* a truncated family (m = k) is a prefix of the same histogram */
    plat_walk_t t = w; t.m = 3;
    CHECK(plat_walk_set_hist(&M, &t, 8, hist) == 8 && hist[3] == 8, "m truncated to 3 -> 8 in set 3");

    /* no verified set range -> -1 */
    plat_addr_map_t U = M; U.set_lo = U.set_hi = 0;
    CHECK(plat_walk_set_hist(&U, &w, 8, hist) == -1, "unverified set range refused");
}

/* ================================================================== *
 *  7. The extra parity constraints (E5, the imc_box rows)             *
 *                                                                     *
 *  Same doctrine as test_band(): a family must be INSIDE the           *
 *  constraint, must not be SHORTER than the constraint costs, and the  *
 *  halves must stay disjoint.  The load-bearing case is 2b, where the  *
 *  hardware's own dependency means the family must lose ONE dimension  *
 *  to two rows -- an implementation that "helpfully" spends two would  *
 *  pass every membership test and silently halve the family.           *
 * ================================================================== */

/* imc README §4.4's two term sets, as PA masks. */
#define TERM_B1  ((1ULL << 8) | (1ULL << 14) | (1ULL << 22))
#define TERM_B2  ((1ULL << 8) | (1ULL << 11) | (1ULL << 17) | (1ULL << 25))

static int par64(uint64_t x) { return (int)__builtin_parityll(x); }

/* A map whose CHA bit 4 IS parity(pa & TERM_B2) -- the real rig's dependency
 * (imc README §4.3: (cha >= 16) <=> (imc_box >= 4) on 1297/1297 lines).
 * nslice 32, so bit 4 is a real slice bit. */
static void dep_map(plat_addr_map_t *M)
{
    demo_map(M);
    M->nslice = 32; M->base_cha = 4;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++) {
        int v = M->delta[b] & 0xF;                 /* keep bits 0..3 as they were */
        v |= par64((1ULL << b) & TERM_B2) << 4;    /* bit 4 := the B2 parity      */
        M->delta[b] = v;
    }
}

static void test_imc(void)
{
    plat_addr_map_t M; plat_walk_t w, wb;
    plat_walk_lin_t lin[2];
    uint32_t bad;

    /* --- 1. nlin == 0 reproduces the band form bit for bit -------------- */
    demo_map(&M);
    CHECK(plat_walk_solve_band(&M, 7, 0x400, 0x400, &wb) == 0, "band ref");
    CHECK(plat_walk_solve_lin(&M, 7, 0x400, 0x400, NULL, 0, &w) == 0, "lin nlin=0");
    CHECK(w.base == wb.base && w.m == wb.m && w.m_full == wb.m_full &&
          w.npivot == wb.npivot, "lin nlin=0 == band");
    CHECK(w.nlin == 0, "nlin recorded 0");

    /* --- 2a. INDEPENDENT rows cost one dimension each ------------------- */
    demo_map(&M);
    CHECK(plat_walk_solve_band(&M, 7, 0, 0, &wb) == 0, "free ref");
    lin[0].mask = TERM_B1; lin[0].val = 0;
    CHECK(plat_walk_solve_lin(&M, 7, 0, 0, lin, 1, &w) == 0, "one row solves");
    CHECK(w.m_full == wb.m_full - 1, "one independent row costs one dimension");
    CHECK(w.npivot == wb.npivot + 1, "and adds one pivot");
    CHECK(plat_walk_verify(&M, &w, &bad), "one-row family verifies");

    /* --- 2b. THE DEPENDENT ROW COSTS NOTHING ---------------------------- *
     * On the real map, box bit 2 is the same function as CHA bit 4.  With
     * the slice already pinned, the B2 row must reduce to zero: m_full
     * drops by exactly ONE for the two rows together, never two. */
    dep_map(&M);
    CHECK(plat_walk_solve_band(&M, 7, 0, 0, &wb) == 0, "dep free ref");
    lin[0].mask = TERM_B1; lin[0].val = 0;
    lin[1].mask = TERM_B2; lin[1].val = par64(wb.base & TERM_B2);
    CHECK(plat_walk_solve_lin(&M, 7, 0, 0, lin, 2, &w) == 0, "two rows solve");
    CHECK(w.m_full == wb.m_full - 1,
          "the DEPENDENT box row costs no dimension (m_full %d vs %d)",
          w.m_full, wb.m_full);
    CHECK(w.nlin == 2, "nlin recorded 2");

    /* --- 3. membership, address by address, outside verify() ------------ */
    CHECK(plat_walk_verify(&M, &w, &bad), "dep family verifies");
    int spread8 = 0, spread22 = 0;
    for (uint32_t i = 0; i < (1u << w.m); i++) {
        uint64_t a = plat_walk_addr(&w, i, 1);
        if (par64(a & TERM_B1) != lin[0].val) { CHECK(0, "member %u breaks B1", i); break; }
        if (par64(a & TERM_B2) != lin[1].val) { CHECK(0, "member %u breaks B2", i); break; }
        if (plat_addr_cha_of(&M, a) != 7)     { CHECK(0, "member %u wrong cha", i); break; }
        if ((a ^ w.base) & (1ULL << 8))  spread8 = 1;
        if ((a ^ w.base) & (1ULL << 22)) spread22 = 1;
    }
    /* --- 4. it is a COSET, not three pinned bits ------------------------ */
    CHECK(spread8,  "family moves PA[8] (not pinned bit-by-bit)");
    CHECK(spread22, "family moves PA[22] (not pinned bit-by-bit)");

    /* --- 5. unreachable is a return code, not a wrong family ------------ *
     * Flip the required B2 parity away from what CHA 7 forces.  Because the
     * two are the same function, no address can satisfy both. */
    lin[1].val ^= 1;
    CHECK(plat_walk_solve_lin(&M, 7, 0, 0, lin, 2, &w) == -2,
          "cha/box contradiction returns -2");
    lin[1].val ^= 1;

    /* --- 6. refusals ---------------------------------------------------- */
    CHECK(plat_walk_solve_lin(&M, 7, 0, 0, lin, PLAT_WALK_MAX_LIN + 1, &w) == -1,
          "too many rows refused");
    CHECK(plat_walk_solve_lin(&M, 7, 0, 0, NULL, 1, &w) == -1, "null rows refused");
    { plat_walk_lin_t z = { 0, 1 };
      CHECK(plat_walk_solve_lin(&M, 7, 0, 0, &z, 1, &w) == -1,
            "unsatisfiable mask 0 val 1 refused"); }
    { plat_walk_lin_t z = { 1ULL << 40, 0 };
      CHECK(plat_walk_solve_lin(&M, 7, 0, 0, &z, 1, &w) == -1,
            "mask outside the window refused"); }
    { plat_walk_lin_t z = { TERM_B1, 2 };
      CHECK(plat_walk_solve_lin(&M, 7, 0, 0, &z, 1, &w) == -1,
            "val outside {0,1} refused"); }

    /* --- 7. split keeps the rows ---------------------------------------- */
    lin[0].mask = TERM_B1; lin[0].val = 0;
    dep_map(&M);
    CHECK(plat_walk_solve_lin(&M, 7, 0, 0, lin, 1, &w) == 0, "resolve for split");
    { plat_walk_t p1, p0;
      CHECK(plat_walk_split(&w, &p1, &p0) == 0, "split ok");
      CHECK(p1.nlin == 1 && p0.nlin == 1, "split carries nlin");
      CHECK(plat_walk_verify(&M, &p1, &bad), "split half 1 still inside");
      CHECK(plat_walk_verify(&M, &p0, &bad), "split half 0 still inside"); }
}

/* ================================================================== *
 *  7. The HOST full kernel (host self-load ds 2026-09-03 s8)          *
 * ================================================================== */

/* PLAT_WALK_MAX_M is the FPGA's basis-register count, not a mathematical
 * limit.  The host self-load probe needs the WHOLE kernel of one 1 GiB
 * window's slice map -- 2^16 lines is 4 MiB, about one LLC slice plus one L2,
 * and a family that small cannot be DRAM-bound.  These cases pin three
 * things: the clamp is the only difference between the two entry points, the
 * enlarged family is still entirely inside the bucket, and the FPGA number
 * did NOT move. */
static void test_full_kernel(void)
{
    plat_addr_map_t M; plat_walk_t w, wc; uint32_t bad = 0;

    /* The FPGA constant must stay exactly what the ABI test pins. */
    CHECK(PLAT_WALK_MAX_M == 16, "FPGA basis count moved: %d",
          PLAT_WALK_MAX_M);
    CHECK(PLAT_WALK_MAX_M_HOST >= 24, "host ceiling too small: %d",
          PLAT_WALK_MAX_M_HOST);

    /* A 32-slice map over the real bit range: 24 free bits, rank 5, so the
     * kernel has dimension 19 -- exactly the 2^19 lines = 32 MiB family the
     * ds asks for.  delta[b] = 1 << ((b - 6) % 5) gives rank 5 by
     * construction and is nothing like the measured table, which is the
     * point: the arithmetic must not depend on which table it is. */
    plat_addr_map_init(&M);
    M.base_pa = 0x2180000000ULL; M.base_cha = 9; M.linear = 1;
    M.lin_tested = M.lin_ok = 1; M.nslice = 32;
    M.set_lo = 6; M.set_hi = 16;
    for (int b = 6; b <= 29; b++) M.delta[b] = 1 << ((b - 6) % 5);

    CHECK(plat_walk_solve_band_full(&M, 9, 0, 0, &w) == 0, "full solve");
    CHECK(w.npivot == 5, "rank 5 expected, got %d", w.npivot);
    CHECK(w.m_full == 24 - 5, "m_full=%d, expected 19", w.m_full);
    CHECK(w.m == 19, "full kernel kept m=%d, expected 19", w.m);
    CHECK(plat_walk_verify(&M, &w, &bad),
          "2^19 family verifies (first bad %u)", bad);

    /* Every one of the 2^19 addresses is inside the window and distinct: the
     * private-bit argument in plat_walk.c says so, and this is the check
     * that would notice if it stopped being true. */
    {
        uint64_t hi = w.base & ~PLAT_ADDR_WIN_MASK;
        uint64_t xacc = 0;
        int outside = 0;
        for (uint32_t i = 0; i < (1u << w.m); i++) {
            uint64_t a = plat_walk_addr(&w, i, 1);
            if ((a & ~PLAT_ADDR_WIN_MASK) != hi) { outside = 1; break; }
            xacc ^= a;
        }
        CHECK(!outside, "a full-kernel address left the 1 GiB window");
        /* Each basis vector is XORed into exactly half the members, i.e. an
         * even number of times when m >= 2, so the running XOR of a complete
         * family is base repeated 2^m times = 0 for m >= 1. */
        CHECK(xacc == 0, "full family XOR = 0x%llx, expected 0",
              (unsigned long long)xacc);
    }

    /* THE CLAMP IS THE ONLY DIFFERENCE.  Same base, same first 16 masks. */
    CHECK(plat_walk_solve_band(&M, 9, 0, 0, &wc) == 0, "clamped solve");
    CHECK(wc.m == PLAT_WALK_MAX_M, "clamped m=%d", wc.m);
    CHECK(wc.m_full == w.m_full, "m_full differs: %d vs %d",
          wc.m_full, w.m_full);
    CHECK(wc.base == w.base, "clamped base moved");
    for (int j = 0; j < PLAT_WALK_MAX_M; j++)
        if (wc.basis[j] != w.basis[j]) {
            CHECK(0, "basis[%d] differs between clamps", j);
            break;
        }
    /* And the clamped family stores nothing above its own m. */
    for (int j = PLAT_WALK_MAX_M; j < PLAT_WALK_MAX_M_HOST; j++)
        if (wc.basis[j] != 0) { CHECK(0, "clamped basis[%d] not 0", j); break; }

    /* plat_walk_solve_max at the FPGA clamp IS plat_walk_solve_lin. */
    {
        plat_walk_t wm;
        CHECK(plat_walk_solve_max(&M, 9, 0, 0, NULL, 0, PLAT_WALK_MAX_M, &wm)
              == 0, "max solve");
        CHECK(memcmp(&wm, &wc, sizeof wm) == 0,
              "solve_max(MAX_M) != solve_lin");
    }

    /* A clamp of 0 is legal and yields a one-address family. */
    {
        plat_walk_t wz;
        CHECK(plat_walk_solve_max(&M, 9, 0, 0, NULL, 0, 0, &wz) == 0,
              "max_m 0 solves");
        CHECK(wz.m == 0 && wz.m_full == 19, "max_m 0: m=%d full=%d",
              wz.m, wz.m_full);
        CHECK(plat_walk_addr(&wz, 7, 1) == wz.base, "max_m 0 walks in place");
    }

    /* An out-of-range clamp is clamped, not refused: a caller asking for more
     * dimensions than the window has must get the window, not an error it
     * would have to special-case. */
    {
        plat_walk_t wbig;
        CHECK(plat_walk_solve_max(&M, 9, 0, 0, NULL, 0, 999, &wbig) == 0,
              "oversized clamp solves");
        CHECK(wbig.m == 19, "oversized clamp m=%d", wbig.m);
    }

    /* The set band still bites at the host ceiling: pinning the whole
     * 11-bit set field leaves 13 free bits, rank 5 -> 8. */
    CHECK(plat_walk_solve_band_full(&M, 9, 0x7FFu, 3, &w) == 0,
          "full band solve");
    CHECK(w.m_full == 24 - 11 - 5, "banded full m_full=%d, expected 8",
          w.m_full);
    CHECK(w.m == w.m_full, "banded full kept the kernel");
    CHECK(plat_walk_verify(&M, &w, &bad), "banded full verifies");
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--emit-vectors")) {
        emit_vectors(argv[2]);
        return 0;
    }
    test_demo();
    test_acc_degeneracy();
    test_random();
    test_band();
    test_set_hist();
    test_imc();
    test_full_kernel();
    printf("plat_walk_test: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
