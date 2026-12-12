/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_state.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md section 3.3.
 *
 *   THE START STATE, REBUILT FOR EVERY ARM. Not once per cell, not once per
 *   block: the WORK arm and BOTH IDLE arms each run the same construction, and
 *   the IDLE arms differ only in that they skip the target operation. That is
 *   what makes the background subtraction subtract the right background --
 *   a construction left out of the IDLE arms would show up as signal.
 *
 *   THIS MODULE ONLY SEQUENCES. Every build below is L2 line_state's, called
 *   over the pool's SCATTER LIST rather than over a page:
 *     M  = ls_remote_m_batch(LS_M_DRAM)   flush -> store from the holder core
 *     E  = ls_clean_e_batch               flush -> load from the holder core
 *     S  = ls_clean_e_batch x2            E on the keeper, then a SECOND core
 *                                         of the SAME socket loads (the
 *                                         two_core build, ds section 3.3)
 *     I  = ls_seed_line_i(LS_I_PLAIN)     clflush from the constructor core
 *
 *   HOST CACHE I IS NOT DIRECTORY I. A plain CLFLUSH of a line this core does
 *   not hold dirty writes nothing back, so the home is never told and the
 *   frame keeps its previous owner's directory bits. The ds requires every
 *   block to keep its own directory witness rather than printing the intended
 *   label as if it were an observation -- ccr_witness_t carries it.
 *
 *   THE WITNESS COSTS A CONSTRUCTION. Timing a keeper store to tell E from S
 *   destroys the state it just proved, so the witness runs on a SACRIFICIAL
 *   rebuild and never in front of the measured operation. Checking the state
 *   by loading it first would be the classic way to measure a different corner
 *   than the one named.
 */

#ifndef CCR_STATE_H
#define CCR_STATE_H

#include <stdint.h>

#include "ccr_plan.h"

typedef struct {
    ccr_state_t state;
    int keeper_cpu;     /* the core that ends holding M / E / the S keeper  */
    int cosharer_cpu;   /* S only: a SECOND physical core, SAME socket      */
    int home_cpu;       /* a core on the home socket (the `fwd` pre-store)  */
    int ctor_cpu;       /* I only: the core that runs the CLFLUSH           */
    int m_mode;         /* LS_M_DRAM for the main matrix                    */
    int i_mode;         /* LS_I_PLAIN for the main matrix                   */
} ccr_state_cfg_t;

/* Build @state over @w[0..n-1]. @mval carries the M pattern (may be NULL for
 * the non-M states). Returns 0, or -1 when a pin failed -- an incomplete build
 * must fail the arm, never be measured. Leaves the calling thread pinned to
 * the LAST core it used, matching line_state's own contract. */
int ccr_state_build(const ccr_state_cfg_t *c, volatile uint64_t *const *w,
                    const uint64_t *mval, int n);

typedef struct {
    double keeper_store_ns;   /* median over the lines                        */
    double cosharer_load_ns;  /* S only: median co-sharer LOAD after the build */
    double keeper_load_ns;    /* S only: the same load from the keeper core     */
    double ratio_vs_e;        /* keeper_store_ns / the E reference, 0 if none  */
    int    sharers;           /* S only: 1 = the co-sharer still holds a copy  */
    int    ok;                /* 1 = the discriminator agreed with the label   */
    char   note[96];
} ccr_witness_t;

/*
 * Sacrificial state check. Rebuilds @c's state over @w[0..n-1], then times one
 * store per line from the keeper core.
 *
 * The discriminator is line_state's own (tests/smoke/line_state_test): a store
 * onto genuine S pays the upgrade (~97 ns here) where E is a local hit
 * (~23 ns), ratio > 3. @e_ref_ns is the E reference measured on the SAME pool
 * in the same phase; pass 0.0 to skip the ratio test and only record the time.
 *
 * TWO DISCRIMINATORS, because the store ratio alone is ambiguous. A small
 * ratio means either "the upgrade was cheap" or "there was no second sharer
 * to invalidate", and those are a finding and a broken construction
 * respectively. So an S build is ALSO checked by timing a co-sharer LOAD
 * before the keeper store: on genuine S it is that core's own local hit; if
 * the co-sharer lost its copy it is a miss, several times slower. That test
 * needs no threshold borrowed from another socket.
 *
 * DESTROYS the state. Returns 0 when the window ran, -1 on a pin failure.
 * A FAILED discriminator is reported in @out->ok, not as a return code: a
 * mis-built state is a measurement result that has to reach the CSV.
 */
int ccr_state_witness(const ccr_state_cfg_t *c, volatile uint64_t *const *w,
                      int n, double e_ref_ns, ccr_witness_t *out);

#endif /* CCR_STATE_H */
