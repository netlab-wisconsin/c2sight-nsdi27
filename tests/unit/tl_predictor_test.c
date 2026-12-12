/* tests/unit/tl_predictor_test.c — the hash_counter predictor of ds
 * 2026-09-08-track-less-trace-sim s3.4: index/saturation order, the
 * collision-is-part-of-the-algorithm property, and the lazy epoch reset.
 * No hardware, no root. */
#undef NDEBUG
#include <stdio.h>
#include "tl_predictor.h"
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

/* Local copy of splitmix64, per the plan's Task 6 note: the test verifies the
 * index definition independently of tl_predictor.c (and of tl_addr.c, which
 * this test does not link).  h = splitmix64(line ^ seed), line already >> 6. */
static uint64_t tl_splitmix64_ref(uint64_t line, uint64_t seed)
{
    uint64_t x = line ^ seed;
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

int main(void)
{
    tl_predictor_t p; tl_predictor_init(&p, 1024, 2, 3, 11, 0);
    /* defaults: 1st, 2nd -> NC ; 3rd -> hot (count 3 > 2) ; 4th stays 3 (saturated) */
    CHECK(tl_predictor_touch(&p, 0x1000, 0) == 0, "1st cold");
    CHECK(tl_predictor_touch(&p, 0x1000, 1) == 0, "2nd cold (2 > 2 is false)");
    CHECK(tl_predictor_touch(&p, 0x1000, 2) == 1, "3rd hot");
    CHECK(tl_predictor_touch(&p, 0x1000, 3) == 1 && p.count[/*index*/ (uint32_t)(tl_splitmix64_ref(0x1000 >> 6, 11) & 1023)] == 3, "saturates at counter_max");
    /* hash collision is part of the algorithm: find another line with the same index */
    uint64_t other = 0; for (uint64_t l = 0x2000; ; l += 64) if ((tl_splitmix64_ref(l >> 6, 11) & 1023) == (tl_splitmix64_ref(0x1000 >> 6, 11) & 1023)) { other = l; break; }
    CHECK(tl_predictor_touch(&p, other, 4) == 1, "colliding line inherits the hot counter");
    /* epoch: 100-tick epochs; a touch at 100 sees a reset counter */
    tl_predictor_t q; tl_predictor_init(&q, 1024, 2, 3, 11, 100);
    tl_predictor_touch(&q, 0x1000, 10); tl_predictor_touch(&q, 0x1000, 20);
    CHECK(tl_predictor_touch(&q, 0x1000, 99) == 1, "hot at 99");
    CHECK(tl_predictor_touch(&q, 0x1000, 100) == 0, "reset at the boundary, then counted (1)");
    CHECK(q.resets_observed == 1, "one reset observed");

    /* ---- beyond the plan's listing -------------------------------------
     * Everything above is Task 6 Step 1 verbatim and in order.  What follows
     * covers the paths that listing never reaches but Task 12 (tl_policy /
     * tl_engine) and Task 13 (tl_stats) hit on every trace.  Each CHECK below
     * was mutation-checked: three wrong predictors -- a table-wide sweep on
     * one global epoch, a resets_observed that drops the plan's "count was
     * nonzero" clause, and an admits that counts every lookup -- all pass the
     * eight CHECKs above and each fails here. */

    /* The eight above would also pass if init had silently failed and every
     * touch had returned "cold", so pin that both tables were really built. */
    CHECK(p.entries == 1024 && p.count && p.epoch_stamp, "p was really built");
    CHECK(q.entries == 1024 && q.epoch_ticks == 100, "q was really built");

    /* Task 13 reads these two counters into the result row and the manifest.
     * p: five touches, admitted on the 3rd, the 4th and the colliding one.
     * q: four touches, admitted only at tick 99. */
    CHECK(p.lookups == 5 && p.admits == 3, "p lookup/admit accounting");
    CHECK(q.lookups == 4 && q.admits == 1, "q lookup/admit accounting");

    /* The epoch reset is per entry and lazy.  Crossing a boundary on one line
     * must not clear a line that sits in a DIFFERENT box. */
    tl_predictor_t r; CHECK(tl_predictor_init(&r, 1024, 2, 3, 11, 100) == 0, "init r");
    const uint32_t ia = (uint32_t)(tl_splitmix64_ref(0x1000 >> 6, 11) & 1023);
    uint64_t alt = 0;
    for (uint64_t l = 0x2000; ; l += 64) if ((uint32_t)(tl_splitmix64_ref(l >> 6, 11) & 1023) != ia) { alt = l; break; }
    const uint32_t ib = (uint32_t)(tl_splitmix64_ref(alt >> 6, 11) & 1023);
    tl_predictor_touch(&r, 0x1000, 10); tl_predictor_touch(&r, 0x1000, 11);
    tl_predictor_touch(&r, alt, 12);
    CHECK(r.count[ia] == 2 && r.count[ib] == 1, "two lines, two boxes");
    CHECK(tl_predictor_touch(&r, 0x1000, 100) == 0, "0x1000 is reset at its boundary");
    CHECK(r.count[ib] == 1, "the other box is untouched by that reset");
    CHECK(r.epoch_stamp[ib] == 0, "and still carries its old epoch stamp");

    /* Plan Step 3 counts a reset only when it discarded history: a box first
     * touched in a late epoch discarded nothing. */
    tl_predictor_t s; CHECK(tl_predictor_init(&s, 8, 2, 3, 3, 10) == 0, "init s");
    CHECK(tl_predictor_touch(&s, 0x800, 12345) == 0, "first touch lands in a late epoch");
    CHECK(s.resets_observed == 0, "a virgin box in a late epoch is not a reset");
    /* ...and a box carried across several epochs at once counts exactly one. */
    CHECK(tl_predictor_touch(&s, 0x800, 12345 + 10 * 7) == 0, "same box, seven epochs later");
    CHECK(s.resets_observed == 1, "one reset per stale box, not one per epoch crossed");
    tl_predictor_free(&s);

    /* init validates the arithmetic only: the mask needs a power of two and
     * the one-byte counter needs a ceiling it can hold.  A table that never
     * admits (threshold >= counter_max) is a legal ds s3.4 configuration and
     * the control arm of a --promotion-threshold sweep, so it must build. */
    tl_predictor_t z;
    CHECK(tl_predictor_init(&z, 0,    2, 3,   11, 0) != 0, "entries 0 refused");
    CHECK(tl_predictor_init(&z, 1000, 2, 3,   11, 0) != 0, "non-power-of-two entries refused");
    CHECK(tl_predictor_init(&z, 16,   2, 0,   11, 0) != 0, "counter_max 0 refused");
    CHECK(tl_predictor_init(&z, 16,   2, 256, 11, 0) != 0, "counter_max 256 refused (one-byte counter)");
    CHECK(tl_predictor_init(&z, 16,   3, 3,   11, 0) == 0, "threshold == counter_max builds");
    for (int k = 0; k < 600; k++) CHECK(tl_predictor_touch(&z, 0x1000, (tl_tick_t)k) == 0, "that table never admits");
    CHECK(z.count[(uint32_t)(tl_splitmix64_ref(0x1000 >> 6, 11) & 15)] == 3 && z.admits == 0, "and saturates with no admission");
    tl_predictor_free(&z);

    /* the one-byte counter at its ceiling: 1000 bumps must not wrap it. */
    tl_predictor_t t; CHECK(tl_predictor_init(&t, 4, 100, 255, 7, 0) == 0, "init t");
    for (int k = 0; k < 1000; k++) tl_predictor_touch(&t, 0x1000, (tl_tick_t)k);
    CHECK(t.count[(uint32_t)(tl_splitmix64_ref(0x1000 >> 6, 7) & 3)] == 255, "counter_max 255 saturates, no wrap");
    CHECK(t.lookups == 1000 && t.admits == 900, "admits counted only when the touch admitted");
    tl_predictor_free(&t);

    /* free() must leave the object inert, and survive being called twice. */
    tl_predictor_free(&r);
    CHECK(r.count == NULL && r.epoch_stamp == NULL && r.entries == 0, "free clears the tables");
    CHECK(tl_predictor_touch(&r, 0x1000, 0) == 0, "a touch after free is inert");
    tl_predictor_free(&r);
    tl_predictor_free(&p); tl_predictor_free(&q);
    puts("tl_predictor_test: ALL PASS");
    return 0;
}
