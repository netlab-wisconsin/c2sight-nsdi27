/**
 * File: tests/unit/hi_dev_family_test.c
 * Author: Peichen Guo
 * Description:
 *   THE ONE THING THAT MAKES `alloc.dev(victim)` A DIFFERENT CELL FROM
 *   `alloc.dev(cleanevict)`: the walker family the device's port 0 walks must
 *   land 64 lines in each of K = 32 snoop-filter sets INSIDE set-half 1.
 *   Pinned here against a SYNTHETIC map, because on the rig it cannot be.
 *   Spec: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §3.1, §5.3 G14, §8.5.
 *
 *   WHY THIS TEST EXISTS.  A family is an affine subspace, and its first 2^k
 *   members are NOT spread evenly over a band's sets -- which sets they hit
 *   depends on which PA[14:6] bits the kept masks happen to carry (ds §8.5
 *   step 4).  A family that packs 8 lines into each of 256 sets is a perfectly
 *   valid family: every address is on CHA X, every address is in set-half 1,
 *   plat_walk_verify() passes, the hardware reproduces it exactly, and the
 *   snoop filter NEVER VICTIMISES because 8 is far under 25 ways.  That run
 *   would produce a full `victim` line whose victims are all the DCOH's, and
 *   nothing downstream -- not G1, not G7, not G12 -- could tell.
 *
 *   So the property is checked three ways, none of which the rig can do:
 *     1. every one of the first 2^k addresses is on the target CHA and inside
 *        the band (correctness -- a bad elimination is self-consistent);
 *     2. the per-set histogram is MEASURED and handed to G14's predicate,
 *        which either passes it or REFUSES the run (never degrades it);
 *     3. K = 0 degenerates to the plain set-half, so the `cleanevict` control
 *        and the v1 runs keep the shape they had.
 *
 *   PURE: no hardware, no allocation but the histogram.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coherence/hi_lists.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_walk.h"

#include "../../src/experiments/home_interference/hi_sfb.h"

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

/* ---- the synthetic machine ----------------------------------------------
 *
 * The same shape hi_lists_test.c uses -- set index PA[16:6], 2048 sets -- so
 * the two tests speak about one machine.  32 slices here, this rig's real
 * count, because the pivot count (5) decides how many window bits the solver
 * spends and therefore how big a family a band leaves. */
#define T_NSLICE   32
#define T_SET_LO    6
#define T_SET_HI   16
#define T_NSETS  2048u
#define T_WIN    0x180000000ULL       /* the 1 GiB window this map describes */

static void test_map(plat_addr_map_t *M)
{
    plat_addr_map_init(M);
    M->base_pa  = T_WIN;
    M->base_cha = 0;
    M->linear   = 1; M->lin_tested = M->lin_ok = 64;
    M->nslice   = T_NSLICE;
    M->set_lo   = T_SET_LO; M->set_hi = T_SET_HI;
    /* Full rank over PA[10:6], so every slice is reachable from the low bits
     * alone; then a fixed pattern above it. */
    M->delta[6] = 1; M->delta[7] = 2; M->delta[8] = 4;
    M->delta[9] = 8; M->delta[10] = 16;
    for (int b = 11; b <= 29; b++) M->delta[b] = (b * 7 + 3) & 0x1F;
}

/* Every property of a family that is supposed to sit in @f's bucket, checked
 * over its first @n addresses.  @hist (2048 entries) receives the per-set
 * counts so the caller can hand them to G14. */
static void audit(const plat_addr_map_t *M, const plat_walk_t *w,
                  const hi_list_filter_t *f, uint32_t n, uint32_t *hist,
                  const char *what)
{
    uint32_t bad = 0;
    int wrong_cha = 0, wrong_set = 0, outside = 0;

    memset(hist, 0, T_NSETS * sizeof *hist);
    CHECK(plat_walk_verify(M, w, &bad),
          "%s: plat_walk_verify failed at i=%u -- the solver produced "
          "addresses that are self-consistent and in the wrong bucket", what,
          bad);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t pa = plat_walk_addr(w, i, 0);
        int cha = plat_addr_cha_of(M, pa);
        int set = plat_addr_set_of(M, pa);
        if (cha < 0 || set < 0) { outside++; continue; }
        if (cha != f->cha) wrong_cha++;
        if (((uint32_t)set & f->set_mask) != f->set_val) wrong_set++;
        else hist[set]++;
    }
    CHECK(outside == 0, "%s: %d of %u addresses left the map's window",
          what, outside, n);
    CHECK(wrong_cha == 0, "%s: %d of %u addresses are on the wrong CHA",
          what, wrong_cha, n);
    CHECK(wrong_set == 0, "%s: %d of %u addresses are outside the band "
          "(mask 0x%x val 0x%x)", what, wrong_set, n, f->set_mask, f->set_val);
}

/* ---- 1. the cell: K = 32 inside set-half 1, 2^11 lines ------------------ */

static void test_victim_band(void)
{
    plat_addr_map_t M; test_map(&M);
    hi_list_filter_t f;
    plat_walk_t w;
    static uint32_t hist[T_NSETS];
    const uint32_t K = 32, N = 1u << 11;   /* ds §11 item 2's recommendation */

    CHECK(hi_lists_filter_band_half(&M, K, 0, HI_LISTS_SET_HALF_PRESS, 7, &f)
              == 0, "the K = 32 band inside set-half 1");
    /* The two halves of the constraint must BOTH be in the mask: the half bit
     * keeps the pressure away from the probe's lines (G1 rests on it) and the
     * band bits are what pack the sets. */
    CHECK((f.set_mask & 0x400u) && (f.set_val & 0x400u),
          "the band must stay inside set-half 1 (mask 0x%x val 0x%x)",
          f.set_mask, f.set_val);

    int rc = plat_walk_solve_band(&M, f.cha, f.set_mask, f.set_val, &w);
    CHECK(rc == 0, "solve_band(cha 7, mask 0x%x, val 0x%x) = %d",
          f.set_mask, f.set_val, rc);
    if (rc != 0) return;
    /* The family has to be at least as big as the arena, or the run is asking
     * for addresses that do not exist -- hi_dev_family() refuses exactly
     * this. */
    CHECK((1u << w.m_full) >= N,
          "the band's family is 2^%d, the arena wants 2^11", w.m_full);
    CHECK(w.m_full <= PLAT_WALK_MAX_M || w.m == PLAT_WALK_MAX_M,
          "a clamped family keeps MAX_M masks");

    /* hi_dev_family() truncates the family to exactly the arena's length, and
     * the walker's code only looks at the low m bits -- so the test has to
     * audit the TRUNCATED family, not the full one. */
    w.m = 11;
    for (int j = 11; j < PLAT_WALK_MAX_M; j++) w.basis[j] = 0;

    audit(&M, &w, &f, N, hist, "alloc.dev(victim) K=32");

    /* ---- G14's first half, on the measured histogram -------------------- */
    int touched = 0;
    uint32_t hmin = 0xffffffffu, hmax = 0;
    for (uint32_t i = 0; i < T_NSETS; i++) {
        if (!hist[i]) continue;
        touched++;
        if (hist[i] < hmin) hmin = hist[i];
        if (hist[i] > hmax) hmax = hist[i];
    }
    CHECK(touched > 0 && touched <= (int)K,
          "the family touches %d sets; the band has %u", touched, K);
    printf("[hi_dev_family] K=32 arena 2^11: %d sets touched, %u..%u lines "
           "each (G14 wants >= %d)\n", touched, hmin, hmax,
           HI_SFB_G14_SET_MIN);

    /* THE VERDICT IS THE PREDICATE'S, WHICHEVER WAY IT GOES.  This test does
     * not assert that K = 32 packs well on this synthetic map -- whether it
     * does is a property of the map's deltas, and asserting it here would be
     * asserting a fact about a machine that does not exist.  What it asserts
     * is that the predicate AGREES with the histogram: a band that packs is
     * accepted, one that does not is refused, and the run therefore cannot
     * proceed on a family that would never victimise. */
    int g14 = hi_sfb_gate_dev_hist(hist, (int)T_NSETS, HI_SFB_G14_SET_MIN);
    CHECK(g14 == (touched > 0 && hmin >= (uint32_t)HI_SFB_G14_SET_MIN),
          "G14 said %d for a histogram whose smallest touched set holds %u "
          "(minimum %d)", g14, hmin, HI_SFB_G14_SET_MIN);
    /* And the arithmetic the choice of K rests on: 2^11 lines spread evenly
     * over K = 32 sets is 64 each, which is over the 25 ways. */
    CHECK(N / K == 64u, "2^11 over K = 32 is %u lines per set", N / K);
    CHECK(64u > 25u && HI_SFB_G14_SET_MIN > 25,
          "the per-set density and the gate must both exceed the 25 measured "
          "ways, or the snoop filter never victimises");
}

/* ---- 2. K = 0 degenerates to the plain set-half (the control's shape) --- */

static void test_cleanevict_half(void)
{
    plat_addr_map_t M; test_map(&M);
    hi_list_filter_t fh, fb;
    plat_walk_t wh, wb;
    static uint32_t hist[T_NSETS];
    const uint32_t N = 1u << 13;

    CHECK(hi_lists_filter_half(&M, HI_LISTS_SET_HALF_PRESS, 7, &fh) == 0,
          "the plain set-half filter");
    int rc = plat_walk_solve_band(&M, fh.cha, fh.set_mask, fh.set_val, &wh);
    CHECK(rc == 0, "solve_band(set-half 1) = %d", rc);
    if (rc != 0) return;
    CHECK((1u << wh.m_full) >= N,
          "set-half 1's family is 2^%d, the control arena wants 2^13",
          wh.m_full);
    wh.m = 13;
    for (int j = 13; j < PLAT_WALK_MAX_M; j++) wh.basis[j] = 0;
    audit(&M, &wh, &fh, N, hist, "alloc.dev(cleanevict) set-half 1");

    /* 8192 lines over the half's 1024 sets is 8 each -- far under 25 ways, so
     * the snoop filter never victimises and the entries leave only when the
     * DCOH runs out.  That is the control, and G14 must NOT accept it as a
     * victim band. */
    CHECK(!hi_sfb_gate_dev_hist(hist, (int)T_NSETS, HI_SFB_G14_SET_MIN),
          "the whole-half arena must not pass the victim band's histogram "
          "gate -- 8 lines per set never reaches 25 ways");

    /* K = the whole half is the SAME filter, which is what makes "K = 0 means
     * the whole half" a degeneration rather than a second code path. */
    CHECK(hi_lists_filter_band_half(&M, T_NSETS / 2, 0,
                                    HI_LISTS_SET_HALF_PRESS, 7, &fb) == 0,
          "K = the whole half");
    CHECK(fb.set_mask == fh.set_mask && fb.set_val == fh.set_val,
          "K = the whole half must BE the half filter: 0x%x/0x%x vs 0x%x/0x%x",
          fb.set_mask, fb.set_val, fh.set_mask, fh.set_val);
    rc = plat_walk_solve_band(&M, fb.cha, fb.set_mask, fb.set_val, &wb);
    CHECK(rc == 0 && wb.base == wh.base && wb.m_full == wh.m_full,
          "the two spellings must solve to one family");
}

/* ---- 3. the DIFF control's family sits on CHA Y, same band -------------- */

static void test_diff_control(void)
{
    plat_addr_map_t M; test_map(&M);
    hi_list_filter_t fx, fy;
    plat_walk_t wx, wy;
    static uint32_t hist[T_NSETS];

    CHECK(hi_lists_filter_band_half(&M, 32, 0, HI_LISTS_SET_HALF_PRESS, 7, &fx)
              == 0 &&
          hi_lists_filter_band_half(&M, 32, 0, HI_LISTS_SET_HALF_PRESS, 13, &fy)
              == 0, "the same band on two slices");
    /* `diff` is NOT "spread out": it is the same concentration aimed at
     * another CHA (ds §3.5), so the two filters must differ in the slice and
     * in NOTHING else. */
    CHECK(fx.set_mask == fy.set_mask && fx.set_val == fy.set_val
          && fx.cha != fy.cha,
          "the control must differ from the cell in the CHA alone");

    if (plat_walk_solve_band(&M, fx.cha, fx.set_mask, fx.set_val, &wx) != 0
        || plat_walk_solve_band(&M, fy.cha, fy.set_mask, fy.set_val, &wy) != 0) {
        CHECK(0, "one of the two bands did not solve");
        return;
    }
    wx.m = wy.m = 11;
    for (int j = 11; j < PLAT_WALK_MAX_M; j++) wx.basis[j] = wy.basis[j] = 0;
    audit(&M, &wx, &fx, 1u << 11, hist, "same band, CHA X");
    audit(&M, &wy, &fy, 1u << 11, hist, "same band, CHA Y");
    CHECK(wx.base != wy.base, "two slices cannot share a base address");
}

/* ---- 4. the refusals a bad band must produce ---------------------------- */

static void test_refusals(void)
{
    plat_addr_map_t M; test_map(&M);
    hi_list_filter_t f;
    plat_walk_t w;

    /* An unreachable CHA is -2, and it must not come back as a family. */
    CHECK(hi_lists_filter_band_half(&M, 32, 0, HI_LISTS_SET_HALF_PRESS,
                                    T_NSLICE + 4, &f) == 0,
          "the filter itself does not know the slice count");
    int rc = plat_walk_solve_band(&M, f.cha, f.set_mask, f.set_val, &w);
    CHECK(rc == -2, "an out-of-range CHA must be -2, got %d", rc);

    /* A map whose set range was never verified cannot express a band at all:
     * a "half" of nothing separates nothing, and the pressure would land in
     * the probe's own sets while every other gate still passed. */
    plat_addr_map_t Mu; test_map(&Mu); Mu.set_lo = 0; Mu.set_hi = 0;
    CHECK(hi_lists_filter_band_half(&Mu, 32, 0, HI_LISTS_SET_HALF_PRESS, 7, &f)
              == -1, "an unverified set range must refuse the band");
}

int main(void)
{
    test_victim_band();
    test_cleanevict_half();
    test_diff_control();
    test_refusals();
    printf("hi_dev_family_test: %s (%d failures)\n", fails ? "FAIL" : "PASS",
           fails);
    return fails ? 1 : 0;
}
