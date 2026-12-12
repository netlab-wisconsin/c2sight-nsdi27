/**
 * File: src/experiments/sf_evict_ack/sfa_reduce.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of sf_evict_ack v2 (design spec
 *   doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md §2.3, §5): what the oracle's
 *   two segment counts MEAN, what d_ack is, and how the gate verdicts pack.
 *
 *   Split out of the probe so it can be unit-tested with no root, no FPGA and
 *   no counters. The classifier is the part of this experiment most likely to
 *   be argued with -- it is what decides whether a trial's timed load is the
 *   one that evicted X -- so it is the part that must be testable.
 *
 *   v1's vocabulary (k, walk, base_clean, aggregate) is GONE. v2 has no walk:
 *   helper cores hold the fill, one probe core inserts once, and the CLST
 *   monitor says per trial and per segment whether X died during the fill,
 *   during the insert, or not at all.
 */
#ifndef SF_EVICT_ACK_SFA_REDUCE_H
#define SF_EVICT_ACK_SFA_REDUCE_H

/* Gate bits for the CSV's gate_flags. A SET BIT MEANS THE GATE PASSED, so a
 * clean trial reads SFA_GATES_TRIAL. M1..M3 are startup gates and are always
 * 0 in the CSV; they keep their bit numbers so the manifest and report use one
 * encoding (spec §5). A7 is v2's addition: it is not in the spec, and it is
 * here because a fill that did not stay resident is the exact failure mode
 * that produced v1's four null runs. */
enum {
    SFA_M1 = 1,    /* the address map localizes X                          */
    SFA_M2 = 2,    /* every pool line re-measured to cha_X                 */
    SFA_M3 = 4,    /* helpers x L2 cap covers the ladder                   */
    SFA_A1 = 8,    /* the timed load really missed                         */
    SFA_A2 = 16,   /* the oracle's (fill, insert) pair is a legal shape    */
    SFA_A3 = 32,   /* the machine was quiet at the last idle check         */
    SFA_A4 = 64,   /* a step exists (run-level, not per trial)             */
    SFA_A5 = 128,  /* the `none` control is flat across N (run-level)      */
    SFA_A6 = 256,  /* the trial is not an interrupt outlier                */
    SFA_A7 = 512,  /* the fill was STILL RESIDENT after the insert         */
    SFA_GATES_TRIAL = SFA_A1 | SFA_A2 | SFA_A3 | SFA_A6 | SFA_A7
};

/* What the oracle says killed X in this trial. */
typedef enum {
    SFA_EV_NA     = 0,  /* no per-trial oracle (the `none` row)            */
    SFA_EV_NONE   = 1,  /* X survived both segments                        */
    SFA_EV_FILL   = 2,  /* the helper fill took X before the timed load    */
    SFA_EV_INSERT = 3,  /* THE TIMED LOAD took X -- the measurement        */
    SFA_EV_BAD    = 4   /* an illegal (fill, insert) pair; A2 fails        */
} sfa_ev_t;

/**
 * sfa_classify - read the CLST H2D snoop deltas of the two segments.
 *
 * @clst_fill: H2D snoops on X between arming the holder and the timed load.
 * @clst_ins:  H2D snoops on X between the timed load and the end of the
 *             oracle's transport window.
 *
 * Spec §3.3 step 8. The legal shapes are (0,0) = none, (0,1) = insert and
 * (>=1, 0) = fill. Everything else is BAD, and BAD is reported rather than
 * bucketed: two snoops on one line in one trial means either the holder was
 * re-armed by something we did not do, or the hardware filter is catching a
 * neighbour, and both of those invalidate the trial rather than shading it.
 *
 * A fill snoop followed by an insert snoop is BAD for the same reason -- once
 * X has been invalidated it cannot be invalidated again, so the second snoop
 * is not ours.
 */
sfa_ev_t sfa_classify(long clst_fill, long clst_ins);

/* "fill" / "insert" / "none" / "n/a" / "bad" -- the CSV's evicted_by column. */
const char *sfa_ev_name(sfa_ev_t e);

/**
 * sfa_d_ack - the primary reading, in ns.
 *
 * @med_evicting: median lat_ins over the trials whose timed load evicted X.
 * @med_control:  median lat_ins over the control at the SAME fill N.
 *
 * Same pool, same helpers, same probe core, same N; the only difference is
 * whether X was in the set. So the difference is what the eviction cost the
 * inserter -- 0 for H0/H2, a snoop round trip for H1.
 */
double sfa_d_ack(double med_evicting, double med_control);

/* Pack the per-trial gate verdicts (nonzero = PASSED) into gate_flags. */
int sfa_gate_flags(int a1, int a2, int a3, int a6, int a7);

/* Pack the startup gate verdicts for the manifest. */
int sfa_startup_flags(int m1, int m2, int m3);

#endif /* SF_EVICT_ACK_SFA_REDUCE_H */
