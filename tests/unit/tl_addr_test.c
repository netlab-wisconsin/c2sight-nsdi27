/* tests/unit/tl_addr_test.c — unit test for tl_addr (Task 5 of
 * doc/specs/2026-09-08-track-less-trace-sim-plan.zh.md).
 *
 * Covers the three address maps the simulator needs: the deterministic
 * logical->sim-PA page map (identity and hash), and the cha / sf_set / imc
 * maps.  The measured-map case checks that an EMPTY plat_addr_map_t answers
 * -1 rather than guessing a slice. */
#undef NDEBUG
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tl_addr.h"
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)
int main(void)
{
    const int ncha[2] = { 56, 56 }, nimc[2] = { 8, 8 };
    tl_addr_map_t m;
    CHECK(tl_addr_init(&m, TL_PMAP_IDENTITY, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256) == 0, "init identity");
    CHECK(tl_addr_sim_pa(&m, 0x12345678) == 0x12345678, "identity keeps the address");
    CHECK(tl_addr_sf_set(&m, 0x12345678) == ((0x12345678u >> 6) % 2048), "sf set = (pa>>6) % sets");
    CHECK(tl_addr_cha(&m, TL_SOCK_LS, 64 * 57) == 1, "mod cha: line 57 -> 1");
    CHECK(tl_addr_imc(&m, TL_SOCK_LS, 256 * 9) == 1, "imc: 256 B interleave, 9 -> 1");
    tl_addr_free(&m);

    tl_addr_map_t h1, h2;
    tl_addr_init(&h1, TL_PMAP_HASH, 4096, 7, 36, ncha, nimc, TL_CHA_HASHMOD, 2048, 256);
    tl_addr_init(&h2, TL_PMAP_HASH, 4096, 7, 36, ncha, nimc, TL_CHA_HASHMOD, 2048, 256);
    uint64_t a = tl_addr_sim_pa(&h1, 0x7000123), b = tl_addr_sim_pa(&h2, 0x7000123);
    CHECK(a == b, "same seed, same touch order -> same PA");
    CHECK((a & 0xfff) == 0x123, "page offset preserved");
    CHECK(tl_addr_sim_pa(&h1, 0x7000fff) == (a & ~0xfffULL) + 0xfff, "same page -> same frame");
    CHECK(tl_addr_sim_pa(&h1, 0x8000000) != (a & ~0xfffULL), "different page -> different frame (no alias)");
    /* 100k distinct pages: no two share a frame */
    tl_addr_map_t big; tl_addr_init(&big, TL_PMAP_HASH, 4096, 3, 36, ncha, nimc, TL_CHA_HASHMOD, 2048, 256);
    for (uint64_t p = 0; p < 100000; p++) CHECK(tl_addr_sim_pa(&big, p << 12) != UINT64_MAX, "frames available");
    CHECK(big.pages_touched == 100000, "pages touched");
    /* the hash spreads CHAs: over 56*1000 consecutive lines every CHA gets 1000 +- 10 % */
    unsigned cnt[56] = { 0 };
    for (uint64_t l = 0; l < 56000; l++) cnt[tl_addr_cha(&big, TL_SOCK_LS, l << 6)]++;
    for (int c = 0; c < 56; c++) CHECK(cnt[c] > 900 && cnt[c] < 1100, "hashmod spread");
    tl_addr_free(&h1); tl_addr_free(&h2); tl_addr_free(&big);
    /* measured mode with an EMPTY plat map: every lookup is -1 (never guesses) */
    plat_addr_map_t pm; plat_addr_map_init(&pm);
    tl_addr_map_t mm; tl_addr_init(&mm, TL_PMAP_IDENTITY, 4096, 0, 36, ncha, nimc, TL_CHA_MEASURED, 2048, 256);
    mm.measured[TL_SOCK_LS] = &pm;
    CHECK(tl_addr_cha(&mm, TL_SOCK_LS, 0x1000) == -1, "measured map outside verified range -> -1");
    tl_addr_free(&mm);

    /* ---- regression checks added by review (2026-09-08) -----------------
     * The plan's block above never reaches the paths below, and every later
     * task does: a trace with more pages than frames, a profile whose CLI
     * options were not validated, and the sentinel each map answers with when
     * it cannot answer at all. */

    /* R1  frames really are exhaustible, exactly once, and the map stays sane.
     *     pa_bits 29 with 4 KiB pages = 131072 frames; touching that many
     *     distinct pages must consume every frame exactly once (this is the
     *     "no two share a frame" the 100k loop above only asserts by comment),
     *     and the next page must answer UINT64_MAX without disturbing anything. */
    enum { R_NF = 1u << 17 };
    tl_addr_map_t x;
    CHECK(tl_addr_init(&x, TL_PMAP_HASH, 4096, 11, 29, ncha, nimc, TL_CHA_HASHMOD, 2048, 256) == 0, "init small-PA hash map");
    CHECK(x.n_frames == R_NF, "n_frames = 1 << (pa_bits - log2(page_bytes))");
    unsigned char *seen = calloc(R_NF, 1);
    CHECK(seen != NULL, "calloc seen[]");
    for (uint64_t p = 0; p < R_NF; p++) {
        uint64_t pa = tl_addr_sim_pa(&x, (p << 12) | 0x2a);
        CHECK(pa != UINT64_MAX, "every frame up to n_frames is allocatable");
        CHECK((pa & 0xfff) == 0x2a, "offset preserved under the hash map");
        uint64_t f = pa >> 12;
        CHECK(f < R_NF, "frame stays inside pa_bits");
        CHECK(seen[f] == 0, "no two pages share a frame");
        seen[f] = 1;
    }
    CHECK(x.pages_touched == R_NF, "pages_touched = frames handed out");
    uint64_t keep = tl_addr_sim_pa(&x, 0x2a);                 /* page 0, already mapped */
    CHECK(tl_addr_sim_pa(&x, (uint64_t)R_NF << 12) == UINT64_MAX, "one page past the last frame -> UINT64_MAX");
    CHECK(x.pages_touched == R_NF, "a refused page does not count as touched");
    CHECK(tl_addr_sim_pa(&x, 0x2a) == keep, "an already-mapped page still resolves after exhaustion");
    free(seen);
    tl_addr_free(&x);

    /* R1b  measured mode with no map for that socket must also be -1: the
     *      run has no verified answer, so it may not fall back to a guess. */
    tl_addr_map_t mm2;
    CHECK(tl_addr_init(&mm2, TL_PMAP_IDENTITY, 4096, 0, 36, ncha, nimc, TL_CHA_MEASURED, 2048, 256) == 0, "init measured");
    CHECK(mm2.measured[TL_SOCK_LS] == NULL && mm2.measured[TL_SOCK_RS] == NULL, "init leaves both measured maps unset");
    CHECK(tl_addr_cha(&mm2, TL_SOCK_RS, 0x1000) == -1, "measured mode with no map for that socket -> -1");
    tl_addr_free(&mm2);

    /* R2  init refuses every malformed profile instead of running with it. */
    tl_addr_map_t bad;
    const int zcha[2] = { 0, 56 }, ncha_neg[2] = { 56, -1 }, zimc[2] = { 8, 0 };
    CHECK(tl_addr_init(NULL, TL_PMAP_HASH, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: NULL map");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 0,    1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: page_bytes 0");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4095, 1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: page_bytes not a power of two");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 32,   1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: page_bytes below a line");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 12, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: pa_bits does not exceed the page shift");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 64, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: pa_bits 64");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, -1, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: pa_bits negative");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 0, 256) == -1, "init: sf_sets 0");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 2048, 0) == -1, "init: imc_interleave_bytes 0");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 36, zcha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: n_cha 0");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 36, ncha_neg, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: n_cha negative");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 36, ncha, zimc, TL_CHA_MOD, 2048, 256) == -1, "init: n_imc 0");
    CHECK(tl_addr_init(&bad, (tl_pmap_mode_t)7, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: unknown page-map mode");
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 36, ncha, nimc, (tl_cha_mode_t)7, 2048, 256) == -1, "init: unknown cha mode");
    /* the frame-bitmap width cap binds the hash map only: identity builds no bitmap */
    CHECK(tl_addr_init(&bad, TL_PMAP_HASH, 4096, 1, 46, ncha, nimc, TL_CHA_MOD, 2048, 256) == -1, "init: hash map wider than the bitmap cap");
    CHECK(tl_addr_init(&bad, TL_PMAP_IDENTITY, 4096, 1, 46, ncha, nimc, TL_CHA_MOD, 2048, 256) == 0, "init: identity accepts a 46-bit PA");
    CHECK(tl_addr_sim_pa(&bad, 0x3fffffff123ULL) == 0x3fffffff123ULL, "identity keeps a 46-bit address");
    tl_addr_free(&bad);

    /* R3  a map that never initialised answers with its sentinel; it must not
     *     divide by zero (n_cha / n_imc / imc_interleave_bytes are all 0). */
    tl_addr_map_t zero;
    memset(&zero, 0, sizeof zero);
    CHECK(tl_addr_cha(&zero, TL_SOCK_LS, 0x1000) == -1, "cha on an uninitialised map -> -1, not SIGFPE");
    CHECK(tl_addr_imc(&zero, TL_SOCK_LS, 0x1000) == -1, "imc on an uninitialised map -> -1, not SIGFPE");
    CHECK(tl_addr_sf_set(&zero, 0x1000) == UINT32_MAX, "sf_set cannot answer -> UINT32_MAX, never set 0");
    CHECK(tl_addr_cha(NULL, TL_SOCK_LS, 0x1000) == -1, "cha on NULL -> -1");
    CHECK(tl_addr_imc(NULL, TL_SOCK_LS, 0x1000) == -1, "imc on NULL -> -1");
    CHECK(tl_addr_sf_set(NULL, 0x1000) == UINT32_MAX, "sf_set on NULL -> UINT32_MAX");
    CHECK(tl_addr_sim_pa(NULL, 0x1000) == UINT64_MAX, "sim_pa on NULL -> UINT64_MAX");

    /* R4  a home index outside {LS, RS} is refused, not indexed. */
    tl_addr_map_t g;
    CHECK(tl_addr_init(&g, TL_PMAP_IDENTITY, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256) == 0, "init identity for the home-index check");
    CHECK(tl_addr_cha(&g, (tl_sock_t)TL_SOCK_N, 0x1000) == -1, "cha: home past TL_SOCK_N -> -1");
    CHECK(tl_addr_imc(&g, (tl_sock_t)TL_SOCK_N, 0x1000) == -1, "imc: home past TL_SOCK_N -> -1");
    CHECK(tl_addr_cha(&g, (tl_sock_t)-1, 0x1000) == -1, "cha: negative home -> -1");
    CHECK(tl_addr_imc(&g, (tl_sock_t)-1, 0x1000) == -1, "imc: negative home -> -1");
    CHECK(tl_addr_cha(&g, TL_SOCK_RS, 64 * 57) == 1, "mod cha reads the RS socket's own n_cha");
    /* free is idempotent and leaves a map that answers UINT64_MAX, not a crash */
    tl_addr_free(&g); tl_addr_free(&g); tl_addr_free(NULL);
    CHECK(tl_addr_sim_pa(&g, 0x1000) == UINT64_MAX, "sim_pa after free -> UINT64_MAX");

    /* R5  determinism: same seed and touch order -> identical PAs over a long
     *     run (this one crosses several page-table growths); a different seed
     *     must not reproduce the layout. */
    tl_addr_map_t d1, d2, d3;
    CHECK(tl_addr_init(&d1, TL_PMAP_HASH, 4096, 42, 36, ncha, nimc, TL_CHA_HASHMOD, 2048, 256) == 0, "init d1");
    CHECK(tl_addr_init(&d2, TL_PMAP_HASH, 4096, 42, 36, ncha, nimc, TL_CHA_HASHMOD, 2048, 256) == 0, "init d2");
    CHECK(tl_addr_init(&d3, TL_PMAP_HASH, 4096, 43, 36, ncha, nimc, TL_CHA_HASHMOD, 2048, 256) == 0, "init d3");
    unsigned differ = 0;
    for (uint64_t p = 0; p < 5000; p++) {
        uint64_t lg = (p * 7919ULL) << 12;
        CHECK(tl_addr_sim_pa(&d1, lg) == tl_addr_sim_pa(&d2, lg), "same seed + same touch order -> same PA at scale");
        if (tl_addr_sim_pa(&d1, lg) != tl_addr_sim_pa(&d3, lg)) differ++;
    }
    CHECK(differ > 4900, "a different seed gives a different frame layout");
    CHECK(d1.pt_n == 5000 && d1.pt_n == d1.pages_touched, "page table holds one entry per touched page");
    /* every page survives the growths its own insertion triggered */
    for (uint64_t p = 0; p < 5000; p++) {
        uint64_t lg = (p * 7919ULL) << 12;
        CHECK(tl_addr_sim_pa(&d1, lg | 0x8) == (tl_addr_sim_pa(&d2, lg) | 0x8), "rehash keeps every earlier page");
    }
    CHECK(d1.pages_touched == 5000, "re-touching maps no new page");
    tl_addr_free(&d1); tl_addr_free(&d2); tl_addr_free(&d3);

    puts("tl_addr_test: ALL PASS");
    return 0;
}
