/**
 * File: tests/smoke/tgen_smoke_common.h
 * Author: Peichen Guo
 * Description:
 *   The four things tgen_bstat_smoke and tgen_pressure_smoke share: this
 *   directory's FAILF / verdict() idiom, a per-rung PASS/FAIL line, the
 *   45-counter BSTAT dump, and the RECOVERY LADDER.
 *
 *   FAILF and verdict() are copied verbatim from tests/smoke/tgen_test.c so the
 *   directory keeps ONE verdict idiom. They live here only because the recovery
 *   ladder needs to sit next to them.
 *
 *   THE RECOVERY LADDER IS WHY THIS HEADER EXISTS, AND IT IS NOT BOILERPLATE.
 *
 *   Both new programs can leave the device in a state no previous smoke test
 *   could. tgen_pressure_start() returns WITH THE GENERATOR STILL ISSUING — it
 *   is the one call in this API that outlives itself — and TGEN_MODE,
 *   TGEN_RATE and TGEN_PRESSURE_OPS are all sticky across a task, across a soft
 *   reset, and across process exit (see "THE STICKY-CONFIG RULE" in
 *   include/device/traffic_generator.h). A program that dies on an error
 *   without clearing them hands the NEXT process — possibly another session,
 *   possibly days later — a generator that silently turns their ordinary batch
 *   into an infinite pressure run, gets it refused, or caps its issue rate.
 *   The damage is not to the run that leaked it.
 *
 *   The driver now guards the DEATH case itself (tgen_pressure_start()
 *   installs an atexit hook and fatal-signal handlers), so this ladder covers
 *   the ERROR case: a program that survived its own failure and has to hand the
 *   device back.
 *
 *   That sequence is therefore written once. The alternative already
 *   happened: nine hand-copied CHA-PMON blocks, eight of them
 *   missing the 48-bit mask.
 */

#ifndef TGEN_SMOKE_COMMON_H
#define TGEN_SMOKE_COMMON_H

#include <stdio.h>
#include <stdint.h>

#include "device/avmm.h"
#include "device/traffic_generator.h"

/* One-line failure note on stderr, naming expected vs seen. */
static int g_fails = 0;
#define FAILF(...)                                   \
    do {                                             \
        fprintf(stderr, "FAIL: " __VA_ARGS__);       \
        fputc('\n', stderr);                         \
        g_fails++;                                   \
    } while (0)

static inline int verdict(void)
{
    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}

/**
 * rung - close one rung of a ladder and say whether it held.
 *
 * @name:         what the rung proved, for the log line.
 * @fails_before: g_fails as it stood when the rung opened.
 *
 * Returns 1 when the rung added no failures. A ladder gates the next rung on
 * this, because a rung run on top of a broken one produces a second failure
 * that describes the first one's damage rather than its own — which is how a
 * bring-up log ends up with five FAIL lines and one cause.
 */
static inline int rung(const char *name, int fails_before)
{
    int ok = (g_fails == fails_before);
    printf("[rung] %-34s %s\n", name, ok ? "PASS" : "FAIL");
    fflush(stdout);
    return ok;
}

/* ---- BSTAT counter dump -------------------------------------------------- */

static inline void tgen_smoke_print_bank(const tgen_bstat_t *b, int port)
{
    static const char *const ch_name[TGEN_BSTAT_CH_N] = {
        "AR", "AW", "W ", "R ", "B "
    };
    int c;

    for (c = 0; c < TGEN_BSTAT_CH_N; c++)
        printf("    P%d %s  valid=%-12llu stall=%-12llu fire=%-12llu\n",
               port, ch_name[c],
               (unsigned long long)tgen_bstat_ch(b, port, (tgen_bstat_ch_t)c,
                                                 TGEN_BSTAT_VALID),
               (unsigned long long)tgen_bstat_ch(b, port, (tgen_bstat_ch_t)c,
                                                 TGEN_BSTAT_STALL),
               (unsigned long long)tgen_bstat_ch(b, port, (tgen_bstat_ch_t)c,
                                                 TGEN_BSTAT_FIRE));
}

/**
 * tgen_smoke_print_bstat - print all 45 counters, labelled.
 *
 * Called BEFORE any criterion is evaluated, in both programs. A smoke test
 * whose only record of what the hardware said is its own failure message costs
 * a second hardware run to diagnose, and hardware runs on this rig are the
 * scarce resource — the device is a singleton and two processes on it is a
 * power-cycle-only failure.
 *
 * Shared rather than copied because the labels are a hand-synced mirror of the
 * RTL's index enum: a second copy is a second thing to forget when the enum
 * grows, and a mislabelled counter does not fail, it lies.
 */
static inline void tgen_smoke_print_bstat(const tgen_bstat_t *b)
{
    printf("\n[bstat] batch counters\n");
    printf("    BAT_CYCLES            %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_BAT_CYCLES]);
    printf("    BAT_BUSY_CYCLES       %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_BAT_BUSY_CYCLES]);
    printf("    BAT_TASKS_DONE        %llu   (response packets pushed — a "
           "refusal and a mid-run reset-done count too)\n",
           (unsigned long long)b->c[TGEN_BSTAT_BAT_TASKS_DONE]);
    printf("    BAT_OPS_ISSUED        %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_BAT_OPS_ISSUED]);
    printf("    BAT_OPS_DONE          %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_BAT_OPS_DONE]);

    printf("\n[bstat] channel banks\n");
    tgen_smoke_print_bank(b, 1);
    tgen_smoke_print_bank(b, 0);

    printf("\n[bstat] occupancy (JOINT over both ports, not per-port)\n");
    printf("    RD_INFLIGHT_ACC       %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_RD_INFLIGHT_ACC]);
    printf("    WR_INFLIGHT_ACC       %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_WR_INFLIGHT_ACC]);
    printf("    RD_INFLIGHT_MAX       %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_RD_INFLIGHT_MAX]);
    printf("    WR_INFLIGHT_MAX       %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_WR_INFLIGHT_MAX]);

    printf("\n[bstat] controller residency (the four buckets are one-hot)\n");
    printf("    ST_IDLE_CYCLES        %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_ST_IDLE_CYCLES]);
    printf("    ST_EXEC_CYCLES        %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_ST_EXEC_CYCLES]);
    printf("    ST_WAIT_CYCLES        %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_ST_WAIT_CYCLES]);
    printf("    ST_PUSH_CYCLES        %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_ST_PUSH_CYCLES]);
    printf("    IDLE_CMD_EMPTY        %llu   (idle AND command FIFO empty = "
           "the host's own requeue gap)\n",
           (unsigned long long)b->c[TGEN_BSTAT_IDLE_CMD_EMPTY]);

    printf("\n[bstat] flags\n");
    printf("    INFLIGHT_UNDERFLOW    %llu\n",
           (unsigned long long)b->c[TGEN_BSTAT_INFLIGHT_UNDERFLOW]);

    printf("\n[bstat] tgen_bstat_mops() = %.2f Mops/s\n",
           tgen_bstat_mops(b));
    fflush(stdout);
}

/**
 * tgen_smoke_recover - put the generator back to idle, whatever went wrong.
 *
 * @tag:           appears in every line this prints, so a log with two recovery
 *                 attempts in it says which is which.
 * @stop_pressure: 1 when a manual pressure run might still be issuing. The stop
 *                 is idempotent and safe with no session open (it is the
 *                 documented recovery lever for a run whose owner died), but it
 *                 does enqueue a STOP_BOTH whose completion has to be drained,
 *                 so a program that never touches pressure passes 0 and keeps
 *                 its log clean.
 *
 * The ladder, in this order, and each step exists for a different failure:
 *   1. stop a run that is still issuing         (the device is still working)
 *   2. ACK every completion the FSM holds       (DEVICE_READY stays 0 until it
 *                                                is acknowledged, so skipping
 *                                                this makes step 5 read like a
 *                                                wedge when nothing is wrong)
 *   3. tgen_pressure_disarm()                   (the sticky registers — MODE,
 *                                                RATE, PRESSURE_OPS and both
 *                                                walker banks' CTRL; step 4
 *                                                does NOT clear them,
 *                                                tgen_reset() preserves the
 *                                                config bank by design)
 *   4. soft reset and wait for idle             (drain the AXI channels)
 *   5. READ BACK all of them and check          (do not assume step 3 landed:
 *                                                a failed MMIO write is exactly
 *                                                the case this is recovering
 *                                                from)
 *
 * STEP 3 CALLS THE DRIVER'S OWN DISARM RATHER THAN RE-TYPING THE REGISTER
 * LIST. This file used to write MODE and PRESSURE_OPS by hand, and so did
 * tgen_pressure_smoke's check_clean(), and so did the driver — three copies of
 * a list that the header said had three entries and all three copies had two.
 * TGEN_RATE was the missing one, and it is the one whose leak is silent. One
 * list, one place.
 *
 * Returns 0 when the device reads back idle with all three sticky registers
 * clear, -1 otherwise — in which case the caller's next step is the escalation
 * ladder `sudo bin/tgen_test <BDF> --reset-only`, and after that a power cycle.
 */
static inline int tgen_smoke_recover(tgen_handle_t *h, const char *tag,
                                     int stop_pressure)
{
    uint64_t ready = 0, mode = 0, rate = 0, pops = 0, done = 0;
    uint64_t wk1 = 0, wk0 = 0;
    int rc = 0, i;

    if (!h) return -1;
    fprintf(stderr, "[recover] %s: returning the generator to idle\n", tag);

    /* 1. A manual pressure run does not end by itself. */
    if (stop_pressure && tgen_pressure_stop(h, NULL) != 0)
        fprintf(stderr, "[recover] %s: tgen_pressure_stop reported a problem — "
                "continuing down the ladder anyway\n", tag);

    /* 2. Drain completions. Bounded: each ACK clears one shadow, and there is
     *    only ever one un-ACKed completion plus whatever step 1 just pushed. */
    for (i = 0; i < 4; i++) {
        if (avmm_mem_read64(&h->mem, TGEN_LAST_TASK_DONE, &done) != 0) {
            rc = -1;
            break;
        }
        if ((done & 0x7u) == 0)
            break;
        fprintf(stderr, "[recover] %s: ACKing a held completion (%s)\n",
                tag, tgen_status_str((tgen_status_t)(done & 0x7u)));
        (void)tgen_wait_batch(h, NULL);
    }

    /* 3. The sticky registers, from the one place that owns the list.
     *    tgen_pressure_disarm() clears both walker banks' CTRL too, so the
     *    walker needs no rung of its own here — the same "one list, one
     *    place" argument that put TGEN_RATE in it. */
    if (tgen_pressure_disarm(h) != 0)
        rc = -1;

    /* 4. Soft reset, then wait for the FSM to come back. */
    if (tgen_reset(h) != 0)
        rc = -1;
    if (tgen_check_ready(h) != 0)
        rc = -1;

    /* 5. Prove it. */
    if (avmm_mem_read64(&h->mem, TGEN_DEVICE_READY,     &ready) != 0 ||
        avmm_mem_read64(&h->mem, TGEN_MODE_REG,         &mode)  != 0 ||
        avmm_mem_read64(&h->mem, TGEN_RATE_REG,         &rate)  != 0 ||
        avmm_mem_read64(&h->mem, TGEN_PRESSURE_OPS_REG, &pops)  != 0 ||
        avmm_mem_read64(&h->mem, TGEN_WALK_CTRL_REG(1), &wk1)   != 0 ||
        avmm_mem_read64(&h->mem, TGEN_WALK_CTRL_REG(0), &wk0)   != 0) {
        fprintf(stderr, "[recover] %s: the post-recovery readback itself "
                "failed — the BAR is not answering\n", tag);
        return -1;
    }
    fprintf(stderr, "[recover] %s: DEVICE_READY=%llu TGEN_MODE=0x%llx "
            "TGEN_RATE=%llu TGEN_PRESSURE_OPS=%llu WALK_CTRL=0x%llx/0x%llx\n",
            tag,
            (unsigned long long)(ready & 1ull),
            (unsigned long long)(mode & TGEN_MODE_ALL),
            (unsigned long long)(rate & 0xFFFFFFFFull),
            (unsigned long long)(pops & 0xFFFFFFFFull),
            (unsigned long long)(wk1 & 0x1FFull),
            (unsigned long long)(wk0 & 0x1FFull));

    if (!(ready & 1ull))                 rc = -1;
    if ((mode & TGEN_MODE_ALL) != 0)     rc = -1;
    if ((rate & 0xFFFFFFFFull) != 0)     rc = -1;
    if ((pops & 0xFFFFFFFFull) != 0)     rc = -1;
    /* A leaked walk_en is the one that does not break THIS run. On a
     * pre-walker bitstream both reads are 0 anyway, so this costs nothing. */
    if ((wk1 & 0x1FFull) != 0)           rc = -1;
    if ((wk0 & 0x1FFull) != 0)           rc = -1;

    if (rc)
        fprintf(stderr, "[recover] %s: RECOVERY INCOMPLETE. Escalate with "
                "`sudo bin/tgen_test <BDF> --reset-only` (CXL Reset -> PCIe "
                "Reset -> sysfs remove+rescan). If any of the sticky trio is "
                "still set, clear it by hand with a 64-bit write of 0 to BAR2 "
                "offsets 0x%04x (MODE), 0x%04x (RATE) and 0x%04x "
                "(PRESSURE_OPS) — all three are sticky across process exit and "
                "will break the NEXT run, not this one.\n",
                tag, (unsigned)TGEN_MODE_REG, (unsigned)TGEN_RATE_REG,
                (unsigned)TGEN_PRESSURE_OPS_REG);
    return rc;
}

#endif /* TGEN_SMOKE_COMMON_H */
