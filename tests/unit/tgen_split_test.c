/**
 * File:   tests/unit/tgen_split_test.c
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * The two-port task splits, as pure arithmetic. No root, no FPGA, no BAR.
 *
 * WHAT THIS PINS. Both splitters answer the same question — "given one
 * single-port walk, what does each engine walk?" — and both are only correct
 * if the two halves PARTITION that walk: no line visited twice, no line
 * missed, and the sum of the two TIMES equal to the original. A splitter that
 * gets this wrong does not fail; it publishes a bandwidth number for a working
 * set that is not the one the row claims.
 *
 * The two differ in exactly one thing and this file is where that difference
 * is written down:
 *   tgen_dual_split_cfg   even/odd, stride DOUBLED, port 0 offset by one line.
 *                         Same lines, interleaved. For two ports doing the
 *                         same thing.
 *   tgen_dual_halves_cfg  contiguous halves, stride UNCHANGED, port 0 offset
 *                         by ceil(times/2) lines. DISJOINT ranges, and two
 *                         independent prototypes, so one port may read while
 *                         the other writes.
 *
 * The stride is the trap. A halves split that doubled the stride (the reflex
 * carried over from the even/odd one) would walk port 0 off the end of the
 * task, and every line past the midpoint would be touched twice while the
 * upper half of the window was never touched at all.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "traffic_generator.h"

static int fails;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fails++;                                                          \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                     \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

#define LINE 64u

/* ------------------------------------------------------------------ */
/* the even/odd split (existing behaviour, pinned so the new one cannot
 * be "fixed" by breaking it)                                          */
/* ------------------------------------------------------------------ */

static void case_split_even_odd(void)
{
    tgen_config_t proto, c1, c0;

    memset(&proto, 0, sizeof(proto));
    proto.cache_hint = TGEN_HINT_RD_NC;
    proto.pattern    = 0xABCDull;

    tgen_dual_halves_cfg(&proto, &proto, 0, 0, LINE, &c1, &c0); /* unused warm */

    tgen_dual_split_cfg(&proto, 0x40000000ull, 100, LINE, &c1, &c0);
    CHECK(c1.address == 0x40000000ull, "p1 addr %llu",
          (unsigned long long)c1.address);
    CHECK(c0.address == 0x40000000ull + LINE, "p0 addr %llu",
          (unsigned long long)c0.address);
    CHECK(c1.times == 50 && c0.times == 50, "times %u/%u", c1.times, c0.times);
    CHECK(c1.stride == 2 * LINE && c0.stride == 2 * LINE,
          "stride %u/%u — the even/odd split MUST double it", c1.stride,
          c0.stride);
    CHECK(c1.times + c0.times == 100, "the union is the whole walk");
    /* Every field the split does not own rides through untouched. */
    CHECK(c1.pattern == 0xABCDull && c0.pattern == 0xABCDull,
          "the prototype's other fields survive");

    /* The ceiling goes to port 1, so times==1 arms port 1 alone. */
    tgen_dual_split_cfg(&proto, 0x1000ull, 1, LINE, &c1, &c0);
    CHECK(c1.times == 1 && c0.times == 0, "times==1 is port 1 only (%u/%u)",
          c1.times, c0.times);

    tgen_dual_split_cfg(&proto, 0x1000ull, 7, LINE, &c1, &c0);
    CHECK(c1.times == 4 && c0.times == 3, "odd count: ceiling to port 1 (%u/%u)",
          c1.times, c0.times);
}

/* ------------------------------------------------------------------ */
/* the contiguous-halves split                                         */
/* ------------------------------------------------------------------ */

static void case_halves_partition(void)
{
    tgen_config_t p1, p0, c1, c0;

    memset(&p1, 0, sizeof(p1));
    memset(&p0, 0, sizeof(p0));
    p1.cache_hint = TGEN_HINT_RD_NC;
    p1.is_write   = 0;
    p0.cache_hint = TGEN_HINT_WR_NC;
    p0.is_write   = 1;
    p0.pattern_delta = 0x11ull;

    tgen_dual_halves_cfg(&p1, &p0, 0x40000000ull, 1000, LINE, &c1, &c0);

    CHECK(c1.address == 0x40000000ull, "p1 starts at the task base");
    CHECK(c0.address == 0x40000000ull + 500ull * LINE,
          "p0 starts at the midpoint, got %llu",
          (unsigned long long)c0.address);
    CHECK(c1.times == 500 && c0.times == 500, "times %u/%u", c1.times, c0.times);
    CHECK(c1.stride == LINE && c0.stride == LINE,
          "the halves are CONTIGUOUS: stride stays at one line, got %u/%u",
          c1.stride, c0.stride);
    CHECK(c1.times + c0.times == 1000, "sum(times) == the whole walk");

    /* The two directions ride their own prototype. This is the whole point:
     * one bank of config registers, two legs, two different hints. */
    CHECK(c1.is_write == 0 && c1.cache_hint == TGEN_HINT_RD_NC,
          "port 1 keeps proto1's direction and hint");
    CHECK(c0.is_write == 1 && c0.cache_hint == TGEN_HINT_WR_NC,
          "port 0 keeps proto0's direction and hint");
    CHECK(c0.pattern_delta == 0x11ull, "port 0 keeps proto0's write pattern");
    CHECK(c1.pattern_delta == 0ull,
          "port 1 does NOT inherit the write half's pattern delta");
}

/* The partition property, exhaustively, over every small count. Every line
 * index of the original walk must be covered exactly once. */
static void case_halves_disjoint_and_complete(void)
{
    tgen_config_t proto, c1, c0;
    uint32_t times;

    memset(&proto, 0, sizeof(proto));

    for (times = 1; times <= 64; times++) {
        unsigned char seen[64 + 1];
        uint32_t i;
        int bad = 0;

        memset(seen, 0, sizeof(seen));
        tgen_dual_halves_cfg(&proto, &proto, 0, times, LINE, &c1, &c0);

        CHECK(c1.times + c0.times == times,
              "times=%u: sum is %u", times, c1.times + c0.times);
        CHECK(c1.times >= c0.times,
              "times=%u: the remainder goes to port 1 (%u/%u)",
              times, c1.times, c0.times);
        CHECK(c1.times - c0.times <= 1,
              "times=%u: the halves differ by at most one line (%u/%u)",
              times, c1.times, c0.times);

        for (i = 0; i < c1.times; i++) {
            uint64_t off = c1.address + (uint64_t)i * c1.stride;
            uint32_t idx = (uint32_t)(off / LINE);
            if (idx >= times || seen[idx]) bad = 1;
            else seen[idx] = 1;
        }
        for (i = 0; i < c0.times; i++) {
            uint64_t off = c0.address + (uint64_t)i * c0.stride;
            uint32_t idx = (uint32_t)(off / LINE);
            if (idx >= times || seen[idx]) bad = 1;
            else seen[idx] = 1;
        }
        CHECK(!bad, "times=%u: the two halves overlap or run past the task",
              times);
        for (i = 0; i < times; i++)
            if (!seen[i]) bad = 1;
        CHECK(!bad, "times=%u: some line of the walk is visited by neither port",
              times);
    }
}

static void case_halves_degenerate(void)
{
    tgen_config_t proto, c1, c0;

    memset(&proto, 0, sizeof(proto));

    tgen_dual_halves_cfg(&proto, &proto, 0x2000ull, 1, LINE, &c1, &c0);
    CHECK(c1.times == 1 && c0.times == 0,
          "times==1 arms port 1 alone (%u/%u)", c1.times, c0.times);
    CHECK(c1.address == 0x2000ull, "and port 1 keeps the base address");

    tgen_dual_halves_cfg(&proto, &proto, 0x2000ull, 0, LINE, &c1, &c0);
    CHECK(c1.times == 0 && c0.times == 0, "times==0 arms nothing");

    /* A NULL out-parameter must be a no-op, not a write through NULL: the
     * callers hand this the same pointers on every task of a 13000-task
     * stream. */
    tgen_dual_halves_cfg(NULL, &proto, 0x2000ull, 8, LINE, &c1, &c0);
    tgen_dual_halves_cfg(&proto, NULL, 0x2000ull, 8, LINE, &c1, &c0);
    tgen_dual_halves_cfg(&proto, &proto, 0x2000ull, 8, LINE, NULL, &c0);
    tgen_dual_halves_cfg(&proto, &proto, 0x2000ull, 8, LINE, &c1, NULL);
}

/* The two splitters must not be interchangeable. A halves call that behaved
 * like the even/odd one (or the reverse) is the bug this pins: same TIMES,
 * different addresses and strides. */
static void case_the_two_differ(void)
{
    tgen_config_t proto, s1, s0, h1, h0;

    memset(&proto, 0, sizeof(proto));
    tgen_dual_split_cfg(&proto, 0x80000000ull, 4096, LINE, &s1, &s0);
    tgen_dual_halves_cfg(&proto, &proto, 0x80000000ull, 4096, LINE, &h1, &h0);

    CHECK(s1.times == h1.times && s0.times == h0.times,
          "both splits divide the work the same way");
    CHECK(s0.address != h0.address,
          "port 0 starts in a different place (%llu vs %llu)",
          (unsigned long long)s0.address, (unsigned long long)h0.address);
    CHECK(s1.stride == 2 * h1.stride,
          "the even/odd stride is twice the contiguous one (%u vs %u)",
          s1.stride, h1.stride);

    /* And the ranges: the halves split's port 1 must stop at the midpoint,
     * while the even/odd split's port 1 reaches the last line of the task. */
    CHECK(h1.address + (uint64_t)(h1.times - 1) * h1.stride
              == 0x80000000ull + 2047ull * LINE,
          "the halves' port 1 ends at the midpoint");
    CHECK(s1.address + (uint64_t)(s1.times - 1) * s1.stride
              == 0x80000000ull + 4094ull * LINE,
          "the even/odd port 1 reaches the far end of the task");
}

int main(void)
{
    printf("== tgen_split_test ==\n");
    case_split_even_odd();
    case_halves_partition();
    case_halves_disjoint_and_complete();
    case_halves_degenerate();
    case_the_two_differ();

    if (fails) {
        printf("tgen_split_test: %d FAILURE(S)\n", fails);
        return 1;
    }
    printf("tgen_split_test: ok\n");
    return 0;
}
