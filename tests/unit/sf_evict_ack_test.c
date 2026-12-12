/**
 * File: tests/unit/sf_evict_ack_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of sf_evict_ack v2: the oracle classifier, d_ack, and the
 *   gate encoding. No root, no FPGA, no counters -- `make check` runs it.
 *
 *   WHAT THIS PINS
 *     (1) sfa_classify over ALL NINE (fill, insert) combinations up to 2,
 *         including the ones that must come back BAD. The classifier is what
 *         decides whether a trial's timed load is the one that evicted X, so
 *         every combination is enumerated rather than sampled.
 *     (2) That a second snoop after a fill snoop is BAD and not "fill". Once
 *         X has been invalidated it cannot be invalidated again, so a trial
 *         that sees two is not a trial with a noisy count -- it is a trial
 *         watching something that is not ours.
 *     (3) d_ack's sign: the evicting group MINUS the control, so H1 is
 *         positive and H0 is zero.
 *     (4) The gate bit encoding, and that a set bit means PASSED (a gate that
 *         was never evaluated must not be indistinguishable from one that
 *         passed).
 *
 *   The address-map half of the spec's test list (cha_sieve_enumerate against
 *   a fixture map) lives in tests/unit/cha_sieve_test.c, next to the other
 *   enumerator tests.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/sf_evict_ack/sfa_reduce.h"

static void test_classify_all_nine(void)
{
    /* fill x insert over {0,1,2}. Legal: (0,0) none, (0,1) insert,
     * (>=1, 0) fill. Everything else is BAD. */
    assert(sfa_classify(0, 0) == SFA_EV_NONE);
    assert(sfa_classify(0, 1) == SFA_EV_INSERT);
    assert(sfa_classify(0, 2) == SFA_EV_BAD);
    assert(sfa_classify(1, 0) == SFA_EV_FILL);
    assert(sfa_classify(1, 1) == SFA_EV_BAD);
    assert(sfa_classify(1, 2) == SFA_EV_BAD);
    assert(sfa_classify(2, 0) == SFA_EV_FILL);
    assert(sfa_classify(2, 1) == SFA_EV_BAD);
    assert(sfa_classify(2, 2) == SFA_EV_BAD);

    /* A large fill count is still just "the fill took it" -- the hardware
     * filter is on ONE line, so several beats are one event seen twice. */
    assert(sfa_classify(7, 0) == SFA_EV_FILL);

    /* Negative deltas mean the counter went backwards: not a reading. */
    assert(sfa_classify(-1, 0) == SFA_EV_BAD);
    assert(sfa_classify(0, -1) == SFA_EV_BAD);
}

static void test_names(void)
{
    assert(!strcmp(sfa_ev_name(SFA_EV_NA),     "n/a"));
    assert(!strcmp(sfa_ev_name(SFA_EV_NONE),   "none"));
    assert(!strcmp(sfa_ev_name(SFA_EV_FILL),   "fill"));
    assert(!strcmp(sfa_ev_name(SFA_EV_INSERT), "insert"));
    assert(!strcmp(sfa_ev_name(SFA_EV_BAD),    "bad"));
    /* the CSV must never carry an empty cell for an out-of-range value */
    assert(sfa_ev_name((sfa_ev_t)99)[0] != '\0');
}

static void test_d_ack_sign(void)
{
    /* H1: the evicting load carries a snoop round trip -> positive. */
    assert(fabs(sfa_d_ack(600.0, 120.0) - 480.0) < 1e-9);
    /* H0: indistinguishable from the control -> zero. */
    assert(fabs(sfa_d_ack(120.0, 120.0)) < 1e-9);
    /* And the difference is signed, not an absolute value: a control that is
     * SLOWER than the measurement is a real (and suspicious) reading, and it
     * must survive to the analyzer instead of being folded to +. */
    assert(sfa_d_ack(100.0, 130.0) < 0.0);
}

static void test_gate_flags(void)
{
    assert(sfa_gate_flags(0, 0, 0, 0, 0) == 0);
    assert(sfa_gate_flags(1, 0, 0, 0, 0) == SFA_A1);
    assert(sfa_gate_flags(0, 1, 0, 0, 0) == SFA_A2);
    assert(sfa_gate_flags(0, 0, 1, 0, 0) == SFA_A3);
    assert(sfa_gate_flags(0, 0, 0, 1, 0) == SFA_A6);
    assert(sfa_gate_flags(0, 0, 0, 0, 1) == SFA_A7);
    assert(sfa_gate_flags(1, 1, 1, 1, 1) == SFA_GATES_TRIAL);

    /* any nonzero counts as PASSED, so a caller may pass a count */
    assert(sfa_gate_flags(7, 0, -3, 0, 0) == (SFA_A1 | SFA_A3));

    /* the startup gates keep their own bits and do not collide with A* */
    assert(sfa_startup_flags(1, 1, 1) == (SFA_M1 | SFA_M2 | SFA_M3));
    assert((sfa_startup_flags(1, 1, 1) & SFA_GATES_TRIAL) == 0);
}

int main(void)
{
    test_classify_all_nine();
    test_names();
    test_d_ack_sign();
    test_gate_flags();
    printf("sf_evict_ack_test: OK\n");
    return 0;
}
