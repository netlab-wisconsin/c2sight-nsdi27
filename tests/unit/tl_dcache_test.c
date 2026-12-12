/* tl_dcache_test.c — unit test for the logical device cache and its unbounded
 * transaction generations (track_less_trace_sim ds s3.5, plan Task 7).
 * 4 KiB / 4-way = 16 sets; L(set, k) picks the k-th line of a given set. */
#undef NDEBUG
#include <stdio.h>
#include "tl_dcache.h"
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)
#define L(set, k) ((uint64_t)((k) * 16 + (set)) * 64)
int main(void)
{
    tl_dcache_t *c = tl_dcache_new(4096, 4, 1);
    tl_dc_hit_t h; tl_dc_victim_t v;
    CHECK(tl_dcache_capacity_tags(c) == 64, "64 tags");
    CHECK(!tl_dcache_lookup(c, L(0, 0), &h), "cold miss");
    uint64_t g0 = tl_dcache_alloc(c, L(0, 0), TL_DST_S, &v);
    CHECK(v.line == 0 && g0 != 0, "no victim in an empty set");
    CHECK(tl_dcache_lookup(c, L(0, 0), &h) && h.pending && h.gen == g0, "pending hit before fill");
    CHECK(tl_dcache_fill_done(c, g0, 500) == 1, "fill lands");
    CHECK(tl_dcache_lookup(c, L(0, 0), &h) && !h.pending && h.state == TL_DST_S, "ready hit in S");
    CHECK(tl_dcache_gen(c, g0)->ready_tick == 500, "ready tick recorded");
    /* fill the set: 3 more, then a 5th allocation evicts the LRU (L(0,0) was touched last by lookup -> victim is L(0,1)) */
    uint64_t g1 = tl_dcache_alloc(c, L(0, 1), TL_DST_E, &v); tl_dcache_fill_done(c, g1, 600);
    uint64_t g2 = tl_dcache_alloc(c, L(0, 2), TL_DST_E, &v); tl_dcache_fill_done(c, g2, 700);
    uint64_t g3 = tl_dcache_alloc(c, L(0, 3), TL_DST_E, &v); tl_dcache_fill_done(c, g3, 800);
    CHECK(tl_dcache_set_state(c, g1, TL_DST_M) == 1, "E->M");
    tl_dcache_lookup(c, L(0, 0), &h);                     /* L(0,0) becomes MRU */
    uint64_t g4 = tl_dcache_alloc(c, L(0, 4), TL_DST_S, &v);
    CHECK(v.line == L(0, 1) && v.state == TL_DST_M && v.gen == g1 && !v.pending, "LRU victim is the dirty L(0,1)");
    CHECK(tl_dcache_gen(c, g1)->phase == TL_GEN_EVICTING, "victim generation is EVICTING");
    CHECK(!tl_dcache_lookup(c, L(0, 1), &h), "victim tag gone from the logical cache at once");
    CHECK(tl_dcache_tags_live(c) == 4 && tl_dcache_gens_live(c) == 5, "4 tags, 5 live generations (one evicting)");
    /* late fill for a replaced generation must not revive it */
    tl_dcache_invalidate(c, L(0, 1), g1); tl_dcache_gen_release(c, g1);
    CHECK(tl_dcache_fill_done(c, g1, 900) == 0, "stale fill dropped");
    CHECK(!tl_dcache_lookup(c, L(0, 1), &h), "still gone");
    /* replacement of a FILLING generation: mark evict_after_ready, tag reused now */
    CHECK(tl_dcache_lookup(c, L(0, 4), &h) && h.pending, "g4 still filling");
    tl_dcache_lookup(c, L(0, 0), &h); tl_dcache_lookup(c, L(0, 2), &h); tl_dcache_lookup(c, L(0, 3), &h);   /* g4 is LRU now */
    uint64_t g5 = tl_dcache_alloc(c, L(0, 5), TL_DST_S, &v);
    CHECK(v.line == L(0, 4) && v.pending && tl_dcache_gen(c, g4)->evict_after_ready == 1, "filling victim deferred");
    CHECK(tl_dcache_fill_done(c, g4, 1000) == 1 && tl_dcache_gen(c, g4)->phase == TL_GEN_READY, "its fill still completes (then the engine evicts it)");
    /* host invalidation with the CURRENT gen drops the tag; with a stale gen does nothing */
    CHECK(tl_dcache_invalidate(c, L(0, 0), g0) == TL_DST_S, "recall drops L(0,0)");
    CHECK(tl_dcache_invalidate(c, L(0, 2), 12345) == TL_DST_I, "stale gen ignored");
    CHECK(tl_dcache_lookup(c, L(0, 2), &h), "L(0,2) untouched");
    (void)g5;
    tl_dcache_free(c);

    /* ---- checks added by the adversarial review, 2026-09-08 ---------------
     * Everything above is the plan's listing, unchanged and in order.  Below
     * are the paths that listing never reaches but the engine (Task 12) will. */

    /* R1: the geometry.  The whole listing lives in set 0, so a set index that
     * forgot the >>6 (line & (sets-1)) would still pass every CHECK above. */
    CHECK(tl_dcache_new(192, 1, 1) == NULL, "3 sets is not a power of two");
    CHECK(tl_dcache_new(4096, 0, 1) == NULL, "zero ways is refused");
    CHECK(tl_dcache_new(96, 1, 1) == NULL, "96 B is not a whole number of lines");
    tl_dcache_t *d = tl_dcache_new(4096, 4, 1);
    tl_dc_victim_t w;
    uint64_t g_line0 = 0;
    CHECK(d != NULL, "4 KiB / 4-way builds");
    for (int s = 0; s < 16; s++)
        for (int k = 0; k < 4; k++) {
            uint64_t g = tl_dcache_alloc(d, L(s, k), TL_DST_E, &w);
            CHECK(g != 0 && w.gen == 0, "64 lines over 16 sets: no set overflows");
            CHECK(tl_dcache_fill_done(d, g, 10) == 1, "each of the 64 fills lands");
            if (s == 0 && k == 0) g_line0 = g;
        }
    CHECK(tl_dcache_tags_live(d) == 64 && tl_dcache_capacity_tags(d) == 64, "all 64 tags live at once");
    CHECK(tl_dcache_lookup(d, L(7, 2), &h) && h.state == TL_DST_E && !h.pending, "the tag in set 7 is its own");

    /* R2: line 0 is an ordinary line (TL_PMAP_IDENTITY maps logical 0 to sim PA
     * 0), so `victim.line == 0` cannot mean "no victim": a caller reading it
     * that way drops the DirtyEvict of line 0 and leaks its SF entry.
     * `victim.gen` is the sound emptiness mark -- gen ids start at 1. */
    CHECK(tl_dcache_set_state(d, g_line0, TL_DST_M) == 1, "line 0 dirtied");
    tl_dcache_lookup(d, L(0, 1), &h); tl_dcache_lookup(d, L(0, 2), &h); tl_dcache_lookup(d, L(0, 3), &h);
    uint64_t g6 = tl_dcache_alloc(d, L(0, 9), TL_DST_S, &w);
    CHECK(g6 != 0 && w.line == 0 && w.state == TL_DST_M, "the LRU victim IS line 0, and it is dirty");
    CHECK(w.gen == g_line0 && w.gen != 0, "a real victim always carries a non-zero gen");
    CHECK(tl_dcache_gen(d, g_line0)->phase == TL_GEN_EVICTING
          && tl_dcache_gen(d, g_line0)->evict_as == TL_DST_M, "line 0 is evicted as M");
    CHECK(tl_dcache_alloc(d, L(0, 10), TL_DST_S, NULL) != 0, "a caller may drop the victim report");
    tl_dcache_free(d);

    tl_dcache_t *e = tl_dcache_new(4096, 4, 7);
    CHECK(e != NULL, "third cache builds");

    /* R3: a host recall that lands while the fill is still in flight. */
    uint64_t gf = tl_dcache_alloc(e, L(2, 0), TL_DST_E, &w);
    CHECK(tl_dcache_invalidate(e, L(2, 0), gf) == TL_DST_I, "a pending tag holds no permission yet");
    CHECK(tl_dcache_tags_live(e) == 0, "the tag goes at once");
    CHECK(tl_dcache_gen(e, gf)->phase == TL_GEN_EVICTING, "its generation leaves FILLING");
    CHECK(tl_dcache_fill_done(e, gf, 70) == 0, "the fill of an invalidated generation is dropped");
    CHECK(!tl_dcache_lookup(e, L(2, 0), &h), "a late fill never re-installs a tag");
    tl_dcache_gen_release(e, gf);
    CHECK(tl_dcache_gen(e, gf) == NULL && tl_dcache_gens_live(e) == 0, "released once its tag is gone");
    tl_dcache_gen_release(e, gf);
    CHECK(tl_dcache_gens_live(e) == 0, "a second release is a no-op, not a double free");

    /* R4: E->M on a resident line.  set_state / fill_done reach the tag through
     * the generation id, so a resident tag must keep its record: an early
     * release is ignored, or the store would be lost and the line would be
     * evicted as clean. */
    uint64_t ge = tl_dcache_alloc(e, L(3, 0), TL_DST_E, &w);
    CHECK(tl_dcache_fill_done(e, ge, 80) == 1, "fill lands");
    CHECK(tl_dcache_fill_done(e, ge, 81) == 0, "a fill lands exactly once");
    tl_dcache_gen_release(e, ge);
    CHECK(tl_dcache_gen(e, ge) != NULL, "a resident tag keeps its generation alive");
    CHECK(tl_dcache_set_state(e, ge, TL_DST_M) == 1, "E->M still reaches the tag");
    CHECK(tl_dcache_lookup(e, L(3, 0), &h) && h.state == TL_DST_M, "the line is dirty");
    CHECK(tl_dcache_invalidate(e, L(3, 0), ge) == TL_DST_M, "the recall reports M, so the data is written back");
    tl_dcache_gen_release(e, ge);
    CHECK(tl_dcache_gen(e, ge) == NULL, "and now the record goes");

    /* R5: growth.  A tl_gen_t * the engine is holding must survive the
     * generation table rehashing under it. */
    uint64_t gp = tl_dcache_alloc(e, L(4, 0), TL_DST_S, &w);
    tl_gen_t *pin = tl_dcache_gen(e, gp);
    CHECK(pin != NULL && pin->gen_id == gp, "pinned generation");
    for (int i = 0; i < 4000; i++) {
        uint64_t g = tl_dcache_alloc(e, L(5, i), TL_DST_S, &w);
        CHECK(g != 0, "4000 more generations, none refused");
        CHECK(i < 4 ? w.gen == 0 : w.gen != 0, "every allocation into a full set reports its victim");
    }
    CHECK(tl_dcache_gen(e, gp) == pin && pin->line == L(4, 0),
          "growth rehashes slots and never moves a generation record");
    CHECK(tl_dcache_gens_live(e) == 4001, "4000 storm generations + the pinned one, none released");
    CHECK(tl_dcache_tags_live(e) == 5, "one tag in set 4, four in set 5");
    tl_dcache_free(e);
    puts("tl_dcache_test: ALL PASS");
    return 0;
}
