/**
 * File: tests/unit/plat_pmon_cha_test.c
 * Author: Peichen Guo
 * Description:
 *   Pure unit test for the arithmetic half of plat_pmon_cha: plat_cha_delta,
 *   plat_cha_sum and plat_cha_at. NO root, NO MSR, NO hardware — snapshots are
 *   built in memory, which is precisely why plat_cha_delta takes two snapshots
 *   instead of reading the counters itself.
 *
 *   This test exists because of a real bug: eight of the nine hand-copied CHA
 *   blocks in this repo subtracted raw 64-bit read-backs, and CHA counters on
 *   this Sapphire Rapids part return garbage above bit 47. The garbage case
 *   below (case 2) is the regression test for that bug — if someone ever
 *   "simplifies" plat_cha_delta back to a plain subtraction, case 2 fails.
 *
 *   Build/run: make plat_pmon_cha_test && ./bin/plat_pmon_cha_test -> ALL PASS
 *   Exit code 0 = pass, 1 = at least one check failed.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "platform/plat_pmon_cha.h"

static int fails = 0;

#define CHECK(c) do { \
    if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } \
} while (0)

#define CHECK_EQ(got, want) do { \
    int64_t g_ = (int64_t)(got), w_ = (int64_t)(want); \
    if (g_ != w_) { \
        printf("FAIL %s:%d: %s == %lld, want %lld\n", \
               __FILE__, __LINE__, #got, (long long)g_, (long long)w_); \
        fails++; \
    } \
} while (0)

/* Garbage the hardware injects above the architectural 48 bits. */
#define GARBAGE (1ULL << 55)

int main(void)
{
    static plat_cha_snap_t a, b;
    static plat_cha_delta_t d;

    /* ---------------------------------------------------------------- case 1
     * Plain increment: the ordinary path. out = b - a. */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.c[0][3][1] = 100;
    b.c[0][3][1] = 175;
    plat_cha_delta(&a, &b, &d);
    CHECK_EQ(plat_cha_at(&d, 0, 3, 1), 75);

    /* Every other cell must be exactly 0 — plat_cha_delta zeroes @out first,
     * so a caller may reuse one delta struct across windows without clearing. */
    CHECK_EQ(plat_cha_at(&d, 0, 3, 0), 0);
    CHECK_EQ(plat_cha_at(&d, 0, 4, 1), 0);
    CHECK_EQ(plat_cha_at(&d, 1, 3, 1), 0);
    CHECK_EQ(plat_cha_sum(&d, 0, 1), 75);   /* the one nonzero cell */
    CHECK_EQ(plat_cha_sum(&d, 1, 1), 0);

    /* Identical snapshots => zero everywhere. */
    plat_cha_delta(&a, &a, &d);
    CHECK_EQ(plat_cha_at(&d, 0, 3, 1), 0);

    /* ---------------------------------------------------------------- case 2
     * THE REGRESSION TEST. Bit-55 garbage in either or both snapshots must be
     * masked away before differencing; the true 48-bit delta survives.
     * Raw subtraction would give +2^55, -2^55, or the right answer by luck. */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));

    a.c[0][0][0] = 100;                 /* garbage on the LATER read only  */
    b.c[0][0][0] = 175 | GARBAGE;
    a.c[0][1][0] = 100 | GARBAGE;       /* garbage on the EARLIER read only */
    b.c[0][1][0] = 175;
    a.c[0][2][0] = 100 | GARBAGE;       /* garbage on both                  */
    b.c[0][2][0] = 175 | GARBAGE;
    a.c[0][3][0] = 100 | (0xFFFFULL << 48);   /* all 16 high bits set       */
    b.c[0][3][0] = 175;
    plat_cha_delta(&a, &b, &d);
    CHECK_EQ(plat_cha_at(&d, 0, 0, 0), 75);
    CHECK_EQ(plat_cha_at(&d, 0, 1, 0), 75);
    CHECK_EQ(plat_cha_at(&d, 0, 2, 0), 75);
    CHECK_EQ(plat_cha_at(&d, 0, 3, 0), 75);
    /* And the sum is 4x75, not 75 +/- 2^55 — the whole point: one glitched
     * read must not be able to poison a per-socket sum. */
    CHECK_EQ(plat_cha_sum(&d, 0, 0), 300);

    /* A difference that is ONLY high-bit garbage (same low 48 bits) is 0. */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.c[1][7][2] = 4242;
    b.c[1][7][2] = 4242 | GARBAGE;
    plat_cha_delta(&a, &b, &d);
    CHECK_EQ(plat_cha_at(&d, 1, 7, 2), 0);

    /* A large but legitimate 48-bit delta is NOT clamped. */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.c[0][0][0] = 0;
    b.c[0][0][0] = (1ULL << 47);
    plat_cha_delta(&a, &b, &d);
    CHECK_EQ(plat_cha_at(&d, 0, 0, 0), (int64_t)(1ULL << 47));

    /* ---------------------------------------------------------------- case 3
     * Apparently-backwards counter clamps to 0, never negative. A counter
     * cannot do negative work; backwards means a reset or a glitch. */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.c[0][5][3] = 500;
    b.c[0][5][3] = 100;                 /* reset between the two snapshots */
    a.c[0][6][3] = (1ULL << 48) - 1;    /* 48-bit wrap: also clamped, by design */
    b.c[0][6][3] = 0;
    a.c[0][7][3] = 100 | GARBAGE;       /* backwards only after masking       */
    b.c[0][7][3] = 50;
    plat_cha_delta(&a, &b, &d);
    CHECK_EQ(plat_cha_at(&d, 0, 5, 3), 0);
    CHECK_EQ(plat_cha_at(&d, 0, 6, 3), 0);
    CHECK_EQ(plat_cha_at(&d, 0, 7, 3), 0);
    CHECK(plat_cha_at(&d, 0, 5, 3) >= 0);
    CHECK_EQ(plat_cha_sum(&d, 0, 3), 0);   /* no negative term drags the sum */

    /* ---------------------------------------------------------------- case 4
     * plat_cha_sum aggregates across the CHAs of ONE socket only, and only
     * the requested slot. Sockets and slots must not leak into each other. */
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    int64_t want_s0 = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        b.c[0][i][2] = (uint64_t)(i + 1);        /* socket 0, slot 2 */
        want_s0 += i + 1;
        b.c[1][i][2] = 1000;                     /* socket 1, slot 2 */
        b.c[0][i][3] = 7;                        /* socket 0, other slot */
    }
    plat_cha_delta(&a, &b, &d);
    CHECK_EQ(plat_cha_sum(&d, 0, 2), want_s0);
    CHECK_EQ(plat_cha_sum(&d, 1, 2), 1000 * PLAT_CHA_MAX);
    CHECK_EQ(plat_cha_sum(&d, 0, 3), 7 * PLAT_CHA_MAX);
    CHECK_EQ(plat_cha_sum(&d, 0, 0), 0);
    CHECK_EQ(plat_cha_at(&d, 0, PLAT_CHA_MAX - 1, 2), PLAT_CHA_MAX);

    /* ---------------------------------------------------------------- case 5
     * Out-of-range indices are handled safely (0, no read past the array).
     * Callers pass CHA ids straight out of a PA->CHA hash hammer, which
     * returns -1 when it cannot localize a home CHA. */
    CHECK_EQ(plat_cha_sum(&d, -1, 2), 0);
    CHECK_EQ(plat_cha_sum(&d, PLAT_CHA_SOCKETS, 2), 0);
    CHECK_EQ(plat_cha_sum(&d, 99, 2), 0);
    CHECK_EQ(plat_cha_sum(&d, 0, -1), 0);
    CHECK_EQ(plat_cha_sum(&d, 0, PLAT_CHA_SLOTS), 0);
    CHECK_EQ(plat_cha_sum(NULL, 0, 2), 0);

    CHECK_EQ(plat_cha_at(&d, -1, 0, 2), 0);
    CHECK_EQ(plat_cha_at(&d, PLAT_CHA_SOCKETS, 0, 2), 0);
    CHECK_EQ(plat_cha_at(&d, 0, -1, 2), 0);              /* hash hammer miss */
    CHECK_EQ(plat_cha_at(&d, 0, PLAT_CHA_MAX, 2), 0);
    CHECK_EQ(plat_cha_at(&d, 0, 0, -1), 0);
    CHECK_EQ(plat_cha_at(&d, 0, 0, PLAT_CHA_SLOTS), 0);
    CHECK_EQ(plat_cha_at(NULL, 0, 0, 2), 0);

    /* NULL snapshots must not crash and must leave @out fully zeroed. */
    memset(&d, 0xA5, sizeof(d));
    plat_cha_delta(NULL, &b, &d);
    CHECK_EQ(plat_cha_at(&d, 0, 0, 2), 0);
    CHECK_EQ(plat_cha_sum(&d, 1, 2), 0);
    plat_cha_delta(&a, NULL, &d);
    CHECK_EQ(plat_cha_sum(&d, 0, 2), 0);
    plat_cha_delta(&a, &b, NULL);       /* must simply return */

    /* ---------------------------------------------------------------- case 6
     * plat_cha_nactive is safe on a NULL handle (the unit test never opens
     * one — plat_cha_open needs root and /dev/cpu/N/msr). */
    CHECK_EQ(plat_cha_nactive(NULL, 0), 0);
    CHECK_EQ(plat_cha_nactive(NULL, PLAT_CHA_SOCKETS), 0);

    if (fails == 0) {
        printf("ALL PASS (plat_pmon_cha)\n");
        return 0;
    }
    printf("%d CHECK(s) FAILED (plat_pmon_cha)\n", fails);
    return 1;
}
