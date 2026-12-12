/* tests/unit/hi_dev_test.c -- the pure half of the device actor (hi_dev.h):
 * TIMES arithmetic, BSTAT-window merging into samples, VA of the i-th line. */
#include <stdio.h>
#include <string.h>
#include "../../src/experiments/home_interference/hi_dev.h"
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void test_times(void)
{
    CHECK(hi_dev_times(13) == (1u << 24) - (1u << 13), "k=13");
    CHECK(hi_dev_times(13) % (1u << 13) == 0, "whole laps");
    CHECK(hi_dev_times(13) < (1u << 24), "on-model");
    CHECK(hi_dev_times(0) == (1u << 24) - 1u, "k=0");
}
static void test_merge(void)
{
    /* 4 windows: 100 ops @ 40000 cyc, 0 ops @ 1000 cyc (folded), 30 ops, 40 ops -> 2 samples at min 64 */
    uint64_t cyc[4] = { 40000, 1000, 12000, 16000 }, p1[4] = { 100, 0, 30, 40 }, out[8];
    long n = hi_dev_merge(cyc, p1, 4, 64, out, 8);
    CHECK(n == 2, "n=%ld", n);
    CHECK(out[0] == 40000ull * HI_DEV_PS_PER_CYCLE / 100, "s0=%llu", (unsigned long long)out[0]);
    CHECK(out[1] == (1000ull + 12000 + 16000) * HI_DEV_PS_PER_CYCLE / 70, "s1=%llu", (unsigned long long)out[1]);
    /* a trailing partial window is dropped, never emitted short */
    uint64_t c2[2] = { 100, 100 }, q2[2] = { 10, 10 };
    CHECK(hi_dev_merge(c2, q2, 2, 64, out, 8) == 0, "short tail dropped");
    /* max caps the output */
    uint64_t c3[3] = { 1, 1, 1 }, q3[3] = { 64, 64, 64 };
    CHECK(hi_dev_merge(c3, q3, 3, 64, out, 2) == 2, "capped");
}
static void test_va(void)
{
    hi_dev_t d; memset(&d, 0, sizeof d);
    d.win_pa = 0x200000000ULL; d.win_va = 0x7f0000000000ULL;
    d.w1.base = d.win_pa + 0x1000; d.w1.m = 2; d.k1 = 2;
    d.w1.basis[0] = 0x40; d.w1.basis[1] = 0x20000;
    CHECK(hi_dev_va(&d, 1, 0) == d.win_va + 0x1000, "i=0");
    CHECK(hi_dev_va(&d, 1, 1) == d.win_va + 0x1040, "i=1");
    CHECK(hi_dev_va(&d, 1, 3) == d.win_va + 0x21040, "i=3");
    CHECK(hi_dev_va(&d, 1, 4) == hi_dev_va(&d, 1, 0), "i wraps mod 2^k");
    volatile uint64_t *list[4];
    CHECK(hi_dev_ring_list(&d, list, 4) == 4 && (uint64_t)(uintptr_t)list[2] == d.win_va + 0x21000, "ring list");
}
int main(void) { test_times(); test_merge(); test_va(); printf("%s\n", fails ? "FAIL" : "PASS"); return fails ? 1 : 0; }
