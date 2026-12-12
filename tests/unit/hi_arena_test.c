/* tests/unit/hi_arena_test.c -- hi_dev.h's pure inline: how many TIMES the
 * arena leg is launched with under each mode (ds 2026-08-25-device-tracked-driver
 * §3.3).  Header-only: links nothing from hi_dev.c. */
#include <stdio.h>
#include "../../src/experiments/home_interference/hi_dev.h"
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

int main(void)
{
    /* pressure: TIMES is the active-set size, one lap */
    CHECK(hi_dev_arena_times(0, 7) == 128u, "pressure k=7");
    CHECK(hi_dev_arena_times(0, 0) == 1u,   "pressure k=0");
    /* serialize: the longest on-model TIMES that is a whole number of laps */
    CHECK(hi_dev_arena_times(1, 7) == (1u << 24) - 128u, "serialize k=7");
    CHECK(hi_dev_arena_times(1, 7) % 128u == 0, "serialize whole laps");
    CHECK(hi_dev_arena_times(1, 7) < (1u << 24), "serialize on-model");
    CHECK(hi_dev_arena_times(1, 13) == HI_DEV_TIMES_FULL(13), "serialize == the ring's TIMES");
    printf("%s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
