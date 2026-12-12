/**
 * File: tests/unit/rswb_pool_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The worker pool's START BARRIER, stressed with real threads.
 *
 *   NO ROOT, NO PMU, NO HUGEPAGES. The pool is built with pin_freq = 0 and
 *   prefetch_off = 0 (both need root) over a plain malloc'd buffer, so this
 *   runs in `make check` on any laptop. What it exercises is the concurrency
 *   protocol, which is exactly the part that was wrong twice.
 *
 *   WHAT IT PINS, and why each check is the one that matters:
 *
 *   1. NOBODY RUNS BEFORE THE RELEASE. Between rswb_worker_arrive() and
 *      rswb_worker_release() every worker must be at the line with a ZERO
 *      operation count. The single-phase version waited for `running == n`,
 *      but a worker incremented that and then began issuing immediately -- so
 *      operations landed in `completed_ops` and inside an already-open PMON
 *      shutter while sitting outside the [t0, t1) the achieved rate divides
 *      by. That skew is small when the scheduler is kind and unbounded when
 *      it is not.
 *
 *   2. EVERY WORKER PARTICIPATES IN EVERY WINDOW. The original handshake was
 *      a level flag: a worker incremented `parked` before observing go == 0,
 *      so end() could return, the controller could re-arm and set go = 1
 *      again, and that worker -- which never sampled the 0 -- sat out the
 *      WHOLE next window. Each cell runs three windows back to back, so it
 *      fired constantly: `achieved_mops` (a sum) stayed plausible while a
 *      quarter of the working set was barely swept.
 *
 *   3. NO LEAK ACROSS WINDOWS. After end(), a re-arm must start from zero:
 *      no operation from window k may be counted in window k+1.
 *
 *   The stress loop runs many short windows back to back, because that is the
 *   shape that produced the bug -- a single long window hides it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/plat_timer.h"

#include "../../src/experiments/rsf_ws_bwlat/rswb_worker.h"

static int fails;
#define CHECK(c, ...) do {                                                     \
        if (!(c)) { fails++; printf("  FAIL "); printf(__VA_ARGS__);            \
                    printf("  (%s:%d)\n", __FILE__, __LINE__); }               \
    } while (0)

#define NW      4
#define LINES   4096
#define WINDOWS 40

int main(void)
{
    /* busy_ns / wait_ns come back through host_tsc_to_ns(), which returns 0
     * until the TSC is calibrated -- so without this the credit checks below
     * would read every duration as zero and pass for the wrong reason. */
    host_timer_calibrate();

    /* A plain buffer: this test is about the protocol, not the memory. */
    void *buf = aligned_alloc(4096, (size_t)LINES * RSWB_LINE);
    if (!buf) { printf("rswb_pool_test: alloc failed\n"); return 1; }
    memset(buf, 0, (size_t)LINES * RSWB_LINE);

    int cpus[NW];
    for (int i = 0; i < NW; i++) cpus[i] = i;   /* bare pin, no ramp */

    rswb_worker_cfg_t cfg = {
        .nworker = NW, .cpus = cpus, .sample_worker = 0, .batch = 8,
        .sample_period_ops = 256, .sample_cap = 4096,
        .pin_freq = 0, .prefetch_off = 0,
    };
    rswb_worker_t *p = NULL;
    if (rswb_worker_start(&p, &cfg) != 0) {
        printf("rswb_pool_test: pool did not start (cpu 0-%d unavailable?)\n",
               NW - 1);
        free(buf);
        return 0;             /* not a protocol failure; skip rather than fail */
    }

    rswb_shard_t sh[NW];
    CHECK(rswb_shard_split(LINES, NW, sh, NW) == NW, "shard split");

    rswb_slice_t sl[NW];
    for (int i = 0; i < NW; i++) {
        memset(&sl[i], 0, sizeof sl[i]);
        sl[i].buf_base    = buf;
        sl[i].buf_lines   = LINES;
        sl[i].active_base = 0;
        sl[i].sh          = sh[i];
        sl[i].perm_a      = rswb_perm_a(sh[i].n, 1234u + (unsigned)i);
        sl[i].perm_b      = rswb_perm_b(sh[i].n, 1234u + (unsigned)i);
        sl[i].epoch_seed  = 99u + (unsigned)i;
    }

    int dirty_line = 0, missing = 0, leaked = 0, arrive_fail = 0;

    for (int w = 0; w < WINDOWS; w++) {
        const rswb_op_t op = (w & 1) ? RSWB_OP_WRITE : RSWB_OP_READ;
        if (rswb_worker_arm(p, sl, RSWB_WK_RUN, op, -1.0) != 0) {
            CHECK(0, "arm failed on window %d", w);
            break;
        }

        /* --- PHASE 1: everyone at the line, nobody has done anything ---- */
        if (rswb_worker_arrive(p) != 0) { arrive_fail++; break; }
        if (!rswb_worker_at_line_clean(p)) dirty_line++;

        /* --- PHASE 2: release, run briefly, stop ------------------------ */
        rswb_worker_release(p);
        for (volatile long spin = 0; spin < 200000; spin++) { }
        if (rswb_worker_end(p) != 0) { CHECK(0, "end timed out, window %d", w); break; }

        /* --- every worker must have participated ------------------------ */
        for (int i = 0; i < NW; i++) {
            rswb_wstat_t st;
            if (rswb_worker_stat(p, i, &st) != 0) continue;
            if (st.ops == 0) missing++;
        }
    }

    CHECK(arrive_fail == 0, "the pool reached the line in every window");
    CHECK(dirty_line == 0,
          "%d window(s) had a worker with non-zero ops AT THE LINE -- the "
          "barrier let someone start early", dirty_line);
    CHECK(missing == 0,
          "%d worker-window(s) did nothing at all -- the lost wakeup is back",
          missing);

    /* --- a re-arm must clear the counters, or window k leaks into k+1 --- */
    CHECK(rswb_worker_arm(p, sl, RSWB_WK_RUN, RSWB_OP_READ, -1.0) == 0, "re-arm");
    CHECK(rswb_worker_arrive(p) == 0, "arrive after re-arm");
    for (int i = 0; i < NW; i++) {
        rswb_wstat_t st;
        rswb_worker_stat(p, i, &st);
        if (st.ops != 0) leaked++;
    }
    CHECK(leaked == 0, "%d worker(s) carried operations across the re-arm",
          leaked);
    rswb_worker_release(p);
    rswb_worker_end(p);

    /* --- the refusals the contract promises ----------------------------- */
    CHECK(rswb_worker_arm(p, sl, RSWB_WK_RUN, RSWB_OP_READ, 0.0) != 0,
          "a zero rate in RUN mode is refused -- 'no traffic' is BALLAST, and "
          "a silently-zero rate would look like a measured floor");
    CHECK(rswb_worker_arm(p, NULL, RSWB_WK_RUN, RSWB_OP_READ, -1.0) != 0,
          "RUN mode without slices is refused");
    CHECK(rswb_worker_arm(p, NULL, RSWB_WK_BALLAST, RSWB_OP_READ, -1.0) == 0,
          "BALLAST needs no slices");

    /* ---- ds rev 2 §4.4: the epoch-lead credit, with real threads --------
     *
     * THE CREDIT INTRODUCES A NEW WAY TO HANG, and it is the same shape as
     * the lost wakeup this file already exists for: a worker parked waiting
     * for a credit that never arrives. The three things that must hold are
     * (a) nobody exceeds the frozen lead, (b) `go` dropping releases a
     * waiting worker, and (c) the wait is accounted OUT of busy_ns so the
     * per-worker rate still means service rate.
     *
     * Worker 0 is given a shard a quarter the size of the others', so it
     * completes epochs ~4x faster and WILL hit its credit. Without the credit
     * that is exactly the pool split; with it, worker 0 must stall. */
    {
        const int GROUP = 2, LEAD = 1;
        rswb_shard_t ush[NW];
        rswb_slice_t usl[NW];
        const long small = LINES / (4 * NW);
        long at = 0;
        for (int i = 0; i < NW; i++) {
            ush[i].first = at;
            ush[i].n     = (i == 0) ? small
                                    : (LINES - small) / (NW - 1);
            at += ush[i].n;
            memset(&usl[i], 0, sizeof usl[i]);
            usl[i].buf_base    = buf;
            usl[i].buf_lines   = LINES;
            usl[i].active_base = 0;
            usl[i].sh          = ush[i];
            usl[i].shard_id    = i;
            usl[i].perm_a      = rswb_perm_a(ush[i].n, 77u + (unsigned)i);
            usl[i].perm_b      = rswb_perm_b(ush[i].n, 77u + (unsigned)i);
            usl[i].epoch_seed  = 5u + (unsigned)i;
        }

        rswb_worker_set_credit(p, GROUP, LEAD);
        CHECK(rswb_worker_arm(p, usl, RSWB_WK_RUN, RSWB_OP_READ, -1.0) == 0,
              "arm with the credit on");
        CHECK(rswb_worker_arrive(p) == 0, "arrive with the credit on");
        rswb_worker_release(p);
        for (volatile long spin = 0; spin < 4000000; spin++) { }
        CHECK(rswb_worker_end(p) == 0,
              "END RELEASED A WORKER WAITING ON CREDIT -- a worker parked on a "
              "credit that never arrives is the lost wakeup all over again");

        int over = 0, waited = 0, bad_busy = 0;
        int minep = -1, maxep = 0;
        for (int i = 0; i < NW; i++) {
            rswb_wstat_t st;
            if (rswb_worker_stat(p, i, &st) != 0) continue;
            if (st.lead_worst > LEAD) over++;
            if (st.wait_ns > 0) waited++;
            /* busy excludes the ballast, so it can never exceed the span. */
            if (st.wait_ns > 0 && st.busy_ns == 0) bad_busy++;
            if (minep < 0 || st.epochs < minep) minep = st.epochs;
            if (st.epochs > maxep) maxep = st.epochs;
            CHECK(st.shard_id == i, "worker %d reports shard %d", i, st.shard_id);
            CHECK(st.shard_lines == ush[i].n, "worker %d reports its shard's "
                  "line count", i);
        }
        CHECK(over == 0, "%d worker(s) exceeded the frozen lead of %d groups",
              over, LEAD);
        CHECK(waited > 0, "the fast worker actually stalled on its credit -- "
              "if nothing waited, this test proved nothing");
        CHECK(bad_busy == 0, "a worker that waited still has busy time");
        /* THE POINT OF THE WHOLE MODE: the epoch counts stay together. The
         * credit allows LEAD groups of GROUP epochs, plus the group in
         * progress. Without it worker 0 would be ~4x ahead. */
        CHECK(maxep - minep <= (LEAD + 1) * GROUP,
              "epoch spread %d exceeds the credit's (%d+1)*%d",
              maxep - minep, LEAD, GROUP);

        rswb_worker_set_credit(p, 0, 0);
        CHECK(rswb_worker_arm(p, usl, RSWB_WK_RUN, RSWB_OP_READ, -1.0) == 0,
              "credit off re-arms");
        CHECK(rswb_worker_arrive(p) == 0, "and still reaches the line");
        rswb_worker_release(p);
        for (volatile long spin = 0; spin < 2000000; spin++) { }
        CHECK(rswb_worker_end(p) == 0, "and still stops");
        {
            int mn = -1, mx = 0;
            for (int i = 0; i < NW; i++) {
                rswb_wstat_t st;
                if (rswb_worker_stat(p, i, &st) != 0) continue;
                if (mn < 0 || st.epochs < mn) mn = st.epochs;
                if (st.epochs > mx) mx = st.epochs;
                CHECK(st.wait_ns == 0, "worker %d waited with the credit off",
                      i);
            }
            /* The POSITIVE CONTROL for the block above: with the credit off
             * the same unequal shards DO run away from each other. If this
             * fails, the credit test was passing for some other reason. */
            CHECK(mx - mn > (LEAD + 1) * GROUP,
                  "with the credit off the pool spread %d groups -- it must "
                  "exceed the credited run's, or the credit proved nothing",
                  mx - mn);
        }
    }

    /* ---- sampling off is legal and produces no vector ------------------- */
    rswb_worker_set_sampling(p, 0);
    CHECK(rswb_worker_arm(p, sl, RSWB_WK_RUN, RSWB_OP_READ, -1.0) == 0,
          "arm with sampling off");
    CHECK(rswb_worker_arrive(p) == 0, "arrive with sampling off");
    rswb_worker_release(p);
    for (volatile long spin = 0; spin < 500000; spin++) { }
    CHECK(rswb_worker_end(p) == 0, "stop with sampling off");
    { long n = -1; (void)rswb_worker_samples(p, &n);
      CHECK(n == 0, "sampling off leaves an EMPTY sample vector, got %ld", n); }
    rswb_worker_set_sampling(p, 1);

    rswb_worker_quit(p);
    free(buf);
    printf(fails ? "rswb_pool_test: %d FAILURE(S)\n" : "rswb_pool_test: ok\n",
           fails);
    return fails ? 1 : 0;
}
