/* tests/unit/hi_poke_test.c -- the pure half of the freshness witness
 * (hi_poke.h): which line the i-th poke hits, and G19's delivered-rate check
 * (ds 2026-08-25-device-tracked-driver §3.4, §5.3). */
#include <stdio.h>
#include "../../src/experiments/home_interference/hi_poke.h"
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void test_index(void)
{
    CHECK(hi_poke_index(0, 128) == 0,     "first poke is line 0");
    CHECK(hi_poke_index(127, 128) == 127, "last of the lap");
    CHECK(hi_poke_index(128, 128) == 0,   "wraps");
    CHECK(hi_poke_index(5000, 128) == 5000 % 128, "5000th");
    CHECK(hi_poke_index(7, 0) == 0,       "n=0 never indexes");
}
static void test_rate_ok(void)
{
    /* 200 us over 1.0 s = 5000 nominal; [4000, 6000] passes */
    CHECK(hi_poke_rate_ok(5000, 1.0, 200),  "nominal");
    CHECK(hi_poke_rate_ok(4000, 1.0, 200),  "low edge");
    CHECK(hi_poke_rate_ok(6000, 1.0, 200),  "high edge");
    CHECK(!hi_poke_rate_ok(3999, 1.0, 200), "under");
    CHECK(!hi_poke_rate_ok(6001, 1.0, 200), "over");
    CHECK(!hi_poke_rate_ok(5000, 0.0, 200), "no window");
    CHECK(!hi_poke_rate_ok(5000, 1.0, 0),   "no period");
}
int main(void) { test_index(); test_rate_ok(); printf("%s\n", fails ? "FAIL" : "PASS"); return fails ? 1 : 0; }
