/**
 * File: tests/unit/hi_lists_test.c
 * Author: Peichen Guo
 * Description:
 *   The ldir_sf_busy address lists (src/coherence/hi_lists.c), pinned against
 *   a SYNTHETIC address map and a SYNTHETIC chunk list.
 *   Spec: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §3.1, §12, §8.
 *
 *   WHY A SYNTHETIC MAP IS THE STRONGER GATE.  On the rig a list can be
 *   checked by re-hammering its lines, and that check passes for any list
 *   whose lines all happen to land on the target CHA -- including a list that
 *   is a quarter of the size it should be because a band dropped set bits it
 *   should have kept, or one that ignored the set constraint entirely because
 *   the map's set range was never verified.  Here the map is a known
 *   XOR-linear table, so every count has an EXACT expected value and a list
 *   that is merely plausible fails.
 *
 *   THE FOUR PROPERTIES, in the order the experiment depends on them:
 *     1. every line of a list is in the bucket the list names (correctness);
 *     2. the list is the RIGHT SIZE -- the hash is balanced, so a 2 MiB page
 *        yields lines/nslice per CHA and half that per set_half (completeness);
 *     3. the probe's ring and the pressure's arena, cut from lists built for
 *        set_half 0 and 1, share no line (the separation gate G1 rests on);
 *     4. a band that cannot fit its per-set budget is REFUSED, not degraded
 *        (ds §12's three constraints).
 *
 *   PURE: chunk `virt` pointers are fabricated and never dereferenced.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coherence/hi_lists.h"
#include "coherence/hold_pool.h"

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

/* ---- the synthetic machine ---------------------------------------------- *
 *
 * 16 slices, set index PA[16:6] (2048 sets) -- this rig's shape except for the
 * slice count, which is 16 here so the deltas fit a 4-bit vector and the
 * expected counts are round numbers.  The deltas are chosen so the slice map
 * has FULL RANK over the window bits: every one of the 16 slices is then
 * reachable and each gets exactly 1/16 of any aligned run of lines.
 */
#define T_NSLICE   16
#define T_SET_LO    6
#define T_SET_HI   16
#define T_NSETS  2048u
#define T_WIN    0x180000000ULL       /* the 1 GiB window this map describes */

static void test_map(plat_addr_map_t *M)
{
    plat_addr_map_init(M);
    M->base_pa = T_WIN;
    M->base_cha = 0;
    M->linear = 1; M->lin_tested = M->lin_ok = 64;
    M->nslice = T_NSLICE;
    M->set_lo = T_SET_LO; M->set_hi = T_SET_HI;
    /* Full rank over PA[9:6] (so any slice is reachable from the low bits
     * alone), then an arbitrary but fixed pattern above it. */
    M->delta[6] = 1; M->delta[7] = 2; M->delta[8] = 4; M->delta[9] = 8;
    for (int b = 10; b <= 29; b++) M->delta[b] = (b * 7 + 3) & 0xF;
}

/* The same map with a fitted HIGH table, so PAs outside T_WIN are answerable
 * -- which is what a real run needs, because the four lists are cut from tens
 * of 2 MiB hugepages that the allocator scatters over many windows. */
static void test_map_hi(plat_addr_map_t *M)
{
    test_map(M);
    M->c0 = 0;
    for (int b = 30; b <= 39; b++) M->hi_delta[b] = (b * 5 + 1) & 0xF;
    M->hi_windows = 64; M->hi_residual = 0;
    /* base_cha must agree with the fit at the map's own window, or the two
     * halves of plat_addr_cha_of() disagree for PAs inside it. */
    M->base_cha = plat_addr_base_cha_of(M, T_WIN);
}

#define PAGE_2M (2ull << 20)
#define LINES_PER_2M (PAGE_2M / 64ull)     /* 32768 */

/* A chunk list of @npages 2 MiB pages whose physical addresses ASCEND from
 * @pa0 with a gap between them (real hugepages are not adjacent), and whose
 * virtual bases are a fabricated contiguous run. */
static void make_chunks(hi_list_chunk_t *c, int npages, uint64_t pa0,
                        uintptr_t va0)
{
    for (int i = 0; i < npages; i++) {
        /* 256 MiB apart, so eight pages span FOUR 1 GiB windows: a real
         * hugepage allocation is scattered the same way, and a map with no
         * high table can only answer for the pages inside its own window. */
        c[i].phys  = pa0 + (uint64_t)i * 0x10000000ull;
        c[i].virt  = (const void *)(va0 + (uintptr_t)i * PAGE_2M);
        c[i].bytes = PAGE_2M;
    }
}

/* ---- 1. the filters ----------------------------------------------------- */

static void test_filters(void)
{
    plat_addr_map_t M; test_map(&M);
    hi_list_filter_t f;

    CHECK(hi_lists_filter_half(&M, 0, 5, &f) == 0, "half 0");
    CHECK(f.cha == 5 && f.set_mask == 0x400u && f.set_val == 0u,
          "half 0 mask 0x%x val 0x%x", f.set_mask, f.set_val);
    CHECK(hi_lists_filter_half(&M, 1, 5, &f) == 0, "half 1");
    CHECK(f.set_mask == 0x400u && f.set_val == 0x400u, "half 1 val");
    CHECK(hi_lists_filter_half(&M, 2, 5, &f) == -1, "half 2 refused");
    CHECK(hi_lists_filter_half(&M, 0, -1, &f) == -1, "negative cha refused");

    /* A band of K sets pins the top log2(nsets/K) bits.  K = nsets is the
     * whole set space and pins nothing. */
    struct { uint32_t k, band, mask, val; } B[] = {
        { 2048u, 0u, 0x000u, 0x000u },
        {  512u, 0u, 0x600u, 0x000u },
        {  512u, 3u, 0x600u, 0x600u },
        {  128u, 5u, 0x780u, 0x280u },
        {   32u, 9u, 0x7E0u, 0x120u },
    };
    for (size_t i = 0; i < sizeof B / sizeof B[0]; i++) {
        CHECK(hi_lists_filter_band(&M, B[i].k, B[i].band, 3, &f) == 0,
              "band K=%u", B[i].k);
        CHECK(f.set_mask == B[i].mask && f.set_val == B[i].val,
              "band K=%u band=%u -> mask 0x%x val 0x%x (want 0x%x/0x%x)",
              B[i].k, B[i].band, f.set_mask, f.set_val, B[i].mask, B[i].val);
    }
    CHECK(hi_lists_filter_band(&M, 3u, 0, 3, &f) == -1, "non-power-of-two K");
    CHECK(hi_lists_filter_band(&M, 4096u, 0, 3, &f) == -1, "K over nsets");
    CHECK(hi_lists_filter_band(&M, 128u, 16u, 3, &f) == -1, "band out of range");

    /* A BAND INSIDE A HALF (ds §3.1): the pressure's arena must stay in
     * set-half 1 -- that is what keeps a capacity victim away from the probe's
     * lines -- and inside it be packed into K adjacent sets so every insert
     * victimises.  nsets = 2048 here, so the half bit is 0x400 and a K-band
     * inside it pins 0x400 | (0x400 - K). */
    struct { uint32_t k, band; int half; uint32_t mask, val; } H[] = {
        {   32u, 0u, 1, 0x7E0u, 0x400u },   /* alloc.dev(victim)'s own case */
        {   32u, 1u, 1, 0x7E0u, 0x420u },
        {   32u, 9u, 1, 0x7E0u, 0x520u },
        {   32u, 0u, 0, 0x7E0u, 0x000u },
        {   64u, 3u, 1, 0x7C0u, 0x4C0u },
        {  1024u, 0u, 1, 0x400u, 0x400u },  /* K = the whole half = filter_half */
    };
    for (size_t i = 0; i < sizeof H / sizeof H[0]; i++) {
        CHECK(hi_lists_filter_band_half(&M, H[i].k, H[i].band, H[i].half, 3, &f)
                  == 0, "band_half K=%u", H[i].k);
        CHECK(f.cha == 3 && f.set_mask == H[i].mask && f.set_val == H[i].val,
              "band_half K=%u band=%u half=%d -> mask 0x%x val 0x%x "
              "(want 0x%x/0x%x)", H[i].k, H[i].band, H[i].half,
              f.set_mask, f.set_val, H[i].mask, H[i].val);
        /* THE PROPERTY THAT MATTERS: the half bit is pinned to the half. */
        CHECK((f.set_mask & 0x400u) == 0x400u
              && (f.set_val & 0x400u) == ((uint32_t)H[i].half << 10),
              "band_half K=%u leaked out of half %d", H[i].k, H[i].half);
    }
    /* K = the whole half must agree with the half filter exactly, or the two
     * encodings of "where the set field sits" have drifted apart. */
    {
        hi_list_filter_t fh;
        CHECK(hi_lists_filter_half(&M, 1, 3, &fh) == 0, "half 1");
        CHECK(hi_lists_filter_band_half(&M, 1024u, 0u, 1, 3, &f) == 0, "K=half");
        CHECK(f.set_mask == fh.set_mask && f.set_val == fh.set_val,
              "K = the whole half must BE the half filter: 0x%x/0x%x vs "
              "0x%x/0x%x", f.set_mask, f.set_val, fh.set_mask, fh.set_val);
    }
    CHECK(hi_lists_filter_band_half(&M, 2048u, 0u, 1, 3, &f) == -1,
          "a band wider than a half is refused");
    CHECK(hi_lists_filter_band_half(&M, 32u, 32u, 1, 3, &f) == -1,
          "band index out of range inside the half");
    CHECK(hi_lists_filter_band_half(&M, 3u, 0u, 1, 3, &f) == -1,
          "non-power-of-two K");
    CHECK(hi_lists_filter_band_half(&M, 32u, 0u, 2, 3, &f) == -1, "half 2");

    /* An unverified set range must refuse ALL THREE -- the failure mode it
     * stops is a "half" that is not a half of anything. */
    plat_addr_map_t Mu; test_map(&Mu); Mu.set_lo = 0; Mu.set_hi = 0;
    CHECK(hi_lists_filter_half(&Mu, 0, 5, &f) == -1, "half on unverified range");
    CHECK(hi_lists_filter_band(&Mu, 128u, 0, 5, &f) == -1, "band on unverified");
    CHECK(hi_lists_filter_band_half(&Mu, 32u, 0, 1, 5, &f) == -1,
          "band_half on unverified");
}

/* ---- 2. enumeration: correctness AND completeness ------------------------ */

static void test_enum(void)
{
    plat_addr_map_t M; test_map_hi(&M);
    enum { NPG = 8 };
    hi_list_chunk_t ch[NPG];
    make_chunks(ch, NPG, T_WIN, 0x700000000000ull);

    static volatile uint64_t *lines[NPG * LINES_PER_2M];
    long skipped = -1;

    /* (a) WHOLE SLICE.  The hash is balanced over an aligned 2 MiB run, so
     * each of the 16 slices gets exactly 1/16 of the lines. */
    hi_list_filter_t f = { .cha = 7, .set_mask = 0, .set_val = 0 };
    long n = hi_lists_enum(&M, ch, NPG, &f, lines,
                           (long)(sizeof lines / sizeof lines[0]), &skipped);
    CHECK(n == (long)(NPG * LINES_PER_2M / T_NSLICE),
          "whole-slice count %ld, expected %ld", n,
          (long)(NPG * LINES_PER_2M / T_NSLICE));
    CHECK(skipped == 0, "%ld lines unmapped with a high table", skipped);

    /* Every returned line: in the right slice, inside some chunk, and its VA
     * offset matching the PA offset the predicate was evaluated on. */
    for (long i = 0; i < n; i++) {
        const char *va = (const char *)lines[i];
        int c = -1;
        for (int j = 0; j < NPG; j++) {
            const char *b = (const char *)ch[j].virt;
            if (va >= b && (uint64_t)(va - b) < ch[j].bytes) { c = j; break; }
        }
        CHECK(c >= 0, "line %ld outside every chunk", i);
        if (c < 0) break;
        uint64_t pa = ch[c].phys + (uint64_t)(va - (const char *)ch[c].virt);
        CHECK(plat_addr_cha_of(&M, pa) == 7, "line %ld in slice %d, not 7", i,
              plat_addr_cha_of(&M, pa));
        CHECK(((uintptr_t)va & 63u) == 0, "line %ld not 64 B aligned", i);
        if (i) CHECK(lines[i] > lines[i - 1], "line %ld not ascending", i);
    }

    /* (b) SET_HALF.  Exactly half of (a): PA[16] splits an aligned 2 MiB run
     * evenly and is independent of the slice choice. */
    long half_total = 0;
    for (int h = 0; h < 2; h++) {
        CHECK(hi_lists_filter_half(&M, h, 7, &f) == 0, "half filter");
        long hn = hi_lists_enum(&M, ch, NPG, &f, lines,
                                (long)(sizeof lines / sizeof lines[0]), NULL);
        CHECK(hn == n / 2, "half %d count %ld, expected %ld", h, hn, n / 2);
        half_total += hn;
        for (long i = 0; i < hn; i++) {
            const char *va = (const char *)lines[i];
            int c = (int)(((uintptr_t)va - 0x700000000000ull) / PAGE_2M);
            uint64_t pa = ch[c].phys + (uint64_t)(va - (const char *)ch[c].virt);
            CHECK((int)((plat_addr_set_of(&M, pa) >> 10) & 1u) == h,
                  "half %d line %ld on the wrong side of PA[16]", h, i);
        }
    }
    CHECK(half_total == n, "the two halves do not partition the slice");

    /* (c) THE SEPARATION the experiment rests on: a ring cut from half 0 and
     * an arena cut from half 1 share no line.  Checked by construction above
     * (disjoint PA[16]), and here by set intersection on the VAs. */
    static volatile uint64_t *ring[NPG * LINES_PER_2M / (T_NSLICE * 2)];
    CHECK(hi_lists_filter_half(&M, HI_LISTS_SET_HALF_PROBE, 7, &f) == 0, "probe half");
    long rn = hi_lists_enum(&M, ch, NPG, &f, ring,
                            (long)(sizeof ring / sizeof ring[0]), NULL);
    CHECK(hi_lists_filter_half(&M, HI_LISTS_SET_HALF_PRESS, 7, &f) == 0, "press half");
    long an = hi_lists_enum(&M, ch, NPG, &f, lines,
                            (long)(sizeof lines / sizeof lines[0]), NULL);
    long shared = 0;
    for (long i = 0, j = 0; i < rn && j < an; ) {          /* both ascending */
        if (ring[i] == lines[j]) { shared++; i++; j++; }
        else if (ring[i] < lines[j]) i++;
        else j++;
    }
    CHECK(shared == 0, "%ld lines are in BOTH the ring and the arena", shared);

    /* (d) A BAND of K sets: K/2048 of the half, and the count is exact. */
    CHECK(hi_lists_filter_band(&M, 128u, 5u, 7, &f) == 0, "band filter");
    long bn = hi_lists_enum(&M, ch, NPG, &f, lines,
                            (long)(sizeof lines / sizeof lines[0]), NULL);
    CHECK(bn == n * 128 / (long)T_NSETS, "band count %ld, expected %ld", bn,
          n * 128 / (long)T_NSETS);

    /* (e) COUNT-ONLY and OVERFLOW.  The return value is the true match count
     * even when it exceeds @max, so a caller can grow its buffer instead of
     * running a sweep on a silently truncated list. */
    long cn = hi_lists_enum(&M, ch, NPG, &f, NULL, 0, NULL);
    CHECK(cn == bn, "count-only %ld != %ld", cn, bn);
    long on = hi_lists_enum(&M, ch, NPG, &f, lines, 4, NULL);
    CHECK(on == bn, "overflow return %ld != %ld", on, bn);

    /* (f) NO HIGH TABLE: every PA outside the map's own window is REFUSED and
     * COUNTED, never guessed.  Two of the eight pages are inside T_WIN (the
     * chunks step by 6 MiB, so pages 0..NPG-1 span several windows). */
    plat_addr_map_t Mlow; test_map(&Mlow);          /* c0 stays -1 */
    f.cha = 7; f.set_mask = 0; f.set_val = 0;
    long n2 = hi_lists_enum(&Mlow, ch, NPG, &f, lines,
                            (long)(sizeof lines / sizeof lines[0]), &skipped);
    CHECK(skipped > 0, "a window-limited map refused nothing");
    CHECK(n2 + skipped <= NPG * (long)LINES_PER_2M, "skipped over-counted");
    CHECK(n2 < n, "a window-limited map matched as much as a fitted one");

    /* (g) REFUSALS. */
    CHECK(hi_lists_enum(NULL, ch, NPG, &f, lines, 8, NULL) == -1, "null map");
    CHECK(hi_lists_enum(&M, NULL, NPG, &f, lines, 8, NULL) == -1, "null chunks");
    CHECK(hi_lists_enum(&M, ch, NPG, NULL, lines, 8, NULL) == -1, "null filter");
    hi_list_filter_t bad = { .cha = -1, .set_mask = 0, .set_val = 0 };
    CHECK(hi_lists_enum(&M, ch, NPG, &bad, lines, 8, NULL) == -1, "cha -1");
    /* A band over a map whose set range was never verified: the constraint
     * would match every line, so the list would be a whole-slice list wearing
     * a band's name. */
    plat_addr_map_t Mu; test_map_hi(&Mu); Mu.set_lo = 0; Mu.set_hi = 0;
    hi_list_filter_t fb = { .cha = 7, .set_mask = 0x400u, .set_val = 0 };
    CHECK(hi_lists_enum(&Mu, ch, NPG, &fb, lines, 8, NULL) == -1,
          "band on an unverified set range");
}

/* ---- 3. the per-set histogram (ds §12's measured gate) ------------------- */

static void test_hist(void)
{
    plat_addr_map_t M; test_map_hi(&M);
    enum { NPG = 8, K = 128 };
    hi_list_chunk_t ch[NPG];
    make_chunks(ch, NPG, T_WIN, 0x700000000000ull);

    static volatile uint64_t *lines[NPG * LINES_PER_2M];
    hi_list_filter_t f;
    CHECK(hi_lists_filter_band(&M, K, 5u, 7, &f) == 0, "band");
    long n = hi_lists_enum(&M, ch, NPG, &f, lines,
                           (long)(sizeof lines / sizeof lines[0]), NULL);
    CHECK(n > 0, "band list is empty");

    uint32_t hist[K], maxc = 0;
    long distinct = hi_lists_set_hist_chunks(&M, ch, NPG, lines, n, &f,
                                             hist, K, &maxc);
    CHECK(distinct == K, "band touches %ld of %d sets", distinct, K);
    long sum = 0;
    for (int i = 0; i < K; i++) sum += hist[i];
    CHECK(sum == n, "histogram sums to %ld, list has %ld", sum, n);
    /* The hash is balanced, so the band's lines spread evenly: max == mean. */
    CHECK((long)maxc == n / K, "max per set %u, mean %ld", maxc, n / K);

    /* A line from another buffer is an ERROR, not a skip: it means two lists
     * were mixed, and the per-set budget computed from the mixture would be
     * the wrong list's. */
    hi_list_chunk_t one = ch[0];
    CHECK(hi_lists_set_hist_chunks(&M, &one, 1, lines, n, &f, hist, K, &maxc)
              == -1, "a line outside the chunk list is refused");
    CHECK(hi_lists_set_hist_chunks(&M, ch, NPG, lines, n, &f, NULL, 0, &maxc)
              == -1, "no histogram array is refused");
}

/* ---- 4. the G7 sample ---------------------------------------------------- */

static void test_sample(void)
{
    long idx[4096];

    /* At least min_n, or 1 %, whichever is more. */
    long got = hi_lists_sample_idx(8192, 256, 1234, idx, 4096);
    CHECK(got == 256, "8192 lines -> %ld samples, expected 256", got);
    got = hi_lists_sample_idx(65536, 256, 1234, idx, 4096);
    CHECK(got == 655, "65536 lines -> %ld samples, expected 655 (1 %%)", got);
    got = hi_lists_sample_idx(100, 256, 1234, idx, 4096);
    CHECK(got == 100, "a 100-line list -> %ld, expected all of it", got);

    /* In range, and SPREAD: one draw per stratum, so the i-th index rises. */
    got = hi_lists_sample_idx(8192, 256, 99, idx, 4096);
    for (long i = 0; i < got; i++) {
        CHECK(idx[i] >= 0 && idx[i] < 8192, "sample %ld out of range: %ld", i,
              idx[i]);
        CHECK(idx[i] >= 8192 * i / got && idx[i] < 8192 * (i + 1) / got,
              "sample %ld left its stratum", i);
    }
    /* Deterministic in the seed -- a purity check has to be reproducible from
     * the manifest -- and actually dependent on it. */
    long idx2[4096];
    CHECK(hi_lists_sample_idx(8192, 256, 99, idx2, 4096) == got, "repeat count");
    CHECK(memcmp(idx, idx2, (size_t)got * sizeof idx[0]) == 0, "not deterministic");
    hi_lists_sample_idx(8192, 256, 100, idx2, 4096);
    CHECK(memcmp(idx, idx2, (size_t)got * sizeof idx[0]) != 0, "seed ignored");

    CHECK(hi_lists_sample_idx(0, 8, 1, idx, 16) == -1, "empty list refused");
    CHECK(hi_lists_sample_idx(100, 8, 1, NULL, 16) == -1, "null out refused");
    CHECK(hi_lists_sample_idx(100, 8, 1, idx, 0) == -1, "zero max refused");
}

/* ---- 5. the ds §12 budget ------------------------------------------------ */

static void test_budget(void)
{
    char why[256];
    hi_lists_budget_t b;

    /* Not a band: nothing to check (set_half already separates the roles). */
    memset(&b, 0, sizeof b);
    b.ring_lines = 8192; b.arena_lines = 65536; b.holder_cores = 11;
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == 0, "no band: %s", why);

    /* ds §12's own worked example: K = 128, ring 8 lines/set + arena 8
     * lines/set = 16, under the 20-entry budget. */
    memset(&b, 0, sizeof b);
    b.k_sets = 128; b.ring_lines = 1024; b.arena_lines = 1024;
    b.holder_cores = 11; b.press_cores = 8;
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == 0,
          "the spec's own example is refused: %s", why);

    /* Constraint 1: too many live lines per set. */
    b.arena_lines = 4096;                       /* 32 lines/set */
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == -1, "over budget");
    CHECK(strstr(why, "12.1") != NULL, "reason names the constraint: %s", why);

    /* ... but a BOUNDED pressure (flush / CleanEvict) is charged the SMALLER
     * of its in-flight estimate and its arena's per-set share -- which is the
     * whole reason ds §12 allows `alloc` inside the probe's own sets at all.
     * 8 cores x 2 in-flight = 16 is the per-core bound; the arena's own share
     * is 32; the charge is 16, and 8 + 16 = 24 still does not fit. */
    b.press_bounded = 1;
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == -1,
          "a bounded pressure is not charged more than its own bound: %s", why);
    /* Halve the pool and it fits: 8 + 8 = 16, under 20. */
    b.press_cores = 4;
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == 0,
          "4 bounded cores refused: %s", why);
    /* And a bounded pool is NEVER charged more than the unbounded one would
     * be: with a small arena the arena's own share is the binding bound. */
    memset(&b, 0, sizeof b);
    b.k_sets = 128; b.ring_lines = 1024; b.arena_lines = 128;   /* 1 line/set */
    b.holder_cores = 11; b.press_cores = 16; b.press_bounded = 1;
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == 0,
          "16 cores over a 1-line-per-set arena refused: %s", why);

    /* Constraint 2, the L2 nesting trap.  It has to be reachable with
     * constraint 1 SATISFIED, or it could never be the binding one: 512 ring
     * lines over 32 sets is 16 per set (inside the 20-entry SF budget), but on
     * a single holder core that is 16 lines in one 16-way L2 set -- over the
     * 12-line cap, and the holder would evict its own fill. */
    memset(&b, 0, sizeof b);
    b.k_sets = 32; b.ring_lines = 512; b.holder_cores = 1; b.press_bounded = 1;
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == -1, "L2 cap");
    CHECK(strstr(why, "12.2") != NULL, "reason names the L2 cap: %s", why);
    /* The cap is HOLD_POOL_L2_SET_CAP by default -- the same constant the
     * hold pool refuses on -- so the two modules cannot drift apart. */
    b.l2_set_cap = 24;
    CHECK(hi_lists_budget_check(&b, why, sizeof why) == 0,
          "an explicit cap is honoured: %s", why);
    CHECK(HOLD_POOL_L2_SET_CAP == 12, "the L2 set cap moved; recheck ds §12.2");

    CHECK(hi_lists_budget_check(NULL, why, sizeof why) == -1, "null refused");
}

/* device_tracked_driver / mixture pressure: a band that may only vary over
 * the bits the DEVICE's DCOH actually indexes on.  The bug this prevents is
 * doc/opened_issues/device_cached_not_tracked/README.md section 12: PA[7] is a
 * DCOH kernel bit, so an ADJACENT 32-set band collapses into 16 buckets and
 * the arena holds 8 lines where 4 was intended. */
static void test_filter_band_half_bits(void)
{
    plat_addr_map_t M; test_map(&M);
    hi_list_filter_t f, g;
    /* nsets = 2048 -> 11 set-index bits, half bit 0x400. */

    /* allow == 0 means "every bit": byte-identical to the adjacent form. */
    for (uint32_t k = 1; k <= 0x400u; k <<= 1) {
        CHECK(hi_lists_filter_band_half_bits(&M, k, 0, 1, 0, 7, &f) == 0
              && hi_lists_filter_band_half(&M, k, 0, 1, 7, &g) == 0
              && f.set_mask == g.set_mask && f.set_val == g.set_val,
              "allow=0 reproduces the adjacent band at K=%u", k);
    }

    /* THE POINT.  K = 32 over the DCOH-safe mask frees PA[6],PA[8..11] --
     * set-index bits 0,2,3,4,5 -- so the pinned sub-half mask is 0x3c2 and
     * PA[7] (bit 1) is PINNED, never a band bit. */
    CHECK(hi_lists_filter_band_half_bits(&M, 32, 0, 1, HI_LISTS_ALLOW_DCOH, 7, &f) == 0,
          "K=32 over the DCOH mask solves");
    CHECK(f.set_mask == (0x400u | 0x3c2u), "set_mask 0x%x != 0x7c2", f.set_mask);
    CHECK((f.set_mask & 0x2u) != 0, "PA[7] must be PINNED, not a band bit");
    CHECK(f.set_val == 0x400u, "band 0 of half 1 is set_val 0x%x", f.set_val);
    /* The adjacent form at the same K leaves PA[7] free -- that is the bug. */
    CHECK(hi_lists_filter_band_half(&M, 32, 0, 1, 7, &g) == 0
          && (g.set_mask & 0x2u) == 0,
          "the adjacent band DOES leave PA[7] free (the bug being fixed)");

    /* Every set the filter admits must map to a DISTINCT DCOH bucket, and the
     * adjacent form must not -- this is the whole claim, checked by counting. */
    unsigned nb_bits = 0, nb_adj = 0, nsets_bits = 0, nsets_adj = 0;
    unsigned seen_bits[2048] = {0}, seen_adj[2048] = {0};
    for (uint32_t set = 0; set < T_NSETS; set++) {
        uint32_t bucket = set & ~0x2u;            /* drop PA[7]: bit 1 */
        if ((set & f.set_mask) == f.set_val) {
            nsets_bits++;
            if (!seen_bits[bucket]++) nb_bits++;
        }
        if ((set & g.set_mask) == g.set_val) {
            nsets_adj++;
            if (!seen_adj[bucket]++) nb_adj++;
        }
    }
    CHECK(nsets_bits == 32 && nb_bits == 32,
          "DCOH-safe band: %u sets -> %u buckets (want 32 -> 32)", nsets_bits, nb_bits);
    CHECK(nsets_adj == 32 && nb_adj == 16,
          "adjacent band: %u sets -> %u buckets (want 32 -> 16)", nsets_adj, nb_adj);

    /* @band walks the pinned sub-half bits and stays inside the half. */
    CHECK(hi_lists_filter_band_half_bits(&M, 32, 1, 1, HI_LISTS_ALLOW_DCOH, 7, &f) == 0
          && f.set_val != 0x400u && (f.set_val & 0x400u),
          "band 1 differs and stays in half 1");
    /* A mask that cannot supply log2(k) bits below the half is refused, not
     * silently narrowed. */
    CHECK(hi_lists_filter_band_half_bits(&M, 32, 0, 1, 0x5u, 7, &f) == -1,
          "a mask with too few bits is refused");
    CHECK(hi_lists_filter_band_half_bits(&M, 32, 9999, 1, HI_LISTS_ALLOW_DCOH, 7, &f) == -1,
          "a band index that does not fit is refused");
    CHECK(HI_LISTS_ALLOW_DCOH == 0x7fdu,
          "the DCOH allow mask moved -- re-read geometry.json bucket_bits");
}

int main(void)
{
    test_filter_band_half_bits();
    test_filters();
    test_enum();
    test_hist();
    test_sample();
    test_budget();
    printf("hi_lists_test: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
