/**
 * File: tests/unit/plat_pmon_cha_filter_test.c
 * Author: Peichen Guo
 * Description:
 *   The CHA FILTER0 thread/core-ID encoding, and the no-hardware half of the
 *   tid programming contract (ds doc/specs/2026-08-25-ldir-sf-busy-update-
 *   ds.zh.md §8).
 *
 *   WHAT THIS GUARDS.  FILTER0 turns every `*_per_ins` figure this experiment
 *   reports from a class average over every core hitting the CHA into ONE
 *   core's number. Getting the field layout wrong does not fail: it filters
 *   onto some other core, and the counter then reports a small, plausible,
 *   entirely wrong figure. So the encoding is pinned here rather than trusted
 *   to a comment.
 *
 *   The layout, from the uncore guide Table 2-75 (p84) and Figure 2-4:
 *     tid[9:3] = Core-ID, tid[2:0] = Thread, bits 31:9 reserved and "SW must
 *     set to 0 else behavior is undefined".
 *
 *   THE HARDWARE HALF IS NOT TESTED HERE and cannot be: whether the sysfs
 *   `core_id` this repo feeds in is the SAME id the CHA means is a property of
 *   the silicon, and the ds gives it its own on-rig gate (U10: a tid'd insert
 *   count on a rung-0 `diff` cell must be about HALF the unfiltered one, not
 *   equal to it). What IS tested here is that a caller who asks for no filter
 *   gets no filter -- because the zero value of an "off" switch is the thing
 *   that decides whether every other probe in this repo keeps working.
 *
 *   NO ROOT, NO MSR, NO HARDWARE.
 */
#include <stdint.h>
#include <stdio.h>

#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) {                                                     \
            fails++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

static void test_tid_encoding(void)
{
    /* Core 0 thread 0 is a LEGAL tid and it encodes to 0 -- which is exactly
     * why "no filter" cannot be spelled 0 anywhere in this API. */
    CHECK(CHA_FILTER0_TID(0, 0) == 0u, "core 0 thread 0 encodes to 0");
    CHECK(PLAT_CHA_TID_OFF < 0,
          "PLAT_CHA_TID_OFF must be negative: 0 is core 0, not 'off'");

    /* The core id moves to bit 3 and the thread occupies the low three bits. */
    CHECK(CHA_FILTER0_TID(1, 0) == 0x08u, "core 1 -> 0x08");
    CHECK(CHA_FILTER0_TID(4, 0) == 0x20u, "core 4 -> 0x20");
    CHECK(CHA_FILTER0_TID(4, 1) == 0x21u, "core 4 thread 1 -> 0x21");
    CHECK(CHA_FILTER0_TID(0, 7) == 0x07u, "thread 7 fills the low three bits");

    /* The field is ten bits: 127 is the widest core id that fits, and anything
     * above it must be MASKED rather than silently spilling into the reserved
     * bits the guide says software must leave zero. */
    CHECK(CHA_FILTER0_TID(127, 0) == 0x3F8u, "core 127 -> 0x3F8, the top core");
    CHECK((CHA_FILTER0_TID(128, 0) & ~CHA_FILTER0_TID_MASK) == 0u,
          "an out-of-range core must not reach bits 31:9");
    CHECK((CHA_FILTER0_TID(4, 9) & ~CHA_FILTER0_TID_MASK) == 0u,
          "an out-of-range thread must not reach bits 31:9");
    /* Thread is three bits, so 9 wraps to 1 rather than colliding with core. */
    CHECK(CHA_FILTER0_TID(4, 9) == 0x21u, "thread 9 masks to thread 1");

    /* The two halves must not overlap: shifting the core by 3 is what leaves
     * room for the thread, and CHA_FILTER0_TID_THREAD_MASK is that room. */
    CHECK((1u << CHA_FILTER0_TID_CORE_SHIFT) - 1u
              == CHA_FILTER0_TID_THREAD_MASK,
          "the thread mask must be exactly the bits below the core shift");
    CHECK(CHA_FILTER0_TID_MASK == 0x3FFu, "tid is bits [9:0]");
}

static void test_register_addresses(void)
{
    /* FILTER0 is offset 0xE of each CHA's 16-MSR window: CHA 0 -> 0x200E,
     * CHA 1 -> 0x201E, ... CHA 59 -> 0x23BE (Table 1-9, pp.19-21). Offset 0xE
     * sits ABOVE the four counters (0x8..0xB) and must not collide with them
     * or with the controls (0x2..0x5) or the unit control (0x0). */
    CHECK(CHA_FILTER0_OFFSET == 0xE, "FILTER0 is at offset 0xE");
    CHECK(CHA_FILTER0_OFFSET != CHA_UNIT_CTRL_OFFSET,
          "FILTER0 must not alias the unit control");
    for (uint32_t i = 0; i < 4; i++) {
        CHECK(CHA_FILTER0_OFFSET != CHA_CTRL_OFFSET + i,
              "FILTER0 must not alias control %u", i);
        CHECK(CHA_FILTER0_OFFSET != CHA_CTR_OFFSET + i,
              "FILTER0 must not alias counter %u", i);
    }
    const uint32_t base0 = CHA_PMON_MSR_ADDR_BASE;
    CHECK(base0 + CHA_FILTER0_OFFSET == 0x200Eu, "CHA 0 FILTER0 is 0x200E");
    CHECK(base0 + 1u * CHA_PMON_MSR_STRIDE + CHA_FILTER0_OFFSET == 0x201Eu,
          "CHA 1 FILTER0 is 0x201E");
    CHECK(base0 + 59u * CHA_PMON_MSR_STRIDE + CHA_FILTER0_OFFSET == 0x23BEu,
          "CHA 59 FILTER0 is 0x23BE");
}

static void test_enable_bit(void)
{
    /* Both halves are needed (guide p84: set .tid_en AND fill the tid). The
     * enable bit is 16, and this repo already had a spelling of it for the TOR
     * events -- the two must stay the same bit or a non-TOR group would enable
     * nothing. */
    CHECK(CHA_PMON_CTL_TID_EN_MASK == TOR_INSERT_PMON_CTL_TID_EN_MASK,
          "the two spellings of tid_en must be the same bit");
    CHECK(CHA_PMON_CTL_TID_EN_MASK == (1ULL << 16), "tid_en is bit 16");
    /* It must not collide with the umask field [15:8], the event select [7:0]
     * or the reset bit, all of which plat_cha_program ORs into the same word. */
    CHECK((CHA_PMON_CTL_TID_EN_MASK & PMON_CTL_UMASK_MASK) == 0,
          "tid_en must not overlap the umask field");
    CHECK((CHA_PMON_CTL_TID_EN_MASK & PMON_CTL_EV_SEL_MASK) == 0,
          "tid_en must not overlap the event-select field");
    CHECK((CHA_PMON_CTL_TID_EN_MASK & PMON_CTL_RST_MASK) == 0,
          "tid_en must not overlap the counter-reset bit");
}

static void test_no_handle_paths(void)
{
    /* The API must be safe to call with no handle -- a probe that failed to
     * open the MSR fds still runs its cells with the counter columns empty,
     * and it must not fault on the way. */
    CHECK(plat_cha_program_tid(NULL, NULL, 4, 5) == -1, "NULL handle refused");
    CHECK(plat_cha_tid_written(NULL) == PLAT_CHA_TID_OFF,
          "no handle reports no filter");
    /* A tid that cannot fit the field is a caller bug and must be REFUSED, not
     * masked: masking would filter onto a core the caller did not ask for. */
    plat_cha_evt_t e = { "x", 0x35, 0x01, 0 };
    CHECK(plat_cha_program_tid(NULL, &e, 1, (int)CHA_FILTER0_TID_MASK + 1) == -1,
          "an over-wide tid is refused");
}

int main(void)
{
    test_tid_encoding();
    test_register_addresses();
    test_enable_bit();
    test_no_handle_paths();
    printf("plat_pmon_cha_filter_test: %s (%d failures)\n",
           fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
