/**
 * File: src/experiments/osb_upi_bwlat/ou_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The FROZEN VOCABULARY of the UPI directional pressure x OSB probability
 *   experiment: the axes, the window order, the gate bits, the result.csv
 *   schema, and the window arithmetic every writer and every gate reads.
 *   Design spec: doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md -- the
 *   methodology authority; no measured number may be quoted from it, and when
 *   practice and spec disagree the spec wins.
 *
 *   THE QUESTION, in one sentence: when UPI is loaded in a chosen REQUEST
 *   DIRECTION, does the home CHA stop broadcasting its opportunistic snoop
 *   (OSB) ahead of the in-memory directory read, and does the directory then
 *   become visible in the latency of a GDir-miss read but not in a matched
 *   HitMe-hit read?
 *
 *   THREE THINGS THIS HEADER EXISTS TO KEEP STRAIGHT.
 *
 *   1. `fwd` AND `rev` NAME THE REQUEST DIRECTION, NOT THE PAYLOAD.
 *      `fwd` = S1 readers cold-load S0-homed memory, so the request travels
 *      S1 -> S0 and the 64 B response comes back S0 -> S1. `rev` is the
 *      mirror. Neither is one-way link traffic, so the columns carry BOTH the
 *      returned-data ALL_DATA rate (read at the TARGET socket's Tx) and the
 *      request NON_DATA rate (read at the READER'S socket's Tx), and the
 *      column names say which is which (ds §5.1, §10 item 1).
 *
 *   2. THE CONCLUSION IS A DIFFERENCE OF TWO DIFFERENCES -- AND THAT IS NOT
 *      ENOUGH ON ITS OWN. `delta_latency_ns` is loaded minus the interpolated
 *      bracketing solos, and `exposed_gdir_ns` is that quantity for the GDir
 *      arm MINUS the same quantity for the matched HitMe arm. UPI pressure
 *      queues the snoop and the data response too, so a bare latency slope
 *      proves nothing about OSB and the HitMe control subtracts the queueing
 *      both arms share (ds §6, H5).
 *
 *      BUT the pressure is a peer-memory cold read, so it also loads the
 *      TARGET socket's memory controller -- and for `rev` that is S1, the
 *      socket whose DRAM holds the directory. The HitMe arm never reads the
 *      directory, so a busy S1 iMC makes the GDir arm pay and the HitMe arm
 *      not: `exposed_gdir_ns` rises with no OSB involved at all, and the
 *      difference-in-differences cannot tell the two apart. `p_osb` is the
 *      only discriminator -- pure iMC queueing does not move an OSB counter.
 *      `exposed_gdir` up with `p_osb` FLAT is queueing, and must be written
 *      as queueing (ds §3.2's verdict table, §6 H5').
 *
 *   3. A GATE FAILURE IS EVIDENCE, NOT A DELETION. Gate bits are 1 = PASS.
 *      A row that fails a required gate is written with admitted = 0 and its
 *      failed-gate list; the reducer refuses to fit it and keeps it as
 *      diagnostics. Negative net counters are likewise KEPT, never clamped:
 *      a clamp turns "the subtraction is invalid" into "the effect is small".
 *
 *   PURE. No root, no FPGA, no counter, no thread: tests/unit/ou_plan_test.c
 *   drives every function here.
 */

#ifndef __OU_PLAN_H__
#define __OU_PLAN_H__

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* v2 = the PEER-MEMORY COLD-READ campaign (ds §3.2, 2026-08-29). v1 was the
 * retired clean-E cache-to-cache forward. The reducer REFUSES a file whose
 * version it does not recognise rather than guessing a column mapping,
 * because several v2 columns keep a v1-shaped name while reading the OTHER
 * SOCKET'S counter -- a mechanical rename would produce a file that parses
 * and points the wrong way. v1 and v2 rows may not share a campaign, a fit or
 * a figure. */
#define OU_SCHEMA_VERSION 2

/* ---- axes (ds sections 2 and 4.2) --------------------------------------- */

/* WHICH CONSTRUCTION THE TIMED S1 READ ARRIVES AT.
 *   GDIR   flush -> S0 store           => M@S0 + dir=A@S1, no HitMe entry.
 *          The timed read must consult the in-memory directory.
 *   HITME  flush -> S1 store -> S0 store => the S0 RFO is served by a forward
 *          from S1, which is the one construction on this part that allocates
 *          a HitMe entry. The timed read hits it, and the snoop, the holder
 *          and the UPI path are otherwise IDENTICAL to GDir -- which is the
 *          whole point of the control. */
typedef enum { OU_REG_GDIR = 0, OU_REG_HITME, OU_REG_N } ou_regime_t;

/* THE DOMINANT DATA DIRECTION OF THE PRESSURE. See note 1 above. */
typedef enum { OU_DIR_OFF = 0, OU_DIR_FWD, OU_DIR_REV, OU_DIR_BIDIR,
               OU_DIR_N } ou_dir_t;

/* THE COUNTER PASSES (ds section 5.1). Four counters per CHA box and four per
 * UPI box, so the instrument list does not fit in one program.
 *   O  primary: OSB.LOCAL_READ, SNOOPS_SENT.LOCAL, DIR_LOOKUP.SNP, HITME_HIT
 *      + TxL flits both views + Tx buffer inserts.
 *   Q  queue/power: the OSB power heuristic, the two snoop shapes, Tx
 *      occupancy and the two L0p residencies.
 *   C  Phase 0/1 CALIBRATION ONLY: the Rx side, so one socket's Tx can be
 *      cross-checked against the peer's Rx. It never enters formal pairing.
 * OSB.LOCAL_READ sits in BOTH O and Q on purpose: it is the cross-pass anchor
 * G_PASS_MATCH compares, so a pass whose pressure drifted is visible without
 * trusting that pass's own new counters. */
typedef enum { OU_PASS_O = 0, OU_PASS_Q, OU_PASS_C, OU_PASS_N } ou_pass_t;

/* THE FIVE WINDOWS OF ONE LOGICAL CELL, IN ORDER (ds section 3.4).
 * The two SOLO windows bracket the loaded one and give y its baseline; the
 * two PRESSURE_ONLY windows bracket it and give every probe-attributed
 * counter its subtrahend. Both brackets exist because uncore ambient drifts
 * over the minutes a rep takes, and a single before-measurement would fold
 * that drift into the result. */
typedef enum { OU_WIN_SOLO_A = 0, OU_WIN_PRESS_A, OU_WIN_LOADED,
               OU_WIN_PRESS_B, OU_WIN_SOLO_B, OU_WIN_N } ou_window_t;

const char *ou_regime_name(ou_regime_t r);
const char *ou_dir_name(ou_dir_t d);
const char *ou_pass_name(ou_pass_t p);
const char *ou_window_name(ou_window_t w);

/* Parse for the CLI. Returns the enum, or -1. */
int ou_regime_of(const char *s);
int ou_dir_of(const char *s);
int ou_pass_of(const char *s);

/* 1 iff @d drives the `fwd` / `rev` half. bidir drives both. */
int ou_dir_has_fwd(ou_dir_t d);
int ou_dir_has_rev(ou_dir_t d);

/* THE PRESSURE GROUP INDEX. `bidir` arms two groups, so an index over the two
 * physical directions is needed alongside the four-valued dir axis; it lives
 * here rather than in ou_press.h because ou_pmon's socket mapping is keyed on
 * it too, and one vocabulary is the point of this header. */
#define OU_PG_FWD 0
#define OU_PG_REV 1
#define OU_PG_N   2

/* ---- the rate ladder ---------------------------------------------------- */

/* A rung is a TARGET as a fraction of that direction's frozen unpaced
 * ceiling. The x axis of every figure is the ACHIEVED counter rate, never
 * this number -- the rung only says what the pacer aimed at. */
#define OU_MAX_RATES 16
#define OU_RATE_NAME 16

typedef struct {
    char   name[OU_RATE_NAME];  /* "parked" / "0.500" / "unpaced"           */
    double frac;                /* 0.0 parked ... 1.0; unpaced = -1         */
    int    parked;              /* 1 = no pressure at all                   */
    int    unpaced;             /* 1 = no delay branch in the consumer loop */
} ou_rate_t;

typedef struct {
    ou_rate_t r[OU_MAX_RATES];
    int       n;
} ou_ladder_t;

/* Parse "parked,0.10,0.25,unpaced". Returns the rung count, or -1 with a
 * message in @why (which may be NULL). Duplicate or out-of-(0,1] fractions
 * are REFUSED: a repeated rung silently doubles that x point's weight in
 * every fit. */
int ou_ladder_parse(const char *spec, ou_ladder_t *out, char *why, size_t nwhy);

/* ---- the matrix (ds section 4.2) ---------------------------------------- */

#define OU_MAX_CELLS 4096

typedef struct {
    int         order_idx;      /* position in the run order, 0-based       */
    int         rep;
    ou_pass_t   pass;
    ou_dir_t    dir;
    int         rate;           /* index into the ladder                    */
    ou_regime_t regime;
    char        cell_id[64];    /* "r03.fwd.0.500.O.gdir"                   */
} ou_cell_t;

typedef struct {
    ou_cell_t c[OU_MAX_CELLS];
    int       n;
} ou_matrix_t;

/* What ou_plan_build() is asked for. @dirs / @regimes / @passes are ORDERED
 * lists of the enum values the run wants; a value repeated is refused. */
typedef struct {
    ou_dir_t     dirs[OU_DIR_N];      int ndir;
    ou_regime_t  regimes[OU_REG_N];   int nreg;
    ou_pass_t    passes[OU_PASS_N];   int npass;
    const ou_ladder_t *ladder;
    int          reps;
    uint64_t     seed;
} ou_plan_req_t;

/* Expand the matrix. THE FOUR PROPERTIES THIS GUARANTEES, each of which a
 * hand-written loop got wrong at least once in this repo's history:
 *
 *   1. `off` RUNS ONE RUNG. Its rate axis does not exist -- parked pressure
 *      is parked pressure -- and repeating it once per rung would put N
 *      copies of the same measurement into every fit as if they were
 *      independent x points.
 *   2. gdir AND hitme ARE ADJACENT and share the rep, direction, rate and
 *      pass. `exposed_gdir_ns` is their difference, so anything that drifts
 *      between them (uncore frequency, ambient, the pressure pool's own age)
 *      lands directly in the headline number.
 *   3. rep IS OUTERMOST and DIRECTION ROTATES with it (a balanced Latin
 *      order), so a monotone drift over the campaign cannot masquerade as a
 *      direction effect.
 *   4. THE SAME SEED GIVES THE SAME ORDER. The rate order inside a direction
 *      block is shuffled, and a run that cannot be replayed is not a run.
 *
 * Returns the cell count, or -1 with a message in @why (may be NULL). */
int ou_plan_build(const ou_plan_req_t *req, ou_matrix_t *out,
                  char *why, size_t nwhy);

/* The index of the cell @i is paired with for `exposed_gdir_ns` -- the one
 * with the same (rep, dir, rate, pass) and the OTHER regime -- or -1 when the
 * matrix does not carry it (a single-regime run, or a truncated campaign).
 * PURE, and the reducer's C-side mirror. */
int ou_plan_pair_of(const ou_matrix_t *m, int i);

/* ---- gates (ds section 5.3) --------------------------------------------- */
enum {
    OU_G_TOPO          = 1u << 0,   /* placement, roles, first-CPU exclusion */
    OU_G_GDIR          = 1u << 1,   /* gdir cell really misses HitMe         */
    OU_G_HITME         = 1u << 2,   /* hitme cell really hits it             */
    OU_G_SNOOP         = 1u << 3,   /* snoop still ~1/op in BOTH regimes     */
    OU_G_OSB_ISOLATION = 1u << 4,   /* pressure alone makes no LOCAL_READ    */
    OU_G_PRESS_MEMORY  = 1u << 5,   /* the cold read really reached memory   */
    OU_G_PRESS_DIR     = 1u << 6,   /* it went the direction it is named for */
    OU_G_UPI_BOX       = 1u << 7,   /* 3 boxes x 2 sockets, no dead fd       */
    OU_G_RATE_MATCH    = 1u << 8,   /* loaded vs pressure-only comparable    */
    OU_G_DATA          = 1u << 9,   /* patterns, completions, no overrun     */
    OU_G_FREQ          = 1u << 10,  /* one frequency mode across the bracket */
    OU_G_PASS_MATCH    = 1u << 11   /* O and Q measured the same machine     */
};
#define OU_G_N        12
#define OU_G_ALL_MASK ((1u << OU_G_N) - 1u)

const char *ou_gate_name(int bit_index);

/* Which gates a row must pass to be admitted. A regime-specific oracle is
 * required only of its own regime (G_GDIR of a gdir row, G_HITME of a hitme
 * row); an `off` row is not asked to prove a pressure direction it does not
 * drive, and a parked row is not asked to match a rate it does not have. */
uint32_t ou_required_gates(ou_regime_t reg, ou_dir_t dir, int parked);

/* "press_memory,rate_match" -- the FAILED gates of @passed against @required.
 * Empty string when nothing failed. Returns @buf. */
char *ou_gates_failed_str(uint32_t passed, uint32_t required,
                          char *buf, size_t n);

/* The per-gate mask string written to gate_bits: index i is gate bit i,
 * '1' pass / '0' fail / '-' not required for this row. A reducer can then
 * tell "failed" from "never applied" without re-deriving ou_required_gates. */
char *ou_gate_mask_str(uint32_t passed, uint32_t required, char *buf, size_t n);

/* 1 iff every REQUIRED gate passed. */
int ou_admitted(uint32_t passed, uint32_t required);

/* ---- window arithmetic (ds section 5.2) --------------------------------- */

/* loaded - mean(pressure_only before, after). The two brackets must be
 * DURATION MATCHED by the caller; this function only does the arithmetic.
 *
 * A NET BELOW -@noise IS A REJECT, NOT A CLAMP. @ok (may be NULL) receives 0
 * in that case and the value is returned UNCHANGED, so the row can carry the
 * negative number as evidence that the subtraction was invalid. Clamping to
 * zero would spell "the probe contributed nothing", which is a measurement
 * claim this function is in no position to make. */
double ou_net_event(double loaded, double press_a, double press_b,
                    double noise, int *ok);

/* Linear interpolation of the two bracketing solo latencies at the loaded
 * window's midpoint: both present -> mean, one present -> that one, neither
 * -> -1. A negative input means "not measured". */
double ou_solo_interp(double before_ns, double after_ns);

/* delta_gdir - delta_hitme. @ok (may be NULL) receives 0 when either input is
 * missing (negative sentinel), because a difference against a missing arm is
 * not a small number -- it is no number. */
double ou_exposed_gdir(double delta_gdir, double delta_hitme, int *ok);

/* Achieved-rate matching for G_RATE_MATCH: 1 iff @a and @b agree within
 * @tol as a fraction of their mean. Two zeros MATCH (a parked cell), a zero
 * against a nonzero does not. */
int ou_rate_match(double a, double b, double tol);

/* ---- the bimodal detector (ds section 5.2, H4) -------------------------- */

/* At an intermediate p_osb the latency distribution is a MIXTURE of the
 * OSB-taken and OSB-gated paths, and a moving p50 would report a population
 * that never exists -- every access equally slower -- instead of two
 * populations with a shifting weight. This finds the two modes.
 *
 * @v must be SORTED ascending. The split is the index maximising Otsu's
 * between-class variance. An Otsu split ALWAYS exists, so the split itself
 * proves nothing; `bimodal` is set only when all THREE of these hold, and
 * each one rules out a different way of finding two modes in one population:
 *
 *   separation  the class means are more than @sep_k pooled within-class
 *               standard deviations apart. Rules out a split of one narrow
 *               population, where any cut looks "well separated" relative to
 *               a tiny spread.
 *   minority    the smaller class holds at least @min_frac of the samples.
 *               Rules out a heavy tail: one far outlier is not a mode.
 *   EMPTY GAP   the distance between the two samples STRADDLING the split is
 *               at least OU_MODE_GAP_FRAC of the mode separation -- i.e.
 *               there is genuinely nothing in between. This is the condition
 *               that matches what a real mixture looks like on this rig (two
 *               tight clusters with a vacant band between them) and it is the
 *               one that survives a growing sample count: a unimodal sample's
 *               adjacent gaps SHRINK as n grows, a real empty band does not.
 *
 * Returns 0 and fills @out; -1 on n < 4 or a bad argument. */
#define OU_MODE_GAP_FRAC 0.25
typedef struct {
    int    bimodal;
    double mode_lo_ns, mode_hi_ns;
    double mode_lo_frac;    /* share of samples in the LOW mode             */
    double separation;      /* (hi - lo) / pooled sd; the detector's score  */
    double gap_frac;        /* the straddling gap / (hi - lo)               */
} ou_modes_t;

int ou_modes(const double *v_sorted, size_t n, double sep_k, double min_frac,
             ou_modes_t *out);

/* ---- the frozen result.csv schema (ds section 7) ------------------------ */

/* SCHEMA v2. Every UPI column now says whether it is the REQUEST side or the
 * returned-DATA side, because the two are opposite sockets (ou_pmon.h). The
 * `data` columns also changed WHICH SOCKET they read -- v1's
 * `fwd_txl_all_data_s` was S1's Tx, v2's `fwd_data_txl_all_data_s` is S0's --
 * so a reducer that merely renamed v1 headers would produce a plausible file
 * pointing the wrong way. That is the reason for the version refusal above,
 * and the reason `pressure_chas` became TWO columns: the two pools are
 * sieved on different sides (`rev` on the home CHA, `fwd` on the
 * requester-side proxy CHA), so one shared string cannot describe both. */
#define OU_CSV_HEADER \
"schema_version,run_id,rep,order_idx,pass,logical_cell_id," \
"probe_regime,pressure_dir,rate_level,home_socket,home_cha,fwd_home_chas,rev_home_chas," \
"probe_cpu,probe_holder_cpus,fwd_reader_cpus,rev_reader_cpus," \
"probe_ops,pressure_fwd_ops,pressure_rev_ops,window_ns," \
"solo_before_p50_ns,loaded_p50_ns,solo_after_p50_ns,loaded_p25_ns,loaded_p75_ns,loaded_p95_ns," \
"delta_latency_ns,bimodal,mode_lo_ns,mode_hi_ns,mode_lo_frac," \
"osb_local_read_per_op,snoops_local_per_op,dir_lookup_snp_per_op,hitme_hit_per_op," \
"osb_off_pwr_per_op,snoops_bcst_local_per_op,snoops_direct_local_per_op," \
"fwd_read_gib_s,rev_read_gib_s,fwd_data_txl_all_data_s,rev_data_txl_all_data_s," \
"fwd_req_txl_non_data_s,rev_req_txl_non_data_s,fwd_req_txq_inserts_s,rev_req_txq_inserts_s," \
"fwd_req_txq_occ_per_clk,rev_req_txq_occ_per_clk,s1_txl0p_frac,s0_txl0p_frac," \
"s1_imc_rd_per_press_op,s1_imc_wr_per_press_op,s0_imc_rd_per_press_op,s0_imc_wr_per_press_op," \
"upi_link_count,upi_max_link_share,hot_floor_ns,aperf_mperf,mismatches,gate_bits,rc"

/* 62, not 61: `pressure_chas` split into `fwd_home_chas` + `rev_home_chas`.
 * The header test recomputes this from OU_CSV_HEADER -- do not trust a
 * hand count, including this comment. */
#define OU_CSV_NCOL 62

/* One result.csv row. A double field set to OU_NA is written EMPTY, not 0 --
 * "this pass did not carry that counter" and "the counter read zero" are
 * different facts and a fit must be able to tell them apart. */
#define OU_NA (-1.0e300)

typedef struct {
    const char *run_id;
    int         rep, order_idx;
    ou_pass_t   pass;
    const char *logical_cell_id;

    ou_regime_t regime;
    ou_dir_t    dir;
    const char *rate_level;
    int         home_socket, home_cha;
    /* The two pool sieves, and they are judged on DIFFERENT SIDES: `rev` on
     * the node-1 line's HOME CHA, `fwd` on the node-0 line's REQUESTER-SIDE
     * (S1) proxy CHA. One field for both would have to lie about one of
     * them. */
    const char *fwd_home_chas;
    const char *rev_home_chas;

    int         probe_cpu;
    const char *probe_holder_cpus;
    const char *fwd_reader_cpus;
    const char *rev_reader_cpus;

    uint64_t    probe_ops, pressure_fwd_ops, pressure_rev_ops;
    uint64_t    window_ns;

    double      solo_before_p50_ns, loaded_p50_ns, solo_after_p50_ns;
    double      loaded_p25_ns, loaded_p75_ns, loaded_p95_ns;
    double      delta_latency_ns;
    int         bimodal;
    double      mode_lo_ns, mode_hi_ns, mode_lo_frac;

    double      osb_local_read_per_op, snoops_local_per_op;
    double      dir_lookup_snp_per_op, hitme_hit_per_op;
    double      osb_off_pwr_per_op;
    double      snoops_bcst_local_per_op, snoops_direct_local_per_op;

    double      fwd_read_gib_s, rev_read_gib_s;
    /* RETURNED-DATA side: read at the TARGET memory's socket (fwd -> S0,
     * rev -> S1). This is the x axis. */
    double      fwd_data_txl_all_data_s, rev_data_txl_all_data_s;
    /* REQUEST side: read at the READER's socket (fwd -> S1, rev -> S0). */
    double      fwd_req_txl_non_data_s, rev_req_txl_non_data_s;
    double      fwd_req_txq_inserts_s,  rev_req_txq_inserts_s;
    double      fwd_req_txq_occ_per_clk, rev_req_txq_occ_per_clk;
    double      s1_txl0p_frac, s0_txl0p_frac;

    double      s1_imc_rd_per_press_op, s1_imc_wr_per_press_op;
    double      s0_imc_rd_per_press_op, s0_imc_wr_per_press_op;

    int         upi_link_count;
    double      upi_max_link_share;
    double      hot_floor_ns, aperf_mperf;
    uint64_t    mismatches;

    uint32_t    gates_passed, gates_required;
    int         rc;
} ou_row_t;

/* Fill @r with the "nothing measured" state: every double OU_NA, every count
 * 0, every string "". A writer then sets only what its window produced, and a
 * field it forgot appears EMPTY instead of as a plausible zero. */
void ou_row_init(ou_row_t *r);

void ou_csv_header(FILE *f);
void ou_csv_row(FILE *f, const ou_row_t *r);

/* Commas + 1 in @line, for the schema test and a reducer's load-time check. */
int ou_csv_ncol(const char *line);

#endif /* __OU_PLAN_H__ */
