/* tests/unit/tl_heap_test.c — tl_heap: the deterministic event heap.
 * Checks the ds s3.7 ordering key (tick, event_priority, event_seq):
 * earlier tick first, then COMPLETE < ISSUE < PORT, then FIFO by push seq. */
#undef NDEBUG
#include <stdio.h>
#include "tl_heap.h"
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)
int main(void)
{
    tl_heap_t *h = tl_heap_new();
    tl_ev_t e;
    CHECK(!tl_heap_pop(h, &e), "empty pops 0");
    /* same tick: PORT pushed first, then ISSUE, then COMPLETE -> pop order COMPLETE, ISSUE, PORT */
    tl_heap_push(h, 10, TL_PRIO_PORT, 3, NULL, 0);
    tl_heap_push(h, 10, TL_PRIO_ISSUE, 2, NULL, 0);
    tl_heap_push(h, 10, TL_PRIO_COMPLETE, 1, NULL, 0);
    tl_heap_push(h, 5, TL_PRIO_PORT, 0, NULL, 0);
    CHECK(tl_heap_pop(h, &e) && e.tick == 5, "earlier tick first");
    CHECK(tl_heap_pop(h, &e) && e.kind == 1, "COMPLETE before ISSUE");
    CHECK(tl_heap_pop(h, &e) && e.kind == 2, "ISSUE before PORT");
    CHECK(tl_heap_pop(h, &e) && e.kind == 3, "PORT last");
    /* same tick, same prio: FIFO by seq */
    for (uint32_t k = 0; k < 1000; k++) tl_heap_push(h, 7, TL_PRIO_ISSUE, k, NULL, 0);
    for (uint32_t k = 0; k < 1000; k++) { CHECK(tl_heap_pop(h, &e) && e.kind == k, "seq order"); }
    CHECK(tl_heap_peak_size(h) == 1000, "peak size");
    /* 100k random ticks pop sorted */
    uint64_t x = 88172645463325252ULL;
    for (int k = 0; k < 100000; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; tl_heap_push(h, x % 1000003, TL_PRIO_COMPLETE, 0, NULL, 0); }
    tl_tick_t last = 0;
    for (int k = 0; k < 100000; k++) { CHECK(tl_heap_pop(h, &e) && e.tick >= last, "sorted"); last = e.tick; }
    CHECK(tl_heap_size(h) == 0, "drained");

    /* ---- added by review ----------------------------------------------
     * The listing above never reads push's return value, never reads the
     * popped seq/prio/arg/aux, and never interleaves push with pop.  Mutation
     * testing showed four real bugs survive it: a seq that starts at 0, an
     * off-by-one in push's return, a swapped arg/aux payload, and a tick
     * compare written as a signed subtraction.  Later tasks hit all four. */
    tl_heap_t *g = tl_heap_new();
    CHECK(g, "new returns a heap");
    CHECK(tl_heap_size(g) == 0, "fresh heap is empty");
    CHECK(tl_heap_peak_size(g) == 0, "fresh peak is 0");
    /* push returns the assigned seq: global, monotone, first is 1 -- so 0
     * stays free as the engine's "no event" sentinel (tl_heap.c header). */
    CHECK(tl_heap_push(g, 1, TL_PRIO_ISSUE, 11, NULL, 0) == 1, "first seq is 1");
    CHECK(tl_heap_push(g, 1, TL_PRIO_ISSUE, 12, NULL, 0) == 2, "seq increments");
    CHECK(tl_heap_pop(g, &e) && e.seq == 1, "popped event carries its seq");
    CHECK(e.prio == TL_PRIO_ISSUE, "popped event carries its prio");
    /* arg + aux are the engine's event payload: they must round-trip */
    int marker = 0;
    CHECK(tl_heap_push(g, 0, TL_PRIO_COMPLETE, 99, &marker, 0xFEEDFACE12345678ULL) == 3,
          "seq keeps counting across pops");
    CHECK(tl_heap_pop(g, &e), "payload event pops");
    CHECK(e.arg == &marker, "arg round-trips");
    CHECK(e.aux == 0xFEEDFACE12345678ULL, "aux round-trips");
    CHECK(e.kind == 99 && e.tick == 0 && e.seq == 3, "kind/tick/seq round-trip");
    /* tick order must hold over the whole 64-bit range: a compare done as a
     * signed subtraction inverts here, and ticks are absolute (ds s2). */
    /* The two ticks must differ by more than 2^63, or the wrapped difference
     * still has the right sign and the bug hides.  Both push orders, so the
     * bad compare is forced once on the sift-up and once on the sift-down. */
    for (int pass = 0; pass < 2; pass++) {
        tl_heap_t *w = tl_heap_new();
        CHECK(w, "wide-tick heap allocates");
        if (pass == 0) {
            tl_heap_push(w, UINT64_MAX - 1, TL_PRIO_COMPLETE, 2, NULL, 0);
            tl_heap_push(w, 1,              TL_PRIO_COMPLETE, 0, NULL, 0);
        } else {
            tl_heap_push(w, 1,              TL_PRIO_COMPLETE, 0, NULL, 0);
            tl_heap_push(w, UINT64_MAX - 1, TL_PRIO_COMPLETE, 2, NULL, 0);
        }
        tl_heap_push(w, 1ULL << 63, TL_PRIO_COMPLETE, 1, NULL, 0);
        CHECK(tl_heap_pop(w, &e) && e.kind == 0, "wide tick: smallest first");
        CHECK(tl_heap_pop(w, &e) && e.kind == 1, "wide tick: 2^63 next");
        CHECK(tl_heap_pop(w, &e) && e.kind == 2, "wide tick: largest last");
        tl_heap_free(w);
    }
    /* the engine never fills then drains: it pops one event and pushes that
     * event's successors.  Under that pattern the full key (tick, prio, seq)
     * must come out non-decreasing, and size must track the live count. */
    uint64_t r = 0x9E3779B97F4A7C15ULL;
    tl_tick_t now = 0;
    uint64_t pseq = 0;
    unsigned pprio = 0;
    size_t live = tl_heap_size(g);
    for (int k = 0; k < 20000; k++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        unsigned nps = 1u + (unsigned)(r % 3);
        for (unsigned j = 0; j < nps; j++) {
            tl_heap_push(g, now + 1 + (r >> (j * 8)) % 50,
                         (tl_prio_t)((r >> j) % 3), 0, NULL, r);
            live++;
        }
        CHECK(tl_heap_pop(g, &e), "interleaved pop");
        live--;
        CHECK(e.tick > now || (e.tick == now &&
              (e.prio > pprio || (e.prio == pprio && e.seq > pseq))),
              "interleaved: (tick, prio, seq) never goes backwards");
        CHECK(tl_heap_size(g) == live, "interleaved: size tracks live count");
        now = e.tick; pprio = e.prio; pseq = e.seq;
    }
    /* peak is a high-water mark: draining and refilling must not lower it */
    uint64_t pk = tl_heap_peak_size(g);
    CHECK(pk >= live, "peak is at least the live count");
    while (tl_heap_pop(g, &e)) { }
    CHECK(tl_heap_size(g) == 0, "interleaved drain empties");
    CHECK(!tl_heap_pop(g, &e), "drained heap pops 0 again");
    CHECK(tl_heap_push(g, 1, TL_PRIO_ISSUE, 7, NULL, 0) > 0, "reuse after drain");
    CHECK(tl_heap_pop(g, &e) && e.kind == 7, "reused heap pops what it was given");
    CHECK(tl_heap_peak_size(g) == pk, "peak does not fall back after a drain");
    tl_heap_free(g);
    tl_heap_free(NULL);              /* free(NULL) is a no-op, not a crash */
    /* ---- end added by review ------------------------------------------ */
    tl_heap_free(h);
    puts("tl_heap_test: ALL PASS");
    return 0;
}
