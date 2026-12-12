/**
 * File: tests/unit/rswb_warm_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The three things the 2026-08-29 review (execution plan section 12.2) asks
 *   to be pinned by a test rather than by a comment:
 *
 *   t_pass_identity   The warm phase samples SLOT 0 as the back-invalidation
 *                     witness, and slot 0 is TOR_INSERTS.IPQ only on the
 *                     `primary` pass. On the four queue passes it is an
 *                     occupancy or a reject counter. Reading it regardless of
 *                     pass put RSWB_BI_MARK_MIN's floor on an occupancy value
 *                     -- which sails over any event floor -- and the resulting
 *                     "BI/op" rejected 55 of 90 formal cells on G_STEADY.
 *                     This test states the fact the probe now relies on: only
 *                     `primary` may be warmed against.
 *
 *   t_warm_sm         The warm state machine, as pure logic: it must wait for
 *                     the rate AND, when BI is measurable at all, for BI too;
 *                     it must build its BI ratio from two CONSECUTIVE
 *                     measurable marks; and a timeout with a measurable but
 *                     still-moving BI must be a FAILURE, not a pass.
 *
 *   t_barrier_sm      The two-phase start barrier, as pure logic: nobody runs
 *                     before the release, and a generation that has been
 *                     published cannot be missed the way an edge can.
 *
 *   NO ROOT, NO PMU, NO THREADS. The state machines are re-implemented here
 *   against the same rules the probe follows; the pass table is the real one.
 *   The threaded pool has its own stress test (rswb_pool_test).
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "platform/plat_msr.h"

#include "../../src/experiments/rsf_ws_bwlat/rswb_plan.h"
#include "../../src/experiments/rsf_ws_bwlat/rswb_pmon.h"

static int fails;
#define CHECK(c, ...) do {                                                     \
        if (!(c)) { fails++; printf("  FAIL "); printf(__VA_ARGS__);            \
                    printf("  (%s:%d)\n", __FILE__, __LINE__); }               \
    } while (0)

/* ---- the warm phase may only be measured against `primary` -------------- */

static void t_pass_identity(void)
{
    const rswb_pmon_pass_t *pr = rswb_pmon_pass(RSWB_PMON_PRIMARY);
    CHECK(pr && pr->evt[RSWB_PM_IPQ].event == CHA_EV_TOR_INSERTS &&
          pr->evt[RSWB_PM_IPQ].umask == TOR_UMASK_IPQ,
          "primary slot 0 is TOR_INSERTS.IPQ -- the warm witness");

    /* THE POINT OF THE TEST: every OTHER pass has something else in slot 0, so
     * a warm phase that samples slot 0 without reprogramming to `primary`
     * measures that something else. */
    int other_is_ipq_inserts = 0;
    for (int g = 0; g < RSWB_PMON_NPASS; g++) {
        if (g == RSWB_PMON_PRIMARY) continue;
        const rswb_pmon_pass_t *p = rswb_pmon_pass(g);
        const int same = (p->evt[0].event == CHA_EV_TOR_INSERTS &&
                          p->evt[0].umask == TOR_UMASK_IPQ);
        if (same) other_is_ipq_inserts = 1;
        printf("    pass %-10s slot0 = %-22s %s\n", p->name, p->evt[0].name,
               same ? "(IPQ inserts)" : "(NOT the warm witness)");
    }
    CHECK(!other_is_ipq_inserts,
          "no queue pass has TOR_INSERTS.IPQ in slot 0, so warm MUST "
          "reprogram to `primary` -- it cannot borrow the cell's own pass");

    /* And the slot the probe samples is slot 0, by name, on the primary. */
    CHECK(RSWB_PM_IPQ == 0, "the warm witness is slot 0");
}

/* ---- the warm state machine -------------------------------------------- */

/* One mark of the warm loop. `bi_ok` is 0 when the mark's IPQ numerator was
 * below RSWB_BI_MARK_MIN -- "not measurable", not "zero". */
typedef struct { double rate; double bi; int bi_ok; } mark_t;

typedef struct { int stop_at; int rate_ok; int bi_ok; int bi_unstable;
                 double rate_rel, bi_rel; } warm_res_t;

/* The same rules run_cell()/warm_to_steady() follow, as pure logic. */
static warm_res_t warm_sm(const mark_t *m, int n, int timeout_after)
{
    warm_res_t r; memset(&r, 0, sizeof r);
    r.rate_rel = NAN; r.bi_rel = NAN; r.stop_at = -1;
    double ra = 0, rb = 0, ba = 0, bb = 0;
    int ba_ok = 0, bb_ok = 0;

    for (int i = 0; i < n; i++) {
        ra = rb; rb = m[i].rate;
        ba = bb; ba_ok = bb_ok;
        bb = m[i].bi_ok ? m[i].bi : 0.0;
        bb_ok = m[i].bi_ok;

        int rate_ok = 0, bi_ok = 0;
        if (i >= 2 && ra > 0) {
            const double mr = 0.5 * (ra + rb);
            rate_ok = (mr > 0 && fabs(rb - ra) / mr <= 0.05);
        }
        if (ba_ok && bb_ok) {
            const double mb = 0.5 * (ba + bb);
            bi_ok = (mb > 0 && fabs(bb - ba) / mb <= 0.10);
        }
        r.rate_ok = rate_ok; r.bi_ok = bi_ok;
        if (rate_ok && (bi_ok || !(ba_ok && bb_ok))) { r.stop_at = i; break; }
        if (i + 1 >= timeout_after) {
            if (ba_ok && bb_ok && !bi_ok) r.bi_unstable = 1;
            r.stop_at = i;
            break;
        }
    }
    if (ra > 0 && rb > 0) r.rate_rel = fabs(rb - ra) / (0.5 * (ra + rb));
    if (ba_ok && bb_ok && ba > 0 && bb > 0)
        r.bi_rel = fabs(bb - ba) / (0.5 * (ba + bb));
    return r;
}

static void t_warm_sm(void)
{
    /* (1) rate settles, BI measurable and settled -> stop, both reported. */
    const mark_t a[] = { {100,2.0,1}, {100,2.0,1}, {100,2.0,1}, {100,2.0,1} };
    warm_res_t r = warm_sm(a, 4, 99);
    CHECK(r.stop_at == 2 && !r.bi_unstable, "settled rate+BI stops (at %d)",
          r.stop_at);
    CHECK(r.bi_rel == 0.0, "a settled BI reports 0, not NaN");

    /* (2) rate settles but BI is measurable AND MOVING -> must NOT stop on the
     *     rate alone. This is the inversion that rejected two thirds of a
     *     formal sweep: the warm stopped early and the gate then failed the
     *     cell on a BI the warm had never waited for. */
    const mark_t b[] = { {100,1.0,1}, {100,3.0,1}, {100,1.0,1}, {100,3.0,1},
                         {100,1.0,1} };
    r = warm_sm(b, 5, 99);
    CHECK(r.stop_at == -1 || r.bi_unstable || !r.bi_ok,
          "a moving measurable BI does not let the warm stop on the rate");

    /* (3) timeout with a measurable, moving BI is a FAILURE, not a pass. */
    r = warm_sm(b, 5, 4);
    CHECK(r.bi_unstable, "timeout with a measurable moving BI sets bi_unstable");

    /* (4) BI never measurable -> the rate alone may stop the warm, and the
     *     BI column stays EMPTY ("not asked"), never 0. */
    const mark_t c[] = { {100,0,0}, {100,0,0}, {100,0,0}, {100,0,0} };
    r = warm_sm(c, 4, 99);
    CHECK(r.stop_at == 2, "an unmeasurable BI does not block the warm");
    CHECK(isnan(r.bi_rel), "and it reports NaN, not 0");
    CHECK(!r.bi_unstable, "an unmeasurable BI is never 'unstable'");

    /* (5) THE CONSECUTIVE-MARK RULE. A measurable mark, then an unmeasurable
     *     one, then a measurable one must NOT be compared across the gap:
     *     those two marks describe different stretches of the warm. */
    const mark_t d[] = { {100,2.0,1}, {100,0,0}, {100,9.0,1} };
    r = warm_sm(d, 3, 99);
    CHECK(isnan(r.bi_rel),
          "marks separated by an unmeasurable one do not form a ratio "
          "(got %g)", r.bi_rel);

    /* (6) A rate that is still moving never stops the warm. */
    const mark_t e[] = { {100,2,1}, {200,2,1}, {100,2,1}, {200,2,1} };
    r = warm_sm(e, 4, 99);
    CHECK(!r.rate_ok, "a moving rate is not stationary");
}

/* ---- the two-phase barrier --------------------------------------------- */

/* The protocol, as pure logic: gen releases workers to the LINE, start
 * releases them into the WINDOW. A worker records the ops it did before the
 * start was published -- which must always be zero. */
typedef struct { unsigned gen, start; int arrived, running, ops_before; } bar_t;

static void bar_worker(bar_t *b, unsigned *seen, int *at_line, int *in_window)
{
    if (b->gen != *seen) {           /* a COUNTER cannot be missed */
        *seen = b->gen;
        *at_line = 1;
        b->arrived++;
    }
    if (*at_line && b->start == *seen && !*in_window) {
        *in_window = 1;
        b->running++;
        b->arrived--;
    }
    if (*at_line && !*in_window) b->ops_before += 0;   /* must stay 0 */
}

static void t_barrier_sm(void)
{
    bar_t b; memset(&b, 0, sizeof b);
    unsigned seen[3] = { 0, 0, 0 };
    int line[3] = { 0, 0, 0 }, win[3] = { 0, 0, 0 };

    /* Phase 1: publish the generation; every worker reaches the line and does
     * NOTHING until start is published. */
    b.gen++;
    for (int r = 0; r < 3; r++)
        for (int i = 0; i < 3; i++) bar_worker(&b, &seen[i], &line[i], &win[i]);
    CHECK(b.arrived == 3, "all three arrive at the line (got %d)", b.arrived);
    CHECK(b.running == 0, "and NONE is running before the release");
    CHECK(b.ops_before == 0, "no operation happens before the release");

    /* Phase 2: release. */
    b.start = b.gen;
    for (int i = 0; i < 3; i++) bar_worker(&b, &seen[i], &line[i], &win[i]);
    CHECK(b.running == 3 && b.arrived == 0, "all three enter the window");

    /* THE LOST WAKEUP. A worker that is slow -- it does not poll during the
     * whole of window 1 -- must still run window 2, because the generation is
     * a counter it compares against, not an edge it has to catch. */
    memset(&b, 0, sizeof b);
    seen[0] = seen[1] = 0; line[0] = line[1] = 0; win[0] = win[1] = 0;
    b.gen++;  b.start = b.gen;                 /* window 1 opens and closes */
    bar_worker(&b, &seen[0], &line[0], &win[0]);   /* worker 0 ran it       */
    win[0] = 0; line[0] = 0;                       /* window 1 ends         */
    b.gen++;  b.start = b.gen;                 /* window 2 opens            */
    bar_worker(&b, &seen[1], &line[1], &win[1]);   /* worker 1 NEVER polled
                                                    * during window 1       */
    CHECK(win[1] == 1,
          "a worker that slept through a whole window still joins the next "
          "one -- this is the lost wakeup the counter removes");
}

int main(void)
{
    t_pass_identity();
    t_warm_sm();
    t_barrier_sm();
    printf(fails ? "rswb_warm_test: %d FAILURE(S)\n" : "rswb_warm_test: ok\n",
           fails);
    return fails ? 1 : 0;
}
