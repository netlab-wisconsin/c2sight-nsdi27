/* tl_tick_test.c — tick arithmetic and the issue schedule (plan Task 1).
 * Every expected value is hand-computed in the comment beside it. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "tl_tick.h"   /* -I$(TL_D) from module.mk */

#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

int main(void)
{
    /* 1 ns = 2.4 cycles = 2457.6 ticks; nearest -> 2458 */
    CHECK(tl_ns_to_ticks(1.0, TL_ROUND_NEAREST) == 2458, "1 ns nearest");
    CHECK(tl_ns_to_ticks(1.0, TL_ROUND_DOWN) == 2457, "1 ns down");
    CHECK(tl_ns_to_ticks(1.0, TL_ROUND_UP) == 2458, "1 ns up");
    CHECK(tl_ns_to_ticks(0.0, TL_ROUND_NEAREST) == 0, "0 ns");
    /* 22 ns (the TOR pipe) = 54067.2 ticks -> 54067 */
    CHECK(tl_ns_to_ticks(22.0, TL_ROUND_NEAREST) == 54067, "22 ns");
    /* a source in 2.3 GHz cycles: 100 cycles = 43.478 ns = 106852.2 ticks */
    CHECK(tl_cycles_to_ticks(100.0, 2300000000ULL, TL_ROUND_NEAREST) == 106852, "2.3 GHz cycles");
    /* ceil to cycle */
    CHECK(tl_ceil_to_cycle(0) == 0, "ceil 0");
    CHECK(tl_ceil_to_cycle(1) == 1024, "ceil 1");
    CHECK(tl_ceil_to_cycle(1024) == 1024, "ceil 1024");
    CHECK(tl_ceil_to_cycle(1025) == 2048, "ceil 1025");
    /* ds s2.2: 400 Maccess/s = one access per 6 uncore cycles = 6144 ticks */
    CHECK(tl_issue_tick(0, 0, 400000000ULL, 1) == 0, "issue 0");
    CHECK(tl_issue_tick(0, 1, 400000000ULL, 1) == 6144, "issue 1 @400M");
    CHECK(tl_issue_tick(0, 1000, 400000000ULL, 1) == 6144000, "issue 1000 @400M");
    /* 9600 Maccess/s = 0.25 cycle = 256 ticks; floor, no drift after 10^9 */
    CHECK(tl_issue_tick(0, 1, 9600000000ULL, 1) == 256, "issue 1 @9600M");
    CHECK(tl_issue_tick(0, 1000000000ULL, 9600000000ULL, 1) == 256000000000ULL, "no drift");
    /* p/q = 1e9/3: idx 3 -> exactly 3 * 2.4e9*1024*3/1e9 = 22118.4 -> floor 22118 */
    CHECK(tl_issue_tick(0, 3, 1000000000ULL, 3) == 22118, "rational rate");
    CHECK(tl_issue_tick(100, 0, 1, 1) == 100, "t0 offset");
    CHECK(tl_ticks_to_ns(2458) > 1.0001 && tl_ticks_to_ns(2458) < 1.0003, "ticks->ns");
    puts("tl_tick_test: ALL PASS");
    return 0;
}
