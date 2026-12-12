/* tests/unit/tl_fifo_test.c — the unbounded one-in-one-out FIFO of
 * ds 2026-09-08-track-less-trace-sim s3.7: closed-form enqueue/dequeue ticks,
 * occupancy integrals, and the wait sums.  Every number below is hand-computed;
 * no hardware, no root.
 *
 * SIX NUMBERS DIFFER FROM THE PLAN'S TASK-3 LISTING, all of them the same
 * hand-computation slip and all marked [ds s3.7] below.  The plan's listing
 * assumed the enqueue port fires at the END of the arrival cycle, i.e.
 * enq = floor(arrival / P) * P + P.  ds s3.7 says enq = ceil_to_cycle(arrival),
 * the plan's own Task-3 code sketch calls tl_ceil_to_cycle(arrival), and the
 * plan's own Task-1 test pins tl_ceil_to_cycle(0) == 0 and (1024) == 1024.
 * Three sources against one, so the formula wins and the six numbers move: an
 * arrival that lands exactly on a cycle boundary enqueues at that tick instead
 * of paying an extra empty cycle ("避免人为增加首请求的空 cycle", ds s3.7).
 * Every CHECK the plan asked for is still here, in the plan's order, testing
 * the same property. */
#undef NDEBUG
#include <stdio.h>
#include "tl_fifo.h"
#define P TL_TICKS_PER_CYCLE
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

#define SOAK_N 5000
static tl_tick_t soak_comp[SOAK_N];

int main(void)
{
    tl_fifo_t f; tl_tick_t e, d, c;
    tl_fifo_init(&f, "t", P, P);
    /* first request: arrival 100 -> enq ceil = 1024, deq = 2048, complete = 2048 + 5000 */
    tl_fifo_admit(&f, 100, 5000, &e, &d, &c);
    CHECK(e == 1024 && d == 2048 && c == 7048, "first request: own terms only");
    /* second arrives at the same tick: enq = max(1024, 1024+P) = 2048, deq = max(3072, 3072) = 3072 */
    tl_fifo_admit(&f, 100, 5000, &e, &d, &c);
    CHECK(e == 2048 && d == 3072 && c == 8072, "second same-tick arrival waits one enqueue cycle");
    /* third arrives at 5000: enq = max(5120, 3072) = 5120, deq = max(6144, 4096) = 6144 */
    tl_fifo_admit(&f, 5000, 0, &e, &d, &c);
    CHECK(e == 5120 && d == 6144 && c == 6144, "gap resets to own arrival; 0-latency completes at dequeue");
    CHECK(f.arrivals == 3, "arrivals");
    /* pipelined service: latency L does NOT slow the dequeue port (ds s3.7) */
    tl_fifo_t g; tl_fifo_init(&g, "g", P, P);
    tl_tick_t prev_d = 0;
    for (int i = 0; i < 100; i++) {
        tl_fifo_admit(&g, 0, 100 * P, &e, &d, &c);
        if (i) CHECK(d == prev_d + P, "one dequeue per cycle regardless of L");
        prev_d = d;
    }
    /* enq_i = i*P, deq_i = (i+1)*P  [ds s3.7: the first of them enqueues at 0] */
    CHECK(prev_d == 100 * P, "100th dequeue at 100 P");
    /* depth accounting: 100 arrivals at tick 0; at tick 0 (after admit) pending = 100 */
    CHECK(tl_fifo_depth_now(&g) == 100, "depth right after 100 same-tick arrivals");
    CHECK(g.peak_depth == 100, "peak");
    /* [ds s3.7] request 0 enqueued at its own tick 0, so 99 are still pending there */
    CHECK(tl_fifo_pending_enqueue_now(&g) == 99, "t=0: the boundary arrival is already enqueued");
    /* at tick 1024: 1st dequeued, 2nd enqueued -> 98 pending + 1 fifo = 99   [ds s3.7]
     * at tick 2048: 2nd dequeued, 3rd enqueued -> 97 pending + 1 fifo = 98   [ds s3.7] */
    tl_fifo_advance(&g, 1024); CHECK(tl_fifo_depth_now(&g) == 99 && tl_fifo_pending_enqueue_now(&g) == 98, "t=1024");
    tl_fifo_advance(&g, 2048); CHECK(tl_fifo_depth_now(&g) == 98, "t=2048");
    /* area from 0..2048: 100*1024 + 99*1024 = 203776   [ds s3.7] */
    CHECK(g.area_depth == (unsigned __int128)203776, "area to 2048");
    /* after the 100th dequeue (tick 100*P = 102400) depth = 0 */
    tl_fifo_advance(&g, 200000); CHECK(tl_fifo_depth_now(&g) == 0, "drained depth");
    /* sum waits: enq_i = i*P, arr = 0 -> sum = P * 4950 [ds s3.7] ; deq - enq = P each -> 100 P */
    CHECK(g.sum_enq_wait == (unsigned __int128)P * 4950, "sum enq wait");
    CHECK(g.sum_fifo_wait == (unsigned __int128)P * 100, "sum fifo wait");
    /* Little's law: every record is in the depth ledger from arr to deq, so the
     * integral must equal the two wait sums.  Independent of the closed form. */
    CHECK(g.area_depth == g.sum_enq_wait + g.sum_fifo_wait, "area_depth == enq wait + fifo wait");
    /* inflight: 100 dequeued, none completed yet */
    CHECK(g.inflight == 100, "inflight before completes");
    for (int i = 0; i < 100; i++) tl_fifo_note_complete(&g, 200000);
    CHECK(g.inflight == 0 && g.completions == 100, "completions");
    /* custom intervals: deq_iv = 2P -> one dequeue every two cycles */
    tl_fifo_t h; tl_fifo_init(&h, "h", P, 2 * P);
    tl_fifo_admit(&h, 0, 0, &e, &d, &c); CHECK(d == 1024, "h deq 1");           /* [ds s3.7] */
    tl_fifo_admit(&h, 0, 0, &e, &d, &c); CHECK(d == 3072, "h deq 2 = 2 cycles later"); /* [ds s3.7] */
    CHECK(d - 1024 == 2 * P, "h: the dequeue port really moved by deq_iv");

    /* ---- coverage the plan's listing does not reach ------------------------ */

    /* (1) an arrival exactly on a cycle boundary pays NO enqueue wait (ds s3.7).
     * Every downstream module sees this: its arrival tick is the previous
     * module's completion tick, which is cycle-aligned whenever the service
     * latency came from a cycle count. */
    tl_fifo_t b; tl_fifo_init(&b, "b", P, P);
    tl_fifo_admit(&b, 1024, 0, &e, &d, &c);
    CHECK(e == 1024 && d == 2048 && c == 2048, "boundary arrival: enq at its own tick");
    CHECK(b.sum_enq_wait == 0, "boundary arrival waits zero at the enqueue port");
    tl_fifo_admit(&b, 1025, 0, &e, &d, &c);
    CHECK(e == 2048 && d == 3072, "one tick past the boundary rounds up a whole cycle");

    /* (2) enq_iv / deq_iv == 0 means "default to one model cycle" (header). */
    tl_fifo_t z; tl_fifo_init(&z, "z", 0, 0);
    CHECK(z.enq_iv == P && z.deq_iv == P, "0 interval defaults to P");
    tl_fifo_admit(&z, 0, 0, &e, &d, &c); CHECK(e == 0 && d == 1024, "default iv: first");
    tl_fifo_admit(&z, 0, 0, &e, &d, &c); CHECK(e == 1024 && d == 2048, "default iv: second");

    /* (3) THE SOAK: 5000 requests admitted, dequeued and completed in engine
     * order.  The plan's listing never lets the ring wrap -- g pushes 100
     * records and drains them only at the end, so head stays 0 -- but the
     * engine wraps it on every module for millions of requests.  Here the
     * arrival gap (>= 1100 ticks) exceeds the port interval, so records retire
     * as fast as they arrive and the same 64 slots are reused ~78 times.
     * Three independent invariants are checked at the end:
     *   closed form   -- every (enq, deq) matches a scalar recurrence;
     *   Little's law  -- area_depth == sum_enq_wait + sum_fifo_wait;
     *   service area  -- area_inflight == N * service, since every completion
     *                    is noted at exactly its complete tick. */
    const tl_tick_t SVC = 3000;
    tl_fifo_t s; tl_fifo_init(&s, "soak", P, P);
    tl_tick_t o_enq = 0, o_deq = 0;              /* oracle: previous enq / deq */
    int done = 0;                                /* completions noted so far */
    for (int i = 0; i < SOAK_N; i++) {
        tl_tick_t arr = (tl_tick_t)i * 1500 + (tl_tick_t)(i % 5) * 100;
        while (done < i && soak_comp[done] <= arr) { tl_fifo_note_complete(&s, soak_comp[done]); done++; }
        tl_tick_t we = (arr + P - 1) / P * P;    /* ceil_to_cycle, written out */
        if (i) { tl_tick_t t = o_enq + P; if (t > we) we = t; }
        tl_tick_t wd = we + P;
        if (i) { tl_tick_t t = o_deq + P; if (t > wd) wd = t; }
        o_enq = we; o_deq = wd;
        tl_fifo_admit(&s, arr, SVC, &e, &d, &c);
        CHECK(e == we && d == wd && c == wd + SVC, "soak: closed form under ring wrap");
        CHECK(d >= arr + P, "soak: nothing dequeues before a full port cycle");
        soak_comp[i] = c;
    }
    while (done < SOAK_N) { tl_fifo_note_complete(&s, soak_comp[done]); done++; }
    CHECK(s.arrivals == SOAK_N && s.enqueues == SOAK_N && s.dequeues == SOAK_N,
          "soak: every record crossed both ports");
    CHECK(s.completions == SOAK_N && s.inflight == 0, "soak: completions balance");
    CHECK(tl_fifo_depth_now(&s) == 0 && tl_fifo_pending_enqueue_now(&s) == 0, "soak: drained");
    CHECK(s.cap > 0 && s.cap < SOAK_N, "soak: the ring really wrapped (cap << records)");
    CHECK(s.area_depth == s.sum_enq_wait + s.sum_fifo_wait, "soak: Little's law on the depth integral");
    CHECK(s.area_inflight == (unsigned __int128)SOAK_N * SVC, "soak: service-inflight integral");
    CHECK(s.peak_depth >= 1 && s.peak_depth <= 4, "soak: shallow queue, arrivals slower than the port");

    /* (4) a duplicated completion is clamped, never wrapped.  Without the clamp
     * inflight would go to 2^64-1 and poison area_inflight for the whole run. */
    tl_fifo_t k; tl_fifo_init(&k, "k", P, P);
    tl_fifo_admit(&k, 0, 0, &e, &d, &c);         /* deq 1024, complete 1024 */
    tl_fifo_advance(&k, 2048);
    CHECK(k.inflight == 1 && k.area_inflight == (unsigned __int128)1024, "k: one entry in service");
    tl_fifo_note_complete(&k, 3072);
    tl_fifo_note_complete(&k, 4096);             /* the engine bug: a second complete */
    CHECK(k.inflight == 0 && k.completions == 2, "k: clamped, completions still counted");
    CHECK(k.area_inflight == (unsigned __int128)2048, "k: the service integral survives it");
    CHECK(k.completions > k.dequeues, "k: completions > dequeues is the visible signature");

    tl_fifo_free(&f); tl_fifo_free(&g); tl_fifo_free(&h);
    tl_fifo_free(&b); tl_fifo_free(&z); tl_fifo_free(&s); tl_fifo_free(&k);
    puts("tl_fifo_test: ALL PASS");
    return 0;
}
