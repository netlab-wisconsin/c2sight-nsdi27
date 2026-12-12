/**
 * File: src/experiments/home_interference/hi_plan.h
 * Author: Peichen Guo
 * Description:
 *   The home_interference cell planner and the frozen per-cell CSV schema.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md §2 (the
 *   seven-group table this enum mirrors) and §7 (the matrix and budget --
 *   2 victim targets x 15 cells/rep x 3 reps = 90 cells for the default
 *   sweep, which is what hi_plan_cells() reproduces).
 *
 *   HI_CSV_HEADER, HI_SCHEMA_VERSION and the HI_GATE_* bits are a FROZEN
 *   schema: Task 8's acceptance check compares the emitted CSV header
 *   byte-for-byte against HI_CSV_HEADER, and every downstream analysis
 *   script indexes columns by this exact order. Do not reorder, rename,
 *   add, or "fix" a column here -- that silently breaks every reader.
 *
 *   hi_plan_cells()'s expansion order is itself part of the data contract:
 *   rep (outermost) -> victim_target -> group (enum order, filtered by
 *   groups_mask) -> interf_target (innermost, paced groups only). cell_seq
 *   is assigned in that order and is what a collector uses to label each
 *   row it writes cell-by-cell -- a reordered expansion silently re-labels
 *   every row of an already-collected CSV.
 *
 *   This header is included by hi_interf.h purely for the hi_group_t enum,
 *   so it stays cheap: no heavy includes, nothing here that only belongs in
 *   a .c file.
 */
#ifndef HI_PLAN_H
#define HI_PLAN_H
#include <stdint.h>

/* Order is fixed by ds.zh.md's Section 2 group table; hi_plan_cells() walks
 * groups in exactly this order, and the CSV's "group" column names come
 * from HI_GROUP_NAMES[] indexed by this enum. HI_NGROUPS is the group
 * count -- add a group by inserting it before HI_NGROUPS, never after. */
typedef enum {
    HI_G_NONE = 0,
    HI_G_UNREL_RD,
    HI_G_UNREL_WR,
    /* NAMING, settled 2026-08-19 (user): behind_* / inwin_* ARE the hold
     * semantics -- touch and keep, no flush; their commanded GiB/s is ISSUE
     * volume, not memory bandwidth. The original touch-then-clflushopt
     * variants live on under the _flush names (data from before the rename
     * carries the plain names WITH flush semantics -- date tells them apart,
     * see the runs doc). Positions are frozen: these two carried the flush
     * semantics from birth and keep their enum slots. */
    HI_G_BEHIND_FLUSH_RD,
    HI_G_BEHIND_FLUSH_WR,
    HI_G_AHEAD_RD,
    HI_G_AHEAD_WR,
    HI_G_INWIN_FLUSH_RD,
    HI_G_INWIN_FLUSH_WR,
    /* the hold semantics, under the canonical names */
    HI_G_INWIN_RD,
    HI_G_INWIN_WR,
    HI_G_BEHIND_RD,
    HI_G_BEHIND_WR,
    HI_NGROUPS
} hi_group_t;

/* Indexed by hi_group_t. Declared here with an incomplete array type (no
 * size) on purpose: hi_plan.c's definition infers its length from its own
 * initializer and carries a _Static_assert that that length equals
 * HI_NGROUPS, so an enum value added or removed without a matching string
 * is a compile-time error, not a silently NULL-padded array slot. That
 * catches a *length* drift; hi_plan_test.c's strcmp against one hand-picked
 * index additionally spot-checks that a specific name lands at the right
 * index. */
extern const char *const HI_GROUP_NAMES[];

/* The PRESSURE's operation on a ldir_bw_lat row (doc/specs/2026-08-21-ldir-
 * bwlat-ds.zh.md §2): NONE on every row that does not have the dimension
 * (h_* / p1_* / gdir_*), RD = the consumers load, WR = they RFO at
 * +HI_STORE_OFF.  It is a PLANNER dimension, not a run-level flag, so that
 * one invocation can carry `rd,wr` with rep OUTERMOST (ds §4.2: rep -> op ->
 * rung), instead of two invocations that each restart every pool. */
typedef enum {
    HI_PRESS_OP_NONE = 0,
    HI_PRESS_OP_RD,
    HI_PRESS_OP_WR,
} hi_press_op_t;

/* Indexed by hi_press_op_t: "", "rd", "wr".  Same length guard as
 * HI_GROUP_NAMES. */
extern const char *const HI_PRESS_OP_NAMES[];

/* One planned cell. interf_target carries three sentinels that Task 6's
 * cell sequence switches on:
 *   0   -- HI_G_NONE: no interferer runs at all.
 *   -1  -- a paced group's "unpaced" rung (one entry of interf_targets,
 *          not special-cased by the planner -- it is just a value in the
 *          caller's array).
 *   -2  -- an ahead_* group: the sweeper is slaved to victim progress
 *          rather than paced to a target, so there is no target rate.
 * Any other value, for a paced group (unrel_* or behind_*), is a real
 * GiB/s target. */
typedef struct {
    int           rep;
    int           cell_seq;
    double        victim_target;
    double        interf_target;
    hi_group_t    group;
    hi_press_op_t press_op;     /* NONE unless the planner was given press_ops */
} hi_cell_t;

/* Cell-planner input. groups_mask bit g (1u << g, g an hi_group_t value)
 * selects that group. victim_targets/interf_targets are GiB/s rungs; the
 * caller owns both arrays' storage for the duration of the call. */
typedef struct {
    uint32_t        groups_mask;
    const double   *victim_targets;
    int             nvictim;
    const double   *interf_targets;
    int             ninterf;
    int             reps;
    /* ldir_bw_lat: the press_op ladder.  npress_ops == 0 (every older caller)
     * expands exactly as before and stamps HI_PRESS_OP_NONE on every cell;
     * otherwise the expansion is rep -> press_op -> victim_target -> group ->
     * interf_target, and cell_seq follows that order. */
    const hi_press_op_t *press_ops;
    int                  npress_ops;
} hi_plan_cfg_t;

/* Expand cfg into out[], in the order documented above, and return the
 * number of cells written. Never writes past out[max-1]. If the full
 * expansion would need more than max cells, it returns -1 and the content
 * of out[] is unspecified -- this is deliberate: silently writing max
 * cells and returning max would look like a complete, valid plan to a
 * caller that does not separately know the true cell count, and it would
 * go on to run a truncated sweep and label the result as complete. A
 * negative return forces the caller to notice and grow its buffer instead. */
int hi_plan_cells(const hi_plan_cfg_t *cfg, hi_cell_t *out, int max);

/* SCHEMA 2 (2026-08-20) APPENDED TEN COLUMNS AND REORDERED NOTHING.
 *
 * The path1 v3 rows (p1_intraC / p1_interC,
 * doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md) need five quantities
 * the schema had no place for -- the forwarding witness, the holder pool's
 * lateness, its per-holder footprint, and the paired pressure generator's
 * achieved rate and stall fraction -- plus the raw victim-core counter slots
 * the forwarding witness is computed from, without which a failed G1 gate
 * cannot be diagnosed from the artifact alone.
 *
 * They are APPENDED, after imc_wr_gib, and every schema-1 column keeps its
 * position and its meaning.  A reader that indexes the first 38 columns by
 * number still works; the two extractors this repo ships
 * (doc/writing/plots/path2_bw_lat_curve/extract_home_interf*.py) read by
 * column NAME and are unaffected either way.  schema_version is column 0 for
 * exactly this case: a row that carries the new columns says so.
 *
 * On every row that is NOT a path1 v3 row the ten new columns are EMPTY, not
 * zero -- there is no holder pool and no pair pool on those rows, and a
 * measured 0 would claim otherwise. */
#define HI_SCHEMA_VERSION 2
#define HI_CSV_HEADER \
    "schema_version,run_id,row,rep,cell_seq,group," \
    "victim_target_gib_s,victim_achieved_gib_s," \
    "interf_target_gib_s,interf_achieved_gib_s,interf_threads," \
    "interf_iters,interf_skipped,interf_covered_lines,interf_overruns," \
    "samples,dropped_samples," \
    "solo_p50_ns,solo_p95_ns,co_p50_ns,co_p95_ns,co_p99_ns,co_mean_ns," \
    "rec_p50_ns,delta_p50_ns,extent_used_frac,gate_flags,pf_0x1a4," \
    "cha_group,s0_e0,s0_e1,s0_e2,s0_e3,s1_e0,s1_e1,s1_e2,s1_e3," \
    "imc_rd_gib,imc_wr_gib," \
    "fwd_per_hop,holder_late_blocks,holder_share_kib," \
    "pair_achieved_gib_s,pair_stall_frac," \
    "vcore_set,vcore_e0,vcore_e1,vcore_e2,vcore_e3\n"

/* ---- SCHEMA 3 (2026-08-21): THE GDir / LDir bw-lat ROWS ------------------
 *
 * Specs: doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §6 and its twin
 * doc/specs/2026-08-21-ldir-bwlat-ds.zh.md §7, which owns the column list.
 *
 * WHY A SECOND HEADER RATHER THAN MORE APPENDED COLUMNS.  Schema 2 grew by
 * appending, and that worked because every schema-1 column still MEANT the
 * same thing.  Here three of them do not.  The `interferer` role is retired:
 * the third party is now the pressure generator itself, and the only thing
 * left of it is whether it walks the probe's own addresses.  So
 * `victim_target_gib_s` -- which never held the victim's rate, only the
 * pressure rung -- becomes `press_target_gib_s`, `group` splits into
 * `press_mode` + `press_op`, and the eight `interf_*` columns go away.
 * Renaming them in place would silently re-point every existing reader of the
 * h_* and p1_* runs; a second header leaves those runs and their extractors
 * untouched, and schema_version (column 0) is how a reader tells which one it
 * is holding.
 *
 * THE ROWS THAT EMIT IT: gdir_* (this file's experiment) and, when the twin
 * lands, ldir_*.  Every h_* / p1_* row keeps emitting schema 2 unchanged --
 * tests/unit's schema check and the campaign regression both pin that.
 *
 * THE TWO APPENDED COLUMNS, past the twin's list.  ds §4's gate G2 is named
 * `press_late_blocks`, but the twin's column list only has
 * `holder_late_blocks` -- and on a GDir row there IS no holder (holder_mode
 * is `off`), so putting the pressure pool's lateness in a column named
 * "holder" would repeat exactly the mistake the twin's own §7 calls out about
 * `victim_target_gib_s`.  `press_dup_lines` is the bug witness for the
 * at-most-once invariant (hi_press.h): it must be 0 on every row. */
#define HI_SCHEMA3_VERSION 3
#define HI_CSV3_HEADER \
    "schema_version,run_id,row,rep,cell_seq," \
    "press_mode,press_op,press_target_gib_s,press_achieved_gib_s,press_stall_frac," \
    "press_cover,press_cover_analytic," \
    "holder_mode,holder_cores,holder_share_kib,holder_late_blocks,holder_covered_lines," \
    "probe_samples,probe_dropped,probe_achieved_gib_s," \
    "solo_p50_ns,solo_p95_ns," \
    "co_p50_ns,co_p25_ns,co_p75_ns,co_p95_ns,co_p99_ns,co_mean_ns," \
    "rec_p50_ns,delta_p50_ns," \
    "fwd_per_hop,fwd_frac_fwd,fwd_frac_none,fwd_frac_dram," \
    "vcore_set,vcore_e0,vcore_e1,vcore_e2,vcore_e3," \
    "cha_group,s0_e0,s0_e1,s0_e2,s0_e3,s1_e0,s1_e1,s1_e2,s1_e3," \
    "imc_rd_gib,imc_wr_gib,imc_cas_rd_per_op,imc_cas_rd_per_swept," \
    "extent_used_frac,pf_0x1a4,gate_flags," \
    "press_late_blocks,press_dup_lines\n"

/* The 0.90/1.05 thresholds these bits reference match the donor's
 * HBL_SAT_TARGET_FRAC / HBL_OVR_TARGET_FRAC (host_hdm_bw_lat_probe.c:112-
 * 113). Under --strict, any bit set except HI_GATE_SATURATED fails the run
 * (SATURATED alone is the expected shape at high behind targets, ds.zh.md
 * Section 2's physical-limit paragraph). */
#define HI_GATE_OVERSHOOT      0x01  /* interferer achieved > 1.05 * target  */
#define HI_GATE_SATURATED      0x02  /* interferer achieved < 0.90 * target  */
#define HI_GATE_EXHAUSTED      0x04  /* extent exhausted, window cut short   */
#define HI_GATE_FEW_SAMPLES    0x08  /* samples < min_samples                */
#define HI_GATE_OVERRUN        0x10  /* ahead: overruns > 0                  */
#define HI_GATE_COVERAGE       0x20  /* ahead: done_block < final_cur_block  */
/* |rec_p50 - solo_p50| outside max(20 ns, 15% of solo_p50) -- the donor's
 * band (HBL_RECOVERY_ABS_NS / HBL_RECOVERY_REL, host_bw_lat_probe.c:103-104),
 * which is where every other threshold in this file comes from. NOTHING HAS
 * RUN YET, so this is a prediction, not a run history: it was first written
 * as a flat 5%, and 5% of the donor's own local solo ring chase -- p50 92.4-
 * 96.9 ns over 70 cells in log/host_bw_lat/refine1/ -- is ~4.6 ns, below this
 * rig's run-to-run drift, so it would be expected to fire on healthy cells
 * and make the README's documented --strict invocation exit non-zero.
 * Changing the threshold does not touch the frozen schema: HI_CSV_HEADER and
 * every bit VALUE are unchanged, only which cells set this one bit. */
#define HI_GATE_NO_RECOVERY    0x40  /* recovery outside max(20ns, 15%)      */
#define HI_GATE_PRESS_OVR      0x80  /* pressure achieved > 1.05 * target    */
/* The interferer pool did not park within hi_interf_park()'s 5 s: a worker
 * was still mid-window, so that cell's interf_* counters are suspect (they
 * were read while they were still moving) and the co-run window did not end
 * where the timestamps say it did. Widening gate_flags does NOT touch the
 * frozen HI_CSV_HEADER -- gate_flags is one integer column, so a ninth bit
 * changes only the values in it. */
#define HI_GATE_PARK_TIMEOUT   0x100 /* hi_interf_park() timed out          */

/* ---- path1 v3 gates (ds §5).  Same rule as the ninth bit above: widening
 * gate_flags does not touch the frozen header, because gate_flags is one
 * integer column. --------------------------------------------------------- */

/* G1, THE FORWARDING WITNESS, and the one that decides whether the row
 * measured what it claims.  On a `none` cell the probe's per-hop count of
 * cross-core forward events must be >= HI_FWD_PER_HOP_MIN; below it the
 * probe is reading something other than another core's cache and the whole
 * curve is mislabelled.  Set on the `none` cells only -- a conflict group
 * legitimately turns forwards into plain L3 hits (ds §6 H3), so there the
 * ratio is RECORDED and never judged. */
#define HI_GATE_NO_FORWARD     0x200
/* G2: the probe entered a block the holder pool had not finished sweeping,
 * counted on the PROBE's side (holder_late_blocks > 0).  The pool's own
 * `overruns` cannot cover this -- see hi_interf_done_block_now(). */
#define HI_GATE_HOLDER_LATE    0x400
/* G3: the paired pressure generator's achieved rate left [0.95, 1.05] of its
 * target.  A tighter band than the streaming pools' 0.90/1.05 because this
 * generator is closed-loop: a pair that cannot keep up STALLS rather than
 * running slow, so a rate miss here means the holders, not the pacer, set
 * the x coordinate. */
#define HI_GATE_PAIR_RATE      0x800
/* The pair pool's own invariant 1 (hi_pair.h): a consumer saw two
 * generations in one pass, i.e. it read a buffer the holder was still
 * writing.  Not a measurement gate -- a bug gate.  It must never fire. */
#define HI_GATE_PAIR_TORN      0x1000

/* ---- GDir bw-lat gates (ds 2026-08-21 §4).  Same rule again: gate_flags is
 * one integer column, so more bits do not touch either frozen header. ------ */

/* G3: the pressure pool's achieved rate left [0.95, 1.05] of its target.  The
 * streaming pool's own 0.90/1.05 pair (HI_GATE_SATURATED / HI_GATE_OVERSHOOT)
 * stays where it is for the h_* rows; the gdir rows want the tighter band
 * because in `shared` mode the rate IS the dose. */
#define HI_GATE_PRESS_RATE     0x2000
/* G4: `shared` at a non-zero rung covered nothing, or `unrel` covered
 * something.  Either way the mode did not do what its name says. */
#define HI_GATE_COVER          0x4000
/* G2 for the pressure pool: the probe entered a block the sweeper had not
 * retired.  With a FIXED lead of Wa blocks this cannot happen unless the pool
 * stalled, which is exactly why it is worth a bit. */
#define HI_GATE_PRESS_LATE     0x8000
/* The at-most-once invariant (hi_press.h) broke: a line was touched twice, so
 * the achieved GiB/s on the x axis includes cache hits.  A bug gate, not a
 * measurement gate -- it must never fire. */
#define HI_GATE_PRESS_DUP      0x10000

/* ds §4 G3's band, and G6's self-hit tolerance (a run-level comparison, so it
 * lives in the analysis script; the constant is here so both sides agree). */
#define HI_PRESS_RATE_LO       0.95
#define HI_PRESS_RATE_HI       1.05
#define HI_PRESS_SELFHIT_TOL   0.20

/* ldir_bw_lat (ds 2026-08-21-ldir §5 G4, `shared` half): a RUN-level check,
 * like G5 -- within one (press_op, rep) ladder press_cover may fall by at most
 * this between consecutive rungs.  It shares HI_GATE_COVER's meaning ("the
 * mode did not do what its name says") but has no cell to live on. */
#define HI_COVER_ORDER_TOL     0.01

/* ds §5 G1's threshold, provisional until the smoke run (ds §7 step 2 says to
 * move the SHARE and Wa first, not this number). */
#define HI_FWD_PER_HOP_MIN     0.80
/* ds §5 G3's band. */
#define HI_PAIR_RATE_LO        0.95
#define HI_PAIR_RATE_HI        1.05
/* ds §5 G5: the largest max/min the three repetitions' co_p50 may span.  It
 * is a RUN-level check (a cell cannot see its own siblings), so it is applied
 * after the sweep rather than as a gate bit. */
#define HI_REP_SPREAD_MAX      1.10

#endif
