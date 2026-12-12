/**
 * File: tests/unit/ou_press_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The PEER-MEMORY COLD-READ UPI pressure actor (ds 2026-08-28-osb-upi-bwlat
 *   section 3.2, rewritten 2026-08-29). The clean-E cache-to-cache forward
 *   this file used to drive is a RETIRED traffic class; nothing here builds
 *   a cache state or names a holder.
 *
 *   WHAT IS PINNED, AND WHY EACH ONE IS INVISIBLE ON THE RIG:
 *
 *     THE FSM. COUNTED -> REARM must be refused. A rearm inside a counted
 *     slice re-flushes and re-loads the pool with the shutter OPEN, so the
 *     loaded window carries a burst of holder traffic the pressure-only
 *     bracket does not -- and the subtraction is then against a different
 *     machine. On the rig that shows up as a slightly odd counter, not as an
 *     error.
 *
 *     THE ONE-SHOT PROPERTY. The walk order must be a FULL CYCLE of the
 *     shard: every line visited exactly once. A permutation that repeats an
 *     index means the second read hits the consumer's own cache and generates
 *     NO link traffic, so the achieved rate decays inside the window while
 *     the actor still reports "running".
 *
 *     THE SHARD PARTITION. Every pool line belongs to exactly ONE reader, and
 *     that reader both FLUSHES it in the rearm and READS it in the counted
 *     slice. A line some other core flushed could still be in this core's own
 *     cache when the counted slice reaches it, and a cache hit generates no
 *     link traffic at all -- the achieved rate would decay inside the window
 *     while the actor still reported "running".
 *
 *     THE WARM-UP PREFIX IS SKIPPED, NOT REPLAYED. The counted cursor must
 *     start PAST every line the frozen warm-up consumed. Re-reading one is
 *     the same silent cache hit, and it is invisible on the rig: the actor
 *     reports the same op count either way.
 *
 *     THE PACING ARITHMETIC. `unpaced` must produce period 0, so the consumer
 *     loop takes no delay branch at all; and a target faster than one op per
 *     tick must also be 0 rather than 1, because a one-tick period is a spin
 *     that costs more than the op it paces.
 *
 *   The threaded half runs in LAPTOP MODE: malloc'd memory, pin_freq = 0, two
 *   ordinary cpus. It exercises the barrier and the cursor bookkeeping, not
 *   the cross-socket traffic -- that needs two sockets and lives in the
 *   probe's Phase 0 gates. No root, no NUMA node, no FPGA, no counter.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../src/experiments/osb_upi_bwlat/ou_press.h"
#include "platform/plat_timer.h"

static int fails;

#define CHECK(cond, ...) do {                                              \
    if (!(cond)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__);     \
                   printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

/* ------------------------------------------------------------------ FSM -- */
static void test_fsm(void)
{
    /* the legal path */
    CHECK(ou_press_fsm_ok(OU_PS_PARKED,  OU_PS_REARM),   "PARKED->REARM");
    CHECK(ou_press_fsm_ok(OU_PS_REARM,   OU_PS_READY),   "REARM->READY");
    CHECK(ou_press_fsm_ok(OU_PS_READY,   OU_PS_WARMUP),  "READY->WARMUP");
    CHECK(ou_press_fsm_ok(OU_PS_WARMUP,  OU_PS_READY),   "WARMUP->READY");
    CHECK(ou_press_fsm_ok(OU_PS_READY,   OU_PS_COUNTED), "READY->COUNTED");
    CHECK(ou_press_fsm_ok(OU_PS_COUNTED, OU_PS_DONE),    "COUNTED->DONE");
    CHECK(ou_press_fsm_ok(OU_PS_DONE,    OU_PS_PARKED),  "DONE->PARKED");
    CHECK(ou_press_fsm_ok(OU_PS_READY,   OU_PS_REARM),   "READY->REARM");

    /* THE ONE THAT MATTERS: no rearm from inside a counted slice. */
    CHECK(!ou_press_fsm_ok(OU_PS_COUNTED, OU_PS_REARM),
          "COUNTED->REARM must be refused (it rearms with the shutter open)");
    CHECK(!ou_press_fsm_ok(OU_PS_COUNTED, OU_PS_COUNTED), "no re-entry");
    CHECK(!ou_press_fsm_ok(OU_PS_PARKED,  OU_PS_COUNTED),
          "counting without a rearm would consume a stale, already-read pool");
    CHECK(!ou_press_fsm_ok(OU_PS_REARM,   OU_PS_COUNTED), "REARM->COUNTED");
    CHECK(!ou_press_fsm_ok(OU_PS_WARMUP,  OU_PS_COUNTED),
          "the warm-up must return to READY first");
    CHECK(!ou_press_fsm_ok(OU_PS_DONE,    OU_PS_COUNTED), "DONE->COUNTED");
    CHECK(!ou_press_fsm_ok(-1, OU_PS_REARM), "out of range from");
    CHECK(!ou_press_fsm_ok(OU_PS_PARKED, OU_PS_N), "out of range to");

    for (int s = 0; s < OU_PS_N; s++)
        CHECK(strcmp(ou_press_state_name((ou_press_state_t)s), "?") != 0,
              "state %d has no name", s);
}

/* ---------------------------------------------------------------- shard -- */
static void test_shard(void)
{
    CHECK(ou_press_shard_of(0, 4) == 0 && ou_press_shard_of(5, 4) == 1,
          "round robin");
    CHECK(ou_press_shard_of(0, 0) == -1, "ncores 0 refused");
    CHECK(ou_press_shard_of(0, -1) == -1, "negative ncores refused");

    /* Every line belongs to EXACTLY ONE core, and the shards are balanced to
     * within one line. The owner both flushes and reads it, so a line claimed
     * twice would be read twice -- the second read a cache hit. */
    for (int nc = 1; nc <= 8; nc++) {
        int count[8]; memset(count, 0, sizeof count);
        int owned[4096]; memset(owned, 0, sizeof owned);
        for (size_t k = 0; k < 4096; k++) {
            int s = ou_press_shard_of(k, nc);
            CHECK(s >= 0 && s < nc, "shard %d out of range", s);
            CHECK(owned[k] == 0, "line %zu claimed twice", k);
            owned[k] = 1;
            count[s]++;
        }
        int lo = count[0], hi = count[0];
        for (int i = 1; i < nc; i++) {
            if (count[i] < lo) lo = count[i];
            if (count[i] > hi) hi = count[i];
        }
        CHECK(hi - lo <= 1, "nc=%d shards unbalanced (%d..%d)", nc, lo, hi);
    }
}

/* ----------------------------------------------------------------- perm -- */
static void test_perm(void)
{
    /* FULL CYCLE for a range of sizes, including primes, powers of two and
     * the awkward small ones. A repeated index breaks the one-shot property
     * silently. */
    static const size_t sizes[] = { 1, 2, 3, 4, 7, 16, 17, 64, 100, 1023,
                                    1024, 4096 };
    static char seen[4096];
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        size_t n = sizes[si];
        for (uint64_t seed = 1; seed <= 5; seed++) {
            memset(seen, 0, n);
            for (size_t i = 0; i < n; i++) {
                size_t v = ou_press_perm_at(i, n, seed * 0x9E3779B97F4A7C15ull);
                CHECK(v < n, "n=%zu perm out of range %zu", n, v);
                if (v < n) {
                    CHECK(seen[v] == 0,
                          "n=%zu seed=%llu index %zu visited twice -- the "
                          "pool is no longer one-shot", n, (unsigned long long)seed, v);
                    seen[v] = 1;
                }
            }
        }
    }
    CHECK(ou_press_perm_at(0, 0, 1) == 0, "n=0 is safe");

    /* SCATTERED: a prefix must not be the identity, or the walk is
     * sequential and the DRAM row buffer / prefetcher sees a stream. */
    int identical = 0;
    for (size_t i = 0; i < 64; i++)
        if (ou_press_perm_at(i, 4096, 0xABCDEF01u) == i) identical++;
    CHECK(identical < 8, "%d of the first 64 steps were the identity", identical);
}

/* --------------------------------------------------------------- pacing -- */
static void test_pacing(void)
{
    double tpn = 2.0;                   /* 2 ticks per ns = a 2 GHz TSC */

    /* unpaced: NO delay branch. */
    CHECK(ou_press_period_ticks(-1.0, 1e8, 8, tpn) == 0, "unpaced -> 0");
    /* parked / degenerate inputs are also 0 (the caller does not run them). */
    CHECK(ou_press_period_ticks(0.0, 1e8, 8, tpn) == 0, "frac 0 -> 0");
    CHECK(ou_press_period_ticks(0.5, 0.0, 8, tpn) == 0, "no ceiling -> 0");
    CHECK(ou_press_period_ticks(0.5, 1e8, 0, tpn) == 0, "no readers -> 0");
    CHECK(ou_press_period_ticks(0.5, 1e8, 8, 0.0) == 0, "no tsc rate -> 0");

    /* 50 % of 1e8 ops/s over 8 cores = 6.25e6 ops/s/core = 160 ns = 320 ticks */
    uint64_t t = ou_press_period_ticks(0.5, 1e8, 8, tpn);
    CHECK(t == 320, "period %llu ticks, want 320", (unsigned long long)t);

    /* Halving the rung doubles the period; that monotonicity is what makes
     * the ladder a ladder. */
    uint64_t t2 = ou_press_period_ticks(0.25, 1e8, 8, tpn);
    CHECK(t2 == 640, "period %llu, want 640", (unsigned long long)t2);
    CHECK(ou_press_period_ticks(0.9, 1e8, 8, tpn) <
          ou_press_period_ticks(0.1, 1e8, 8, tpn), "monotone in frac");

    /* A TARGET FASTER THAN ONE OP PER TICK MUST BE 0, not 1: a one-tick
     * period is a spin loop that costs more than the load it paces, so the
     * "paced" rung would be SLOWER than unpaced. */
    CHECK(ou_press_period_ticks(1.0, 1e12, 1, tpn) == 0,
          "a sub-tick period must degrade to unpaced, not to 1");
}

/* ------------------------------------------------------------ the actor -- */
/* Laptop mode: malloc'd lines, two cpus, no frequency pin. This exercises the
 * barrier, the cursor bookkeeping and the exhaustion flag -- not coherence. */
static void test_actor(void)
{
    enum { NLINE = 4096 };
    static char arena[NLINE * 64] __attribute__((aligned(64)));
    static void *lines[NLINE];
    for (int i = 0; i < NLINE; i++) lines[i] = arena + (size_t)i * 64;

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 4) { printf("  (actor test skipped: %ld cpus)\n", ncpu); return; }

    ou_press_cfg_t c;
    memset(&c, 0, sizeof c);
    c.seed = 20260828;
    c.pin_freq = 0;
    /* READERS ONLY. There is no holder role at all in the cold-read actor:
     * a config that names one no longer compiles, which is the point. */
    c.g[OU_PG_FWD].enabled = 1;
    c.g[OU_PG_FWD].nreader = 2;
    c.g[OU_PG_FWD].reader_cpu[0] = 1; c.g[OU_PG_FWD].reader_cpu[1] = 2;
    c.g[OU_PG_FWD].lines = lines;
    c.g[OU_PG_FWD].n     = NLINE;

    ou_press_t *p = ou_press_open(&c);
    CHECK(p != NULL, "ou_press_open with readers and no holder");
    if (!p) return;
    CHECK(ou_press_armed(p) == 1, "armed");
    CHECK(ou_press_state(p) == OU_PS_PARKED, "opens PARKED");

    CHECK(ou_press_rearm(p, 16) == 0, "rearm");
    CHECK(ou_press_state(p) == OU_PS_READY, "READY after rearm");

    ou_press_res_t r;
    int    run[OU_PG_N]   = { 1, 0 };            /* fwd only */
    double frac[OU_PG_N]  = { -1.0, -1.0 };      /* unpaced */
    double ceil[OU_PG_N]  = { 0.0, 0.0 };
    CHECK(ou_press_start(p, run, frac, ceil, 2000000ull) == 0, "start");
    CHECK(ou_press_state(p) == OU_PS_COUNTED, "COUNTED while running");
    CHECK(ou_press_wait(p, &r) == 0, "wait");
    CHECK(ou_press_state(p) == OU_PS_PARKED, "PARKED after wait");

    /* THE REARM MUST INVALIDATE THE WHOLE POOL. A line no reader flushed is
     * still resident somewhere, so reading it in the counted slice is a cache
     * hit that produces no link traffic -- "cold" would be a claim, not a
     * fact. */
    CHECK(r.flushed_lines[OU_PG_FWD] == NLINE,
          "the rearm flushed %llu of %d lines -- an unflushed line is not cold",
          (unsigned long long)r.flushed_lines[OU_PG_FWD], NLINE);
    CHECK(r.completed[OU_PG_FWD] > 0, "no ops completed");
    /* The warm-up consumed 16 per reader BEFORE the counted slice, so the
     * counted cursor must start PAST them: the counted slice reads only the
     * untouched suffix. */
    CHECK(r.cursor_begin[OU_PG_FWD] == 32,
          "counted slice began at cursor %llu, want 32 (2 readers x 16) -- a "
          "warm-up line re-read in the counted slice is a local cache hit",
          (unsigned long long)r.cursor_begin[OU_PG_FWD]);
    CHECK(r.cursor_end[OU_PG_FWD] >= r.cursor_begin[OU_PG_FWD], "cursor moved");
    CHECK(r.span_ns > 0, "span");

    /* A ZERO warm-up must leave the counted cursor at 0, or the arithmetic
     * above is a coincidence rather than a rule. */
    CHECK(ou_press_rearm(p, 0) == 0, "rearm, no warm-up");
    CHECK(ou_press_start(p, run, frac, ceil, 1000000ull) == 0, "start 0-warm");
    CHECK(ou_press_wait(p, &r) == 0, "wait 0-warm");
    CHECK(r.cursor_begin[OU_PG_FWD] == 0,
          "no warm-up, but the counted cursor began at %llu",
          (unsigned long long)r.cursor_begin[OU_PG_FWD]);
    CHECK(r.flushed_lines[OU_PG_FWD] == NLINE, "second rearm flushed the pool");

    /* THE RUN MASK, and the bug it exists for. A group that is NOT selected
     * must complete ZERO ops. Spelling "parked" as frac == 0 instead would
     * compute a pacing period of 0, which the reader loop reads as UNPACED
     * -- so the parked direction would run flat out. That is exactly what the
     * first hardware smoke did (2026-08-28): a `fwd` cell drove `rev` just as
     * hard, and both direction columns read the same number. */
    CHECK(ou_press_rearm(p, 0) == 0, "rearm for the run-mask check");
    {
        int    off[OU_PG_N]  = { 0, 0 };
        double zero[OU_PG_N] = { 0.0, 0.0 };     /* NOT unpaced: 0, not -1 */
        CHECK(ou_press_start(p, off, zero, ceil, 2000000ull) == 0, "start off");
        CHECK(ou_press_wait(p, &r) == 0, "wait off");
        CHECK(r.completed[OU_PG_FWD] == 0,
              "a DESELECTED group completed %llu ops -- frac 0 was read as "
              "unpaced", (unsigned long long)r.completed[OU_PG_FWD]);
    }

    /* A short pool MUST report exhaustion rather than tapering silently. */
    CHECK(ou_press_rearm(p, 0) == 0, "rearm 2");
    CHECK(ou_press_start(p, run, frac, ceil, 3000000000ull) == 0, "start 2");
    CHECK(ou_press_wait(p, &r) == 0, "wait 2");
    CHECK(r.exhausted[OU_PG_FWD] > 0,
          "a 4096-line pool walked for 3 s must set exhausted");

    ou_press_close(p);

    /* BIDIR: both groups armed, both selected, both must complete ops -- and
     * a DESELECTED direction of a two-group actor must still complete none. */
    memset(&c, 0, sizeof c);
    c.seed = 20260828; c.pin_freq = 0;
    for (int g = 0; g < OU_PG_N; g++) {
        c.g[g].enabled = 1;
        c.g[g].nreader = 2;
        c.g[g].reader_cpu[0] = 1; c.g[g].reader_cpu[1] = 2;
        c.g[g].lines = lines;
        c.g[g].n     = NLINE;
    }
    p = ou_press_open(&c);
    CHECK(p != NULL, "bidir open");
    if (p) {
        int both[OU_PG_N] = { 1, 1 };
        CHECK(ou_press_rearm(p, 8) == 0, "bidir rearm");
        CHECK(ou_press_start(p, both, frac, ceil, 2000000ull) == 0, "bidir start");
        CHECK(ou_press_wait(p, &r) == 0, "bidir wait");
        CHECK(r.completed[OU_PG_FWD] > 0 && r.completed[OU_PG_REV] > 0,
              "bidir: fwd %llu rev %llu ops -- both halves must run inside the "
              "SAME counted slice", (unsigned long long)r.completed[OU_PG_FWD],
              (unsigned long long)r.completed[OU_PG_REV]);
        CHECK(r.flushed_lines[OU_PG_FWD] == NLINE &&
              r.flushed_lines[OU_PG_REV] == NLINE, "bidir flushed both pools");

        int fwd_only[OU_PG_N] = { 1, 0 };
        CHECK(ou_press_rearm(p, 0) == 0, "bidir rearm 2");
        CHECK(ou_press_start(p, fwd_only, frac, ceil, 2000000ull) == 0, "start");
        CHECK(ou_press_wait(p, &r) == 0, "wait");
        CHECK(r.completed[OU_PG_REV] == 0,
              "the deselected direction of a bidir actor completed %llu ops",
              (unsigned long long)r.completed[OU_PG_REV]);
        ou_press_close(p);
    }

    /* A FULLY PARKED actor is legal and does nothing -- that is the `off`
     * arm and every `parked` rung. */
    memset(&c, 0, sizeof c);
    p = ou_press_open(&c);
    CHECK(p != NULL, "parked open");
    if (p) {
        CHECK(ou_press_armed(p) == 0, "not armed");
        CHECK(ou_press_rearm(p, 8) == 0, "parked rearm");
        CHECK(ou_press_start(p, run, frac, ceil, 1000000ull) == 0, "parked start");
        CHECK(ou_press_wait(p, &r) == 0, "parked wait");
        CHECK(r.completed[OU_PG_FWD] == 0 && r.completed[OU_PG_REV] == 0,
              "a parked actor completed ops");
        ou_press_close(p);
    }

    /* refusals */
    memset(&c, 0, sizeof c);
    c.g[OU_PG_FWD].enabled = 1; c.g[OU_PG_FWD].nreader = 1;
    c.g[OU_PG_FWD].lines = NULL; c.g[OU_PG_FWD].n = 4;
    CHECK(ou_press_open(&c) == NULL, "a NULL pool must be refused");
    c.g[OU_PG_FWD].lines = lines; c.g[OU_PG_FWD].n = 0;
    CHECK(ou_press_open(&c) == NULL, "an empty pool must be refused");
    /* AN ENABLED GROUP WITH NO READER does nothing but reports "armed", so a
     * cell would run its whole five-window bracket at zero pressure and the
     * only witness would be a flat x axis. Refuse it at open. */
    c.g[OU_PG_FWD].n = 4; c.g[OU_PG_FWD].nreader = 0;
    CHECK(ou_press_open(&c) == NULL,
          "an enabled group with nreader == 0 must be refused");
    c.g[OU_PG_FWD].nreader = OU_PRESS_MAX_CORES + 1;
    CHECK(ou_press_open(&c) == NULL, "nreader above the cap must be refused");
    CHECK(ou_press_open(NULL) == NULL, "NULL cfg refused");
}

int main(void)
{
    host_timer_calibrate();
    test_fsm();
    test_shard();
    test_perm();
    test_pacing();
    test_actor();
    if (fails) { printf("ou_press_test: %d FAILED\n", fails); return 1; }
    printf("ou_press_test: ok\n");
    return 0;
}
