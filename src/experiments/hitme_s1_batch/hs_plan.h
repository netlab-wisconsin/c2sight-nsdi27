/**
 * File: src/experiments/hitme_s1_batch/hs_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The FROZEN VOCABULARY of the S1-home HitMe A-entry batch bw-lat
 *   experiment: the axis enums, the gate bits, the result.csv schema, and the
 *   one row struct every writer fills in. Design spec:
 *   doc/specs/2026-08-28-hitme-bwlat-s1-batch-ds.zh.md (methodology
 *   authority -- no measured number may be quoted from it, and when practice
 *   and spec disagree the spec wins).
 *
 *   WHY THIS IS NOT hb_plan.h. v1 (doc/specs/2026-08-27-hitme-bwlat-ds.zh.md)
 *   measured an S0-home INTER-socket STALE hit under an asynchronous turnover
 *   mixture. This one measures an S1-home INTRA-socket A-entry under two
 *   SEPARATELY DRIVEN actions -- allocation and lookup -- from a barriered
 *   batch state machine. The two share placement arithmetic and nothing else;
 *   a shared schema would invite exactly the relabelling the ds forbids.
 *
 *   GATE ENCODING: 1 = PASS, 0 = FAIL in gate_mask. `admitted` is 1 only when
 *   every gate REQUIRED for that row's probe path passed. A rejected row is
 *   KEPT with admitted=0 and a reject_reason -- the reducer must never delete
 *   evidence.
 *
 *   No root, no FPGA, no MSR: this header is pure tables and pure formatting.
 */

#ifndef __HS_PLAN_H__
#define __HS_PLAN_H__

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define HS_SCHEMA_VERSION 1

/* ---- axes (ds section 4.2) ---------------------------------------------- */

/* WHICH ACTION THE COUNTED WINDOW DRIVES. These are NOT two directions of one
 * turnover: they are different transactions with different main x counters,
 * which is why the ds forbids putting their Mops/s on one axis (ds section 1).
 *   ALLOC   S0 holders write a batch that is M@S1  -> M@S0 + A(S0)@S1
 *   LOOKUP  S1 workers write a batch that is M@S0  -> HitMe hit, back to M@S1
 * The two controls have their own action ids so a control row can never be
 * mistaken for a pressure row by the reducer. */
typedef enum {
    HS_ACT_ALLOC = 0,
    HS_ACT_LOOKUP,
    HS_ACT_ALLOC_NOENTRY,   /* control: first S1 write omitted (ds 5.3)      */
    HS_ACT_LOOKUP_MISS,     /* control: M@S0 with no HitMe entry (ds 5.3)    */
    HS_ACT_N
} hs_act_t;

/* WHO ISSUES THE TIMED FINAL OWNERSHIP WRITE. Both are S1-local requesters to
 * an S1 home -- `Intra` constrains requester and home, NOT the A entry's
 * owner, which is on S0 and is still reached over UPI (ds section 2). */
typedef enum { HS_PATH_INTRAC = 0, HS_PATH_INTRACD = 1, HS_PATH_N } hs_path_t;

/* Where the pressure lives relative to the probe's home CHA X. */
typedef enum { HS_REL_SAME = 0, HS_REL_DIFF = 1, HS_REL_N } hs_rel_t;

/* The window a row's numbers came from. The two probe-only windows bracket
 * the loaded one and are BOTH the matched solo for y and the WORK-PROBE_ONLY
 * baseline for the counters (ds section 5.2). DRAIN is the post-allocation
 * lookup drain: it carries no probe and is subtracted against a matched empty
 * drain, never against a probe-only window. */
typedef enum { HS_WIN_SOLO_BEFORE = 0, HS_WIN_LOADED, HS_WIN_SOLO_AFTER,
               HS_WIN_DRAIN, HS_WIN_N } hs_win_t;

/* The CHA counter passes. Four counters per box, so ds section 5.1's
 * instrument list does not fit in one program. HITME_HIT is in every pass on
 * purpose: it is the cross-pass anchor G_PASS_MATCH compares. */
typedef enum { HS_PASS_H = 0,   /* HitMe lookup/hit, dir lookup, clockticks  */
               HS_PASS_S,       /* snoops sent, snoop response, TOR inserts  */
               HS_PASS_N } hs_pass_t;

const char *hs_act_name(hs_act_t a);
const char *hs_path_name(hs_path_t p);
const char *hs_rel_name(hs_rel_t r);
const char *hs_win_name(hs_win_t w);
const char *hs_pass_name(hs_pass_t p);

/* Parse, for the CLI. Returns the enum or -1. */
int hs_act_of(const char *s);
int hs_path_of(const char *s);
int hs_rel_of(const char *s);

/* The FSM phase a batch is in. The action generator may only take the
 * transitions hs_fsm_ok() allows; everything else is a bug that would put
 * S0 and S1 writers on one batch at the same time (ds section 3.2). */
typedef enum { HS_ST_UNBUILT = 0,   /* nothing written yet                   */
               HS_ST_M_S1,          /* every line M in a socket-1 cache      */
               HS_ST_M_S0,          /* every line M@S0, A(S0) at the S1 home */
               HS_ST_N } hs_state_t;

typedef enum { HS_PH_RESET_S1 = 0,  /* -> HS_ST_M_S1                         */
               HS_PH_ALLOC_S0,      /* HS_ST_M_S1 -> HS_ST_M_S0              */
               HS_PH_LOOKUP_S1,     /* HS_ST_M_S0 -> HS_ST_M_S1              */
               HS_PH_N } hs_phase_t;

const char *hs_state_name(hs_state_t s);
const char *hs_phase_name(hs_phase_t p);

/* 1 iff running @ph on a batch currently in @st is legal, and then *@next is
 * the state the batch ends in. A RESET is legal from anywhere (it is how a
 * batch is created); ALLOC demands M@S1 and LOOKUP demands M@S0, because
 * running either from the wrong state measures a local-M rewrite, not the
 * transaction the column is named after. */
int hs_fsm_ok(hs_state_t st, hs_phase_t ph, hs_state_t *next);

/* Which phase a counted action drives, and which phase must be run frozen to
 * put the batch back at that action's start state. */
hs_phase_t hs_act_phase(hs_act_t a);
hs_phase_t hs_act_complement(hs_act_t a);

/* ---- gates (ds section 5.3) --------------------------------------------- */
enum {
    HS_G_TOPO_S1          = 1u << 0,
    HS_G_A_PROBE_INTRAC   = 1u << 1,
    HS_G_A_PROBE_INTRACD  = 1u << 2,
    HS_G_PHASE_IDENTITY   = 1u << 3,
    HS_G_ALLOC_FORWARD    = 1u << 4,
    HS_G_ALLOC_SURVIVAL   = 1u << 5,
    HS_G_LOOKUP_HIT       = 1u << 6,
    HS_G_NOENTRY_CONTROL  = 1u << 7,
    HS_G_HOLDER_RESIDENCY = 1u << 8,
    HS_G_PROBE_SET        = 1u << 9,
    HS_G_PROBE_SUBTRACT   = 1u << 10,
    HS_G_CHA_REL          = 1u << 11,
    HS_G_IMC_BALANCE      = 1u << 12,
    HS_G_RATE_STABILITY   = 1u << 13,
    HS_G_DEVICE_CACHE     = 1u << 14,
    HS_G_PASS_MATCH       = 1u << 15,
    HS_G_SOLO_DRIFT       = 1u << 16,
    HS_G_FREQ             = 1u << 17,
    HS_G_IDLE             = 1u << 18
};
#define HS_G_ALL_MASK ((1u << 19) - 1u)
#define HS_G_N        19

/* The gates a row must pass to be admitted, by probe path. The IntraC A-entry
 * oracle is meaningless for a device requester and the DCOH-state gate is
 * meaningless for a core requester, so neither is required of the other.
 * G_ALLOC_SURVIVAL is required only of an ALLOC row: it is the gate that
 * decides whether that row's x axis exists at all (ds section 5.2). */
uint32_t hs_required_gates(hs_path_t p, hs_act_t a);

/* "alloc_survival,lookup_hit" -- the FAILED gates of @passed against
 * @required, into @buf. Returns @buf. Empty string when nothing failed. */
char *hs_gates_failed_str(uint32_t passed, uint32_t required,
                          char *buf, size_t n);

/* The single-character-per-gate mask string written to gate_mask, MSB-free
 * and stable: index i is gate bit i, '1' pass / '0' fail / '-' not required
 * for this row. A reducer can therefore tell "failed" from "never applied"
 * without re-deriving hs_required_gates(). */
char *hs_gate_mask_str(uint32_t passed, uint32_t required, char *buf, size_t n);

/* ---- the frozen result.csv schema (ds section 7) ------------------------ */

#define HS_CSV_HEADER \
"schema_version,run_id,git_sha,host_id,boot_id,mapping_epoch,phase," \
"logical_cell,cell_id,pass_id,win,batch_rep,probe_sample,timestamp_utc," \
"pressure_action,probe_path,cha_rel,rate_level,probe_position," \
"home_socket,probe_cha,pressure_chas,imc_mix_id," \
"visible_set_count,set_depth,batch_lines,victim_set," \
"s1_builder_cpus,s0_holder_cpus,probe_cpu,controller_cpu," \
"phase_time_ns,completed_s0_writes,completed_s1_writes," \
"alloc_attempt_mops,lookup_attempt_mops," \
"post_lookup_hits,surviving_alloc_mops,alloc_survival_yield," \
"net_hitme_lookup,net_hitme_hit,net_dir_lookup," \
"lookup_hit_mops,lookup_hit_yield," \
"s0_write_mops,post_drain_ambient_hits," \
"snoop_sent,snoop_rsp_fwd,upi_data,imc_reads,imc_writes," \
"probe_setup_ops,probe_final_ops,probe_opcode," \
"loaded_latency_ns,solo_before_ns,solo_after_ns,solo_interp_ns," \
"delta_latency_ns,device_bstat,device_dcoh," \
"gate_mask,admitted,reject_reason"

#define HS_CSV_NCOL 64

/* Everything constant across one (logical_cell, window). Kept as its own
 * struct so the per-sample writer copies a pointer, not sixty fields. */
typedef struct {
    /* identity */
    const char *run_id, *git_sha, *host_id, *boot_id, *mapping_epoch;
    int         phase;                 /* 0 / 1 / 2                          */
    const char *logical_cell, *cell_id;
    int         pass_id;
    hs_win_t    win;
    int         batch_rep;
    const char *timestamp_utc;

    /* axes */
    hs_act_t    action;
    hs_path_t   path;
    hs_rel_t    rel;
    const char *rate_level;            /* "parked" / "0.500" / "unpaced"     */
    double      probe_position;        /* 0.25 / 0.50 / 0.75                 */

    /* placement */
    int         home_socket;
    int         probe_cha;
    const char *pressure_chas;         /* "15" or "15;18"                    */
    const char *imc_mix_id;            /* "0:512;2:512"                      */
    int         visible_set_count;
    int         set_depth;             /* d                                  */
    long long   batch_lines;           /* B                                  */
    int         victim_set;

    /* roles */
    const char *s1_builder_cpus, *s0_holder_cpus;
    int         probe_cpu, controller_cpu;

    /* the counted phase */
    uint64_t    phase_time_ns;
    uint64_t    completed_s0_writes, completed_s1_writes;
    double      alloc_attempt_mops, lookup_attempt_mops;

    /* the allocation survival oracle (ds section 5.2) */
    double      post_lookup_hits, surviving_alloc_mops, alloc_survival_yield;

    /* net (WORK - PROBE_ONLY) CHA counters of the pressure CHA set */
    double      net_hitme_lookup, net_hitme_hit, net_dir_lookup;
    double      lookup_hit_mops, lookup_hit_yield;
    double      s0_write_mops, post_drain_ambient_hits;

    /* corroboration; -1 = the pass in this row did not carry it */
    double      snoop_sent, snoop_rsp_fwd, upi_data, imc_reads, imc_writes;

    /* the probe */
    uint64_t    probe_setup_ops, probe_final_ops;
    const char *probe_opcode;          /* "s1_store" / "tgen_wr_owned"       */

    /* latency; per-sample fields are filled by hs_sample_t */
    double      solo_before_ns, solo_after_ns, solo_interp_ns;

    uint64_t    device_bstat;
    const char *device_dcoh;

    uint32_t    gates_passed;
    const char *reject_reason;         /* "" when admitted                   */
} hs_cell_t;

/* One probe sample: one timed final ownership write. */
typedef struct {
    int    sample_id;                  /* -1 for a cell-level (no-probe) row */
    double loaded_latency_ns;
    double delta_latency_ns;
} hs_sample_t;

void hs_csv_header(FILE *f);

/* Write ONE row. @admitted is computed HERE from @c->gates_passed and
 * hs_required_gates() -- never passed in, so a caller cannot admit a row
 * whose gates failed. @s may be NULL for a cell-level row. */
void hs_csv_row(FILE *f, const hs_cell_t *c, const hs_sample_t *s);

/* Number of commas + 1 in @line. For the schema test and a reducer's
 * load-time sanity check. */
int hs_csv_ncol(const char *line);

/* ---- the two derived-quantity helpers the gates read -------------------- */

/* WORK - interpolate(PROBE_ONLY before, after), matched on duration. A
 * subtraction that goes below -@noise is a REJECT, never a clamp to zero
 * (ds section 5.2): @ok (may be NULL) receives 0 in that case. */
double hs_net_event(double loaded, double solo_before, double solo_after,
                    double noise, int *ok);

/* linear interpolation of the two bracketing solo latencies at the loaded
 * window's midpoint. Both present -> mean; one present -> that one; neither
 * -> -1. */
double hs_solo_interp(double before_ns, double after_ns);

#endif /* __HS_PLAN_H__ */
