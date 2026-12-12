/**
 * File: src/experiments/rsf_ws_bwlat/rswb_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md §2, §3.1-3.4,
 *   §4.2, §4.4, §5.4, §7.  Execution plan:
 *   doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md Task 2.
 *
 *   THE VOCABULARY, THE LADDERS, THE SHARD/PERMUTATION/PACING ARITHMETIC, THE
 *   GATES AND THE FROZEN CSV SCHEMA. Everything in this experiment that is a
 *   DECISION rather than a measurement, in one pure file, so tests/unit can
 *   drive all of it with no root, no PMU and no hugepages.
 *
 *   WHY THE PERMUTATION AND PACING MATH LIVE HERE AND NOT IN rswb_worker.c.
 *   ds §8 lists "permutation, sharding, pacing, sampling, coverage" as
 *   rswb_worker's job, and in the same table asks tests/unit/rswb_plan_test.c
 *   to cover "shard, permutation coverage, pacing math". Only one arrangement
 *   satisfies both: the PURE ARITHMETIC lives here and rswb_worker.c CALLS it.
 *   There must never be a second shard or permutation expression in the
 *   worker -- two expressions for one walk is how a coverage proof stops
 *   proving anything about the walk that actually ran.
 *
 *   A SET GATE BIT MEANS THE GATE FAILED. Same convention as db_plan.h,
 *   gd_plan.h and hi_plan.h; a clean cell writes gate_mask = 0.
 *
 *   TWO ADMISSION VERDICTS, NEVER ONE BOOLEAN (ds §5.4). `counter_blind`
 *   means "this counter cannot explain the cell", not "the cell is invalid":
 *   a latency/bandwidth point stays usable when its uncore witness is drowned
 *   in ambient. rswb_perf_admitted() and rswb_counter_admitted() are the two
 *   answers and they are deliberately different functions.
 *
 *   THE SCHEMA IS FROZEN AT VERSION 1. RSWB_CSV_HEADER opens with ds §7's
 *   column list, verbatim and in ds order; the columns after `reject_reason`
 *   are this implementation's additions, which ds §7 permits ("允许尾部追
 *   加"). Renaming, reordering or re-using a column is a schema bump, not an
 *   edit -- python/experiments/rsf_ws_bwlat/reduce.py mirrors both.
 */

#ifndef RSWB_PLAN_H
#define RSWB_PLAN_H

#include <stddef.h>
#include <stdint.h>

/* Schema 4 is the 2026-08-29 queue-load patch
 * (doc/specs/2026-08-29-rsf-ws-bwlat-queue-load-update-ds.zh.md §6): the
 * `B-relative` arm's eight tail columns. Schema 3 rows and schema 4 rows may
 * NOT be mixed into one median -- the reducer refuses a mixture outright.
 *
 * Schema 6 is the 2026-09-11 fixed-rate rerun
 * (doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §7.2): `mode` gains the
 * value `fixed` and three tail columns are appended. There is NO schema 5 for
 * result.csv; the number follows the spec, and the BR figure's
 * relative_load.csv carries a schema 5 of its own, which is a different file. */
#define RSWB_SCHEMA_VERSION 6

#define RSWB_LINE           64u
/* ds §3.2: the allocation is a FIXED 32 MB maximum buffer for every path and
 * every working set. `MB` is 2^20 throughout so the x axis meets the old
 * figures' values point for point (ds §2 closing note). */
#define RSWB_MAX_ALLOC_MB   32
#define RSWB_MAX_ALLOC_B    ((size_t)RSWB_MAX_ALLOC_MB << 20)
#define RSWB_MAX_ALLOC_LINES ((long)(RSWB_MAX_ALLOC_B / RSWB_LINE))

/* ds §3.5: the write worker stores at line offset 32. Offset 0 is reserved
 * for read-chain / debug metadata and must never be the store target. */
#define RSWB_STORE_OFF      32u

#define RSWB_MAX_WORKERS    64

/* ---- the four paths (ds §3.1) ------------------------------------------- */

typedef enum {
    RSWB_PATH_S0_S0DRAM = 0,   /* RS->RS DRAM   S0 cores, node-0 DRAM       */
    RSWB_PATH_S0_S1DRAM = 1,   /* RS->LS DRAM   S0 cores, node-1 DRAM       */
    RSWB_PATH_S0_HDM    = 2,   /* RS->HDM       S0 cores, HDM node -- TREAT */
    RSWB_PATH_S1_HDM    = 3,   /* LS->HDM       S1 cores, HDM node          */
    RSWB_PATH_N         = 4
} rswb_path_t;

/* TWO NAMESPACES, ds §2, AND THEY NEVER MIX. rswb_path_id() is the CLI/CSV
 * token ("s0_hdm"); rswb_path_label() is the figure/prose label ("RS->HDM").
 * A display name must never reach a CSV column and a machine token must never
 * reach a legend. */
const char *rswb_path_id(rswb_path_t p);
const char *rswb_path_label(rswb_path_t p);
/* Case-insensitive parse of the four ids. Returns 0 / -1. The predecessor
 * study's tokens ("Cross-Socket", "Same-Socket") must FAIL here: they mean
 * something else entirely and two CSVs that both accept them would merge by
 * accident (ds header, "旧四条线不得冒充本文四条 path"). */
int         rswb_path_parse(const char *s, rswb_path_t *out);
/* 0,0,0,1 -- the socket whose physical cores issue the working-set traffic. */
int         rswb_path_requester_socket(rswb_path_t p);
/* "dram" / "hdm" -- the CSV `target_kind` value. */
const char *rswb_path_target_kind(rswb_path_t p);
/* 1 for s0_hdm ONLY. The other three are controls, and a run that treats a
 * control as a treatment has no discriminator left. */
int         rswb_path_is_treatment(rswb_path_t p);

/* ---- op / pattern / mode ------------------------------------------------ */

typedef enum { RSWB_OP_READ = 0, RSWB_OP_WRITE = 1, RSWB_OP_N = 2 } rswb_op_t;

/* ds §3.4: `permute` is the ONLY formal pattern. `sequential` exists so the
 * optional three-anchor control after the formal campaign can be run with the
 * same binary; it may never enter a main-line median. */
typedef enum { RSWB_PAT_PERMUTE = 0, RSWB_PAT_SEQUENTIAL = 1,
               RSWB_PAT_N = 2 } rswb_pat_t;

typedef enum {
    RSWB_MODE_LOWRATE = 0,   /* sweep A: the selected absolute lowrate       */
    RSWB_MODE_UNPACED = 1,   /* sweep C-diag: throttle off, no credit        */
    RSWB_MODE_QUEUE   = 2,   /* sweep B: the offered-load ladder             */
    RSWB_MODE_PILOT   = 3,   /* Phase 0                                      */
    /* ds rev 2 §4.4: no external target rate, but a worker may not lead the
     * pool's slowest by more than `epoch_lead_max` epoch groups. THIS is the
     * published bandwidth workload; RSWB_MODE_UNPACED survives as the
     * mechanism diagnostic that shows the split. */
    RSWB_MODE_BALANCED = 4,
    /* Spec 2026-09-11 fixed-rate-ws-rerun §3.2: `lowrate`'s machinery (the
     * per-issue pacer, sampling on) at an ABSOLUTE rate the user gives with
     * --fixed-ops-s, and ONE cell publishes both the latency and the
     * bandwidth. Paced, so it is progress-bounded and never `unpaced`. */
    RSWB_MODE_FIXED   = 5,
    RSWB_MODE_N       = 6
} rswb_mode_t;

/* 1 for the two modes that run with no external rate target. Both write
 * `unpaced = 1` in the CSV, and neither is judged against a target ratio. */
int rswb_mode_is_unpaced(rswb_mode_t m);
/* 1 when this mode's progress is BOUNDED -- by a pacer (lowrate/queue/pilot)
 * or by the epoch-lead credit (balanced). Only a bounded-progress cell can be
 * `uniform_perf_admitted`: in a free-running pool a fast shard is walked tens
 * of times more often than a slow one, and `sum(ops)` then measures the
 * survivors' reuse rather than the working set's sweep rate. */
int rswb_mode_progress_bounded(rswb_mode_t m);
/* 1 when this mode requires the serialized sampler, so G_SAMPLE applies.
 * ds rev 2 §3.5: bandwidth cells run `sampling=off` -- the fixed sample
 * worker is always the pool's slowest and it is the DENOMINATOR of the
 * balance ratio, so leaving it on makes the instrument set its own gate. */
int rswb_mode_needs_sampling(rswb_mode_t m);

const char *rswb_op_name(rswb_op_t o);
int         rswb_op_parse(const char *s, rswb_op_t *out);
const char *rswb_pat_name(rswb_pat_t p);
int         rswb_pat_parse(const char *s, rswb_pat_t *out);
const char *rswb_mode_name(rswb_mode_t m);
int         rswb_mode_parse(const char *s, rswb_mode_t *out);

/* ---- the working-set ladder (ds §3.2) ----------------------------------- */

#define RSWB_NWS 13
extern const int RSWB_WS_MB[RSWB_NWS];          /* 1,2,4,8,12,14,...,28,32  */

#define RSWB_NQ_ANCHOR 3
extern const int RSWB_Q_WS_MB[RSWB_NQ_ANCHOR];  /* 12 below / 20 knee / 28 above */

/* ds §4.2's six queue rows: three s0_hdm anchors plus three 28 MB controls.
 * The controls deliberately do NOT re-sweep 12/20 MB -- sweeps A and C have
 * already answered whether they cross on the working-set axis. */
#define RSWB_NQROW 6
typedef struct { rswb_path_t path; int ws_mb; } rswb_qrow_t;
extern const rswb_qrow_t RSWB_QROW[RSWB_NQROW];

/* ds §4.2's nine fractions of reference_ceiling(op). The unpaced cell is not
 * one of them: it is measured once per queue row, separately. */
#define RSWB_NTARGET 9
extern const double RSWB_TARGET_FRAC[RSWB_NTARGET];
/* A target of this value means "no throttle". Negative so it can never
 * collide with a real ops/s. */
#define RSWB_UNPACED_TARGET (-1.0)

/* Bytes of one ladder point; 0 for a value that is not on the ladder. The
 * conversion is N * 2^20, never 10^6 (ds §2). PURE. */
size_t rswb_ws_bytes(int ws_mb);
/* Index of @ws_mb on the ladder, or -1. PURE. */
int    rswb_ws_index(int ws_mb);
/* ds §4.4: ws in {14,16,18,20,22,24} gets @dense_reps, everything else
 * @base_reps. Fixed in advance, NOT added after seeing the curve. PURE. */
int    rswb_ws_reps(int ws_mb, int base_reps, int dense_reps);

/* ds §4.2: ONE absolute ops/s ladder shared by all six queue rows, derived
 * from reference_ceiling(op) = min(unpaced achieved over the six rows).
 * Binning each row against its own ceiling is what made the predecessor's
 * curves incomparable. @out receives RSWB_NTARGET values in Mops/s, the same
 * unit as @ceiling_mops. Returns 0, or -1 when @ceiling_mops is not finite
 * and positive. PURE. */
int    rswb_target_ladder(double ceiling_mops, double *out);

/* ---- B-relative: the per-row normalized ladder (patch §3.2) -------------- */

/* THE SECOND QUEUE ARM, AND IT ANSWERS A DIFFERENT QUESTION.
 *
 * `B-common` above bins all six rows against ONE absolute ops/s ladder taken
 * from the MINIMUM ceiling. That is the right instrument for choosing sweep
 * A's `selected_lowrate` -- one rate all four paths can reach -- and the wrong
 * one for H4: measured 2026-08-29, the common ladder drives s0_hdm@28MB to
 * 87 % of its own ceiling and s0_hdm@12MB to 2.2 %, so "12 MB does not
 * inflate" is true BY CONSTRUCTION of the ladder rather than by the machine.
 *
 * `B-relative` gives every queue row its OWN ceiling and its own ladder, so a
 * rung means "this fraction of THIS row's saturation". The two arms are named
 * apart in `queue_arm` and are never merged. */
#define RSWB_NRTARGET 10
extern const double RSWB_REL_FRAC[RSWB_NRTARGET];
/* The rung index of the per-row unpaced endpoint. The relative order is a
 * permutation of [0, RSWB_NRUNG), so the unpaced cell is NOT permanently last
 * (patch §3.2). */
#define RSWB_NRUNG (RSWB_NRTARGET + 1)
#define RSWB_RUNG_UNPACED RSWB_NRTARGET

/* @own_ceiling_mops's ten fractions, in Mops/s. Returns 0, or -1 when the
 * ceiling is not finite and positive. Never takes a minimum over rows -- that
 * is `rswb_target_ladder`'s job and the two must not be confused. PURE. */
int    rswb_relative_ladder(double own_ceiling_mops, double *out);

/* ---- B-relative: the per-row ceiling calibration (patch §3.1) ------------ */

typedef struct {
    int         n;               /* admitted values that entered the median  */
    double      median;          /* own_ceiling_mops                          */
    double      q1, q3, iqr;
    double      iqr_over_median;
    int         ok;              /* 1 = this row may run its relative ladder */
    const char *reason;          /* "" when ok                               */
} rswb_ceiling_t;

/**
 * rswb_ceiling_calibrate - own_ceiling_mops from the calibration cells.
 *
 * @v:            `uniform_progress_mops` of the UNIFORM-ADMITTED calibration
 *                cells only. The caller filters; this function does not know
 *                about gates.
 * @min_n:        fewest admitted values that may produce a ceiling (3).
 * @iqr_frac_max: ceiling on IQR/median (0.05).
 *
 * The quartiles come from plat_dist_dbl() -- L0's single rounded-rank
 * percentile, NOT a tenth private one -- and reduce.py mirrors that rule in
 * `_pctile_sorted`, so the C and the Python compute the SAME ceiling from the
 * same values. (It is deliberately not the interpolating rule reduce.py's
 * `_iqr` uses for the frozen B-common lowrate selection; that statistic is
 * frozen and must not move.) A run whose row fails this must not start its
 * relative ladder at all: every `target_fraction` on that row would be a
 * fraction of a number the machine did not hold still.
 *
 * Returns 0 when @out->ok, -1 otherwise. @out is always filled. PURE.
 */
int    rswb_ceiling_calibrate(const double *v, int n, int min_n,
                              double iqr_frac_max, rswb_ceiling_t *out);

/* ---- shard split (ds §3.3) ---------------------------------------------- */

typedef struct {
    long first;   /* first ACTIVE-window line index this worker owns        */
    long n;       /* line count                                             */
} rswb_shard_t;

/* Split @total active lines over @nworker disjoint shards covering exactly
 * [0, @total). The remainder goes to the LOW ids, so sizes differ by at most
 * one line and the split is reproducible from (total, nworker) alone.
 * Returns @nworker, or -1 on a bad argument or @max < @nworker. PURE. */
int    rswb_shard_split(long total, int nworker, rswb_shard_t *out, int max);
/* G_SHARD's arithmetic half: 1 iff the shards are line-disjoint AND their
 * union is exactly [0, @total). A single missing line must fail this -- a
 * hole is the one failure mode that changes the working set on the x axis
 * while every other witness still looks clean. PURE. */
int    rswb_shard_ok(const rswb_shard_t *s, int n, long total);
/* Largest shard in bytes -- the value G_SHARD compares against
 * l2_shard_frac * discovered L2. PURE. */
size_t rswb_shard_max_bytes(const rswb_shard_t *s, int n);
/* ds §3.3 rule 1: the smallest worker_count for which the largest per-worker
 * shard of a @max_alloc_bytes working set still fits in @frac * @l2_bytes.
 * Returns -1 on a bad argument. On this rig (32 MiB, 2 MiB L2, 0.75) it is
 * 22, and the unit test pins that. PURE. */
int    rswb_min_worker_count(size_t max_alloc_bytes, size_t l2_bytes,
                             double frac);

/* ---- the affine permutation (ds §3.4) ----------------------------------- */

/* splitmix64's finalizer. Exposed so no fifth copy of it appears in this
 * tree, and so a seed derivation can be reproduced in the reducer. PURE. */
uint64_t rswb_mix64(uint64_t x);

/* Greatest common divisor. Exposed only because the unit test asserts
 * gcd(a, n) == 1 on the value rswb_perm_a() returns. PURE. */
long rswb_gcd(long a, long b);

/* The multiplier: coprime to @n, drawn from @seed and biased into
 * [n/4, 3n/4) so the walk does not degenerate into a small stride. Returns 1
 * when n <= 2. Deterministic in (@n, @seed). PURE. */
long rswb_perm_a(long n, uint64_t seed);
/* The offset, in [0, n). Deterministic in (@n, @seed). PURE. */
long rswb_perm_b(long n, uint64_t seed);
/* The i-th index of the permutation: (a*i + b) mod n.
 * OVERFLOW MATTERS HERE. At the top of the ladder a shard can hold ~2^19
 * lines, so a * i reaches ~2^38 -- past a 32-bit product and past the exact
 * range of a float. The multiply is done in unsigned 64-bit. PURE. */
long rswb_perm_at(long a, long b, long n, long i);

/**
 * rswb_perm_next - the SAME sequence, stepped incrementally.
 *
 * idx_{i+1} = (idx_i + a) mod n, and because both idx_i and a are below n the
 * modulo is one conditional subtract. rswb_perm_at() stays the DEFINITION;
 * this is what the worker actually walks, and the unit test proves the two
 * agree for every i.
 *
 * IT EXISTS BECAUSE rswb_perm_at() IS TOO EXPENSIVE TO PUT IN THE INNER LOOP.
 * It costs two 64-bit modulos, ~40-80 cycles, and on 2026-08-28 that made the
 * walk COMPUTE-bound rather than memory-bound: an L2-resident 571 KB shard
 * measured 19.5 ns per operation, so the "achieved bandwidth" at the small end
 * of the ladder was the index arithmetic and not the memory system, and every
 * paced target above ~8 Mops/worker was unreachable for the same reason.
 *
 * @cur must be the previous index (start the epoch at b, which is the i = 0
 * value). PURE.
 */
static inline long rswb_perm_next(long cur, long a, long n)
{
    const long v = cur + a;
    return (v >= n) ? v - n : v;
}
/* FULL coverage proof: 1 iff i -> rswb_perm_at(a, b, n, i) over i in [0, n)
 * hits every index exactly once. @scratch must hold at least (n + 7) / 8
 * bytes and is clobbered. O(n) -- for the unit test and for Phase 0's
 * G_COVERAGE certificate, NOT for every cell. PURE. */
int  rswb_perm_verify(long a, long b, long n, unsigned char *scratch);

/* ---- pacing arithmetic (ds §4.2) ---------------------------------------- */

/* TSC ticks one @batch-line token should occupy, for a POOL target of
 * @pool_ops_s spread over @nworker workers at @tsc_per_ns ticks/ns.
 * Returns 0.0 for an unpaced or invalid request, which the worker reads as
 * "no throttle" -- so an unpaced window needs no separate code path. PURE. */
double   rswb_pace_ticks(double pool_ops_s, int nworker, int batch,
                         double tsc_per_ns);
/* @ticks in the q16 fixed-point form the worker's deadline uses. The deadline
 * cannot be a double: this box has been up for weeks, so a TSC value is
 * already ~1e16 ticks and a 53-bit mantissa would quantise a 50 ns token to
 * nothing. Returns 0 when @ticks is 0 or not finite. PURE. */
uint64_t rswb_pace_q16(double ticks);

/* ---- the write payload codec (ds §3.5, §9.4) ---------------------------- */

/* A 16-bit tag so cleanup can tell this experiment's store from whatever the
 * page held before. "rSF Bwlat". */
#define RSWB_WR_MAGIC 0x5F8Bu

/* magic:16 | worker:8 | epoch:24 | idx_low:16. The epoch is carried so a
 * cleanup pass can see WHICH round last wrote the line; only magic, worker
 * and the low 16 bits of the index are VERIFIED, because the last epoch to
 * touch a given line is not known from outside the worker. PURE. */
uint64_t rswb_payload(int worker, uint32_t epoch, long idx);
/* 1 iff @v carries this experiment's magic, @worker, and @idx's low 16 bits.
 * Tampering with any of the three must fail it. PURE. */
int      rswb_payload_ok(uint64_t v, int worker, long idx);

/* ---- gate bits (ds §5.4) ------------------------------------------------ */

#define RSWB_G_TOPOLOGY   0x00001u  /* socket/node/HDM vs path_id; SMT idle  */
#define RSWB_G_PAGE       0x00002u  /* 2M pages, node verify, mlock, PA proof*/
#define RSWB_G_DISJOINT   0x00004u  /* measured / reset / metadata PA overlap*/
#define RSWB_G_SHARD      0x00008u  /* disjoint, exact cover, <= frac * L2   */
#define RSWB_G_COVERAGE   0x00010u  /* one op per active line per epoch      */
#define RSWB_G_PREFETCH   0x00020u  /* MSR 0x1a4 in the requested off state  */
#define RSWB_G_FREQ       0x00040u  /* core ramp + uncore pin                */
#define RSWB_G_RESET      0x00080u  /* reset ran, and NOT inside WORK        */
#define RSWB_G_STEADY     0x00100u  /* warm epochs + stationarity + >= 8 meas*/
#define RSWB_G_RATE       0x00200u  /* achieved/target band; 100 ms bin CV   */
#define RSWB_G_SAMPLE     0x00400u  /* >= 8192 raw samples                   */
#define RSWB_G_PMON       0x00800u  /* clockticks zero / illegal delta       */
#define RSWB_G_PASS_MATCH 0x01000u  /* replay vs primary within 5%           */
#define RSWB_G_AMBIENT    0x02000u  /* an event's IDLE > 20% of its WORK     */
#define RSWB_G_RECOVERY   0x04000u  /* workers stopped, write cleanup proved */
/* ds rev 2 §5.4. THE POOL DISTRIBUTION, AND IT IS NOT CONTAMINATION.
 * Before rev 2 an unbalanced pool set G_TOPOLOGY, which made a measured
 * capacity effect indistinguishable from a co-tenant -- and cost the read
 * campaign every repetition at 16, 18 and 22 MB. The two are now separate
 * bits with separate names, and only G_TOPOLOGY means "do not trust this
 * cell". */
#define RSWB_G_POOL_SPLIT 0x08000u  /* fast/slow worker split; see above    */
/* 2026-08-29 patch §4. G_RATE FOR THE `B-relative` ARM, AND IT DIFFERS IN ONE
 * PLACE THAT MATTERS: at or above the row's own ceiling, `achieved < target`
 * is the SATURATION DATUM this arm exists to measure, so it sets
 * `load_saturated` and NOT a gate. Under G_RATE the most important points on
 * the curve -- the ones at 0.95, 1.00, 1.05 and 1.15 of the ceiling -- would
 * be deleted for reaching the ceiling. A relative cell is judged by this bit
 * and never by RSWB_G_RATE; the two are never both applied. */
#define RSWB_G_QUEUE_RATE 0x10000u
#define RSWB_G_ALL        0x1ffffu

const char *rswb_gate_name(unsigned bit);

/* WHICH counter went blind (ds §5.4). A SEPARATE namespace from RSWB_G_*:
 * the two must never be OR'd together. `counter_blind` is a diagnosis of one
 * witness, RSWB_G_AMBIENT is the cell-level consequence of having any. */
#define RSWB_CB_S0_IPQ    0x01u
#define RSWB_CB_S1_SNOOP  0x02u
#define RSWB_CB_SF_EVICT  0x04u
#define RSWB_CB_S1_RRQ    0x08u
#define RSWB_CB_S1_WBQ    0x10u
#define RSWB_CB_REJECT    0x20u
#define RSWB_CB_ALL       0x3fu

const char *rswb_blind_name(unsigned bit);

/* ---- gate thresholds (ds §5.4) ------------------------------------------ */

typedef struct {
    double rate_lo, rate_hi;      /* achieved/target band     0.95 .. 1.05  */
    double rate_bin_cv;           /* 100 ms bin CV ceiling            0.05  */
    /* G_POOL_SPLIT's ceiling on max/min WORKER RATE, sampler excluded. Same
     * 1.25 as rev 1 used for G_TOPOLOGY -- the number did not change, the
     * gate it sets and the quantity it reads did. */
    double worker_balance;
    /* A worker whose rate is below this fraction of the pool median is
     * counted `slow`. 0.5. Only a classification for the diagnostic columns;
     * no gate reads it. */
    double slow_frac;
    double steady_rate_rel;       /* last two warm epochs' rate       0.05  */
    double steady_bi_rel;         /* last two warm epochs' BI/op      0.10  */
    int    steady_warm_epochs;    /* minimum warm epochs                 3  */
    int    measure_epochs_min;    /* complete epochs inside WORK         8  */
    long   sample_min;            /* raw samples                      8192  */
    double pass_match_rel;        /* replay vs primary                0.05  */
    double ambient_frac;          /* IDLE/WORK per event              0.20  */
    double turbo_floor_ns;        /* worst allowed ramp floor               */
    double l2_shard_frac;         /* max_shard / L2                   0.75  */
} rswb_thresh_t;

void rswb_thresh_default(rswb_thresh_t *t);

/* ---- the metrics the gates read ----------------------------------------- */

typedef struct {
    /* Construction facts, all decided before the window opens. 1 = OK. */
    int      topology_ok, page_ok, disjoint_ok, prefetch_ok, reset_ok;
    int      shard_ok, coverage_ok, recovery_ok, freq_ok;
    size_t   max_shard_bytes, l2_bytes;
    double   worst_ramp_ns;       /* worst pin_and_ramp floor over the pool */

    /* The window. */
    int      unpaced;             /* 1 -> the achieved/target ratio is NOT
                                   * judged; the bin CV still is (ds §5.4) */
    /* 2026-08-29 patch §4. 1 = this is a `B-relative` cell, so RSWB_G_RATE is
     * replaced by RSWB_G_QUEUE_RATE and @target_fraction decides which of the
     * two rate rules applies. 0 leaves every rate judgement exactly as
     * schema 3 made it. */
    int      queue_relative;
    double   target_fraction;     /* target_mops / own_ceiling_mops; NAN off */
    double   achieved_mops, target_mops, rate_bin_cv;
    /* ds rev 2 §4.4: the CV of the UNIFORM-PROGRESS 100 ms bins. This -- not
     * `rate_bin_cv`, which is the aggregate's -- is what G_RATE judges. Under
     * the epoch-lead credit a blocked worker contributes no operations, so the
     * aggregate is bursty by construction and gating on it fails a
     * credit-bounded window for doing exactly what the credit asks. NAN means
     * not measured, and then G_RATE falls back to the aggregate. */
    double   uniform_rate_bin_cv;
    double   pool_balance;        /* max/min worker ops; NAN = not measured */
    /* ds rev 2 §5.4. The same spread with the SAMPLE WORKER left out. It is
     * what G_POOL_SPLIT judges, because the sampler is a known slow outlier
     * and it sits in the ratio's denominator. NAN = not measured, which does
     * NOT set the gate. */
    double   balance_no_sampler;
    /* 1 when a pacer or the epoch-lead credit bounds this cell's progress.
     * Drives `uniform_perf_admitted`, never a gate bit. */
    int      progress_bounded;
    /* The worst epoch-group lead any worker reached, and the frozen credit it
     * was allowed. -1 / 0 when the cell ran no credit. A balanced cell whose
     * lead exceeded its credit did not honour the contract it publishes
     * under, so it sets G_POOL_SPLIT. */
    int      lead_worst, lead_max;
    /* 1 when this cell must carry the serialized sampler. When 0, a zero
     * sample_count is LEGAL and G_SAMPLE does not apply (ds rev 2 §3.5). */
    int      sampling_required;
    int      warm_epochs, measure_epochs;
    double   warm_rate_rel, warm_bi_rel;   /* |last two warm epochs| / mean */
    long     sample_count;

    /* PMON. @pmon_open == 0 means the counters were never opened, which is
     * G_PMON, not a silent zero. */
    int      pmon_open, delta_ok;
    double   clockticks_s0, clockticks_s1;
    unsigned blind;               /* RSWB_CB_* -- drives G_AMBIENT          */

    /* Matched replay vs this logical cell's primary pass. All zero on the
     * primary pass itself. */
    double   pass_rate_rel, pass_epoch_rel, pass_core_rel, pass_uncore_rel;

    unsigned inherited;           /* run-level bits, OR'd through unchanged */
} rswb_metrics_t;

/* Evaluate every cell-level gate. PURE. */
unsigned rswb_gates(const rswb_metrics_t *m, const rswb_thresh_t *t);

/* THE TWO VERDICTS, ds §5.4. perf_admitted tolerates G_PMON and G_AMBIENT --
 * a counter that cannot be explained does not invalidate a core-local latency
 * or bandwidth measurement. counter_admitted tolerates neither. Collapsing
 * them into one boolean is explicitly forbidden. PURE. */
int         rswb_perf_admitted(unsigned flags);
int         rswb_counter_admitted(unsigned flags);
/* ds rev 2 §5.4, THE BANDWIDTH/LATENCY PANEL'S ONLY SOURCE. perf-clean AND
 * the pool did not split AND @progress_bounded. Everything `perf_admitted`
 * tolerates it tolerates too, except the split itself. */
int         rswb_uniform_admitted(unsigned flags, int progress_bounded);
/* ds rev 2 §5.4, THE SPLIT DIAGNOSTIC'S SOURCE. Only the static and execution
 * gates. A cell that missed its rate band, its steady window or its sample
 * floor is still a trustworthy observation of how the pool DISTRIBUTED --
 * that is the datum the diagnostic reads. */
int         rswb_split_admitted(unsigned flags);

/* ---- the `B-relative` verdict (2026-08-29 patch §4) --------------------- */

/* THE FATAL SET, VERBATIM FROM THE PATCH. Note what is NOT in it: G_PMON,
 * G_AMBIENT and G_POOL_SPLIT are tolerated (a blind counter does not cost a
 * core latency point, and a pool split is a measured result carrying its own
 * marker on the figure), and RSWB_G_RATE is absent because a relative cell is
 * never judged by it. */
#define RSWB_QUEUE_LOAD_FATAL                                                  \
    (RSWB_G_TOPOLOGY | RSWB_G_PAGE | RSWB_G_DISJOINT | RSWB_G_SHARD |          \
     RSWB_G_COVERAGE | RSWB_G_PREFETCH | RSWB_G_FREQ | RSWB_G_RESET |          \
     RSWB_G_STEADY | RSWB_G_SAMPLE | RSWB_G_PASS_MATCH | RSWB_G_RECOVERY |     \
     RSWB_G_QUEUE_RATE)

/* THE `B-relative` MAIN FIGURE'S ONLY SOURCE. PURE. */
int         rswb_queue_load_admitted(unsigned flags);

/**
 * rswb_load_saturated - did this rung ask for more than the row could give?
 *
 * 1 iff the cell is paced, @m->target_fraction >= 0.95 and
 * achieved/target < 0.95 (patch §2). IT IS A RESULT, NOT A BAD CELL: the
 * throughput plateau panel is drawn FROM these points, and the figure marks
 * them with a hollow marker rather than dropping them.
 *
 * Reads @t->rate_lo for the 0.95 on both sides, so one threshold moves both.
 * PURE.
 */
int         rswb_load_saturated(const rswb_metrics_t *m,
                                const rswb_thresh_t *t);

/* The first failing gate's name for `reject_reason`; "" when @flags == 0. */
const char *rswb_reject_reason(unsigned flags);

/* ---- pool distribution and the two bandwidth metrics (ds rev 2 §7) ------ */

/**
 * rswb_uniform_progress_ops - operations of a UNIFORM sweep of the whole
 * working set.
 *
 *   min_i(ops_i / n_i) * active_lines
 *
 * `ops_i / n_i` is worker i's progress in WORKING-SET EPOCHS, fractional, so
 * the answer is not quantised to whole epochs the way `min_epochs * lines`
 * would be -- an 8-epoch window would carry up to a 12 % bias that way.
 * Taking the MINIMUM is the whole point: the working set has been swept once
 * only when its slowest shard has been.
 *
 * Contrast `sum_i(ops_i)`, which is a real work-conserving aggregate but
 * counts a fast survivor's tenth re-read of its own shard as progress over a
 * working set whose other half was barely touched.
 *
 * Returns 0.0 on a bad argument or an empty pool. PURE.
 */
double rswb_uniform_progress_ops(const uint64_t *ops, const long *nlines,
                                 int nw, long active_lines);

/* max/min over @ops, SKIPPING index @excl (pass -1 to skip nothing). Returns
 * NAN for fewer than two counted workers or a zero minimum. PURE. */
double rswb_balance_excl(const uint64_t *ops, int nw, int excl);

/* Per-worker service rate in ops/s: @ops[i] / @busy_ns[i]. A worker with no
 * busy time gets 0. @out holds @nw values. Returns 0 / -1. The rate is what
 * fast/slow classification reads -- NOT the raw op count, because under the
 * epoch-lead credit every worker ends the window with nearly the same op
 * count and the split shows up only in how long each one had to wait.
 * PURE. */
int rswb_worker_rates(const uint64_t *ops, const uint64_t *busy_ns, int nw,
                      uint64_t *out);

/* Count workers below @slow_frac * MAX(@rate) as slow, the rest as fast.
 * The reference is the FASTEST worker, not the median: where the split is
 * worst the median is itself inside the slow group, and half of it then
 * classifies nobody (measured at 18 MB, 2026-08-29 -- see rswb_plan.c).
 * Either out pointer may be NULL. Returns the pool MEDIAN rate -- the
 * distribution's centre, which is reported separately from the reference the
 * classification uses -- or 0 on a bad argument. PURE. */
uint64_t rswb_split_classify(const uint64_t *rate, int nw, double slow_frac,
                             int *fast, int *slow);

/* ---- the epoch-lead credit (ds rev 2 §4.4) ------------------------------ */

/* 1 iff a worker at epoch group @my must wait because it leads the pool
 * minimum @min by more than @lead_max groups. @lead_max <= 0 disables the
 * credit and always returns 0. PURE -- the worker calls this, and the unit
 * test drives it with no threads. */
int      rswb_credit_blocked(uint64_t my, uint64_t min, int lead_max);
/* Minimum of @n published group counters. Returns 0 for an empty pool.
 * PURE. */
uint64_t rswb_group_min(const uint64_t *g, int n);

/* ---- the frozen result.csv schema (ds §7) ------------------------------- */

/* ds §7's list, verbatim and in ds order, then this implementation's tail
 * additions. LIST-VALUED COLUMNS USE '|', NEVER ',': `worker_cpus` holds
 * "4|5|6|...". A comma there would silently widen every row by the worker
 * count and no field-count check downstream would survive it. */
#define RSWB_CSV_HEADER \
    "schema_version,run_id,logical_cell_id,pass_id,phase,mode,rep," \
    "op,pattern,path_id,requester_socket,target_kind,target_node," \
    "ws_bytes,ws_display_mb,max_alloc_bytes,page_policy,seed,epoch_seed," \
    "worker_count,sample_worker_cpu,worker_cpus,shard_count,max_shard_bytes," \
    "target_mops,unpaced,achieved_mops,achieved_line_gbps,rate_bin_cv," \
    "measure_ns,warm_epochs,measure_epochs,completed_ops,partial_epoch_ops," \
    "sample_count,sample_p25_ns,sample_p50_ns,sample_p75_ns,sample_p95_ns," \
    "sample_p99_ns,sample_mean_ns," \
    "s0_tor_ipq,s1_snoops_sent,s0_sf_evict,s1_sf_evict,s1_wbq," \
    "s0_ipq_tor_occ,s0_ipq_tor_ins,s0_ipq_rxc_occ,s0_ipq_rxc_ins," \
    "s1_rrq_tor_occ,s1_rrq_tor_ins,s0_ipq_tor_ns,s0_ipq_rxc_ns,s1_rrq_tor_ns," \
    "queue_reject_any,queue_retry_any," \
    "core_l1_per_op,core_l2_per_op,core_l3_per_op,core_miss_per_op," \
    "ambient_s0_ipq,ambient_s1_snoop,ambient_s1_rrq,ambient_s1_wbq," \
    "gate_mask,perf_admitted,counter_admitted,counter_blind,reject_reason," \
    "git_sha,host_id,boot_id,cell_seq,order_idx,batch_lines,sample_period_ops," \
    "uncore_ratio,msr_1a4,core_khz,target_ops_s,reference_ceiling_mops," \
    "lowrate_source,clockticks_s0,clockticks_s1,work_ns,idle_ns," \
    "warm_rate_rel,warm_bi_rel,ramp_worst_ns,l2_bytes,reset_lines," \
    "active_base_line,samples_capped,worker_balance," \
    /* --- ds rev 2 §7's frozen tail --- */ \
    "raw_aggregate_mops,raw_aggregate_line_gbps," \
    "uniform_progress_mops,uniform_progress_line_gbps," \
    "worker_rate_min,worker_rate_p10,worker_rate_p50," \
    "worker_rate_p90,worker_rate_max," \
    "fast_worker_count,slow_worker_count,worker_balance_no_sampler," \
    "uniform_perf_admitted,split_admitted,pool_split," \
    "epoch_group,epoch_lead_max,lead_worst,sampling,shard_rotate," \
    "uniform_rate_bin_cv," \
    /* --- schema 4: the 2026-08-29 queue-load patch §6 --- */ \
    "queue_arm,own_ceiling_mops,target_fraction,achieved_fraction," \
    "load_saturated,queue_load_admitted,sample_worker_index,s0_tor_ipq_per_s," \
    /* --- schema 6: the 2026-09-11 fixed-rate rerun §7.2 --- */ \
    "fixed_admitted,fixed_saturated,ceiling_ref_mops"

#define RSWB_CSV_NCOL 127

/* One field per column, in header order. Strings are BORROWED and must
 * outlive the rswb_row_fmt() call. A counter this pass did not program is
 * written EMPTY -- pass NAN -- so a reader can tell "never opened" from
 * "measured zero" (ds §7). */
typedef struct {
    /* --- ds §7's block --- */
    const char  *run_id, *logical_cell_id, *pass_id, *phase;
    rswb_mode_t  mode;
    int          rep;
    rswb_op_t    op;
    rswb_pat_t   pattern;
    rswb_path_t  path;
    int          requester_socket;
    int          target_node;
    double       ws_bytes, ws_display_mb, max_alloc_bytes;
    const char  *page_policy;
    uint64_t     seed, epoch_seed;
    int          worker_count, sample_worker_cpu;
    const char  *worker_cpus;         /* "4|5|6|..."                        */
    int          shard_count;
    double       max_shard_bytes;
    double       target_mops;
    int          unpaced;
    double       achieved_mops, achieved_line_gbps, rate_bin_cv;
    double       measure_ns;
    double       warm_epochs, measure_epochs;
    double       completed_ops, partial_epoch_ops;
    double       sample_count;
    double       sample_p25_ns, sample_p50_ns, sample_p75_ns;
    double       sample_p95_ns, sample_p99_ns, sample_mean_ns;
    double       s0_tor_ipq, s1_snoops_sent, s0_sf_evict, s1_sf_evict, s1_wbq;
    double       s0_ipq_tor_occ, s0_ipq_tor_ins;
    double       s0_ipq_rxc_occ, s0_ipq_rxc_ins;
    double       s1_rrq_tor_occ, s1_rrq_tor_ins;
    double       s0_ipq_tor_ns, s0_ipq_rxc_ns, s1_rrq_tor_ns;
    double       queue_reject_any, queue_retry_any;
    double       core_l1_per_op, core_l2_per_op, core_l3_per_op;
    double       core_miss_per_op;
    double       ambient_s0_ipq, ambient_s1_snoop;
    double       ambient_s1_rrq, ambient_s1_wbq;
    unsigned     gate_mask;
    int          perf_admitted, counter_admitted;
    unsigned     counter_blind;
    const char  *reject_reason;
    /* --- this implementation's additions --- */
    const char  *git_sha, *host_id, *boot_id;
    double       cell_seq, order_idx;
    double       batch_lines, sample_period_ops;
    double       uncore_ratio, msr_1a4, core_khz;
    double       target_ops_s, reference_ceiling_mops;
    const char  *lowrate_source;      /* the B run id + hash, or ""         */
    double       clockticks_s0, clockticks_s1;
    double       work_ns, idle_ns;
    double       warm_rate_rel, warm_bi_rel, ramp_worst_ns;
    double       l2_bytes, reset_lines, active_base_line;
    /* 1 when the sample array filled and later samples were dropped. The
     * distribution is still valid -- it is the FIRST n samples of a window
     * G_STEADY has already shown to be steady -- but it is not the whole
     * window, and a reader must be able to see that rather than infer it. */
    int          samples_capped;
    /* max(worker ops) / min(worker ops) over the pool. 1.0 is a perfectly
     * balanced sweep. It is the cheapest honest witness that NOTHING ELSE was
     * on the worker cores: a co-tenant does not slow the pool uniformly, it
     * slows the cores it lands on, and the shards those cores own then get
     * swept fewer times than the rest of the working set. */
    double       worker_balance;
    /* --- ds rev 2 §7's tail --- */
    /* THE TWO BANDWIDTHS, FROM THE SAME WINDOW, AND THEY MEAN DIFFERENT
     * THINGS. `raw_aggregate_*` is sum(ops)/t: a real work-conserving rate,
     * and in a split cell it is dominated by the fast survivors re-reading
     * their own shards. `uniform_progress_*` is the rate at which the WHOLE
     * working set was swept -- the quantity the x axis names. They agree to
     * within the partial epoch when the pool is uniform and differ by tens of
     * times when it is not, so they are never plotted on one line. */
    double       raw_aggregate_mops, raw_aggregate_line_gbps;
    double       uniform_progress_mops, uniform_progress_line_gbps;
    /* Per-worker SERVICE rate quantiles in Mop/s (ops / busy_ns, credit wait
     * excluded). This is what shows the split under `balanced`, where the
     * credit has already equalised the op counts. */
    double       worker_rate_min, worker_rate_p10, worker_rate_p50;
    double       worker_rate_p90, worker_rate_max;
    double       fast_worker_count, slow_worker_count;
    double       worker_balance_no_sampler;
    int          uniform_perf_admitted, split_admitted;
    /* The OBSERVATION, not the gate. `pool_split` says a split was seen;
     * G_POOL_SPLIT says this cell may not enter the uniform median. The
     * diagnostic figure reads this column. */
    int          pool_split;
    double       epoch_group, epoch_lead_max, lead_worst;
    int          sampling;       /* 1 = the serialized sampler ran          */
    int          shard_rotate;   /* worker i walked shard (i + this) % n    */
    /* The CV G_RATE actually judged (ds rev 2 §4.4). `rate_bin_cv` keeps its
     * schema-2 meaning -- the aggregate's -- so the two runs stay readable
     * side by side. */
    double       uniform_rate_bin_cv;
    /* --- schema 4, the 2026-08-29 queue-load patch §6 -------------------- */
    /* "common" | "relative" | "na". Which queue arm produced this row, and
     * the reducer's hard separator: a `common` row is a point on the shared
     * absolute ladder and a `relative` row is a fraction of its OWN row's
     * ceiling. Merging the two would average two different x axes. */
    const char  *queue_arm;
    /* RELATIVE-ONLY, and EMPTY on every other row (patch §6). Writing a
     * B-common row's `reference_ceiling_mops` into `own_ceiling_mops` would
     * silently re-label the six-row minimum as this row's own maximum. */
    double       own_ceiling_mops;
    double       target_fraction;     /* target / own ceiling; empty unpaced */
    double       achieved_fraction;   /* achieved / own ceiling             */
    /* The saturation datum, patch §2. 1 = this rung asked for >= 0.95 of the
     * row's ceiling and got < 0.95 of what it asked. NOT a gate. */
    int          load_saturated;
    int          queue_load_admitted; /* 0 on every non-relative row        */
    /* WHICH worker sampled, as an INDEX in the pool (patch §3.3). The cpu is
     * already in `sample_worker_cpu`; the index is what the rotation formula
     * is checked against, and the two sockets' pools have different cpus for
     * the same index. */
    int          sample_worker_index;
    /* s0_tor_ipq / work_s -- an ARRIVAL CONSEQUENCE, not an RSF request
     * rate (patch §2). The axis label on any panel that shows it must keep
     * the word IPQ. */
    double       s0_tor_ipq_per_s;
    /* --- schema 6, the 2026-09-11 fixed-rate rerun §5.2 and §7.2 -------- */
    /* ALWAYS EMPTY FROM THE PROBE. `saturated` compares a `fixed` cell with
     * the SAME run's `balanced_unpaced` ceiling at the same (path, ws), and
     * those cells are not all measured yet when this row is written. The
     * reducer fills the three in its own tables; result.csv keeps them empty
     * so the as-run file never carries a verdict computed before its inputs
     * existed. */
    double       fixed_admitted, fixed_saturated, ceiling_ref_mops;
} rswb_row_t;

/* Format one CSV row (no trailing newline) into @buf. snprintf-style return:
 * the number of bytes that WOULD have been written, so a caller can assert it
 * fit. Every double is written with %.6g and a NaN as the empty string; the
 * field count is exactly RSWB_CSV_NCOL. PURE. */
int rswb_row_fmt(const rswb_row_t *r, char *buf, size_t n);
/* Commas + 1, for the test that pins header and row to one width. PURE. */
int rswb_csv_count_fields(const char *line);
/* Zero @r and set every double to NAN, so a caller fills in only what it
 * actually measured and everything else serialises EMPTY. */
void rswb_row_init(rswb_row_t *r);

/* ---- cell identity and order (ds §4.2, §4.4) ---------------------------- */

/* "<op>.<path>.<ws>MB.<mode>.<rate>.r<rep>", where <rate> is "unpaced" or the
 * target in Mops. Every PMON pass of one cell shares this string; `pass_id`
 * distinguishes them and G_PASS_MATCH ties them back together.
 *
 * THE RATE IS PART OF THE IDENTITY. Sweep B measures ten offered loads per
 * row, and without the rate in the id all ten collapse onto one cell id --
 * the pass join then ties a `q_rrq` pass at 0.05 of the ceiling to a
 * `primary` pass at 0.97, and the reducer groups ten different measurements
 * as repetitions of one. (Observed 2026-08-28, before the rate was added.)
 *
 * @target_ops_s < 0 means unpaced. Returns @buf. PURE. */
const char *rswb_cell_id(rswb_op_t o, rswb_path_t p, int ws_mb,
                         rswb_mode_t m, double target_ops_s, int rep,
                         char *buf, size_t n);

/* ds §4.4: A and C alternate order WITHIN a rep, so `unpaced` is not always
 * measured after `lowrate`. Returns 1 when the unpaced cell of this
 * (rep, ws) pair goes FIRST. PURE. */
int rswb_ac_first_is_unpaced(int rep, int ws_idx, uint64_t seed);

/* ds §4.2: B's target order is a seeded ascending/descending BALANCED order
 * across reps -- even reps ascend, odd reps descend, and the seed rotates the
 * starting point -- so a monotone drift cannot masquerade as a rate effect.
 * @out receives @ntarget indices; returns the count or -1 when @max is too
 * small. Every rep is a COMPLETE permutation of the ladder. PURE. */
int rswb_target_order(int ntarget, int rep, uint64_t seed, int *out, int max);

/* 2026-08-29 patch §3.2: `B-relative`'s rung order is a SEEDED PERMUTATION
 * inside each rep, over the ten fractions PLUS the unpaced endpoint. B-common's
 * ascending/descending rule is not reused here: it puts the unpaced cell
 * permanently last, and the unpaced endpoint is one of the two points H4
 * reads. @out receives @nrung indices; returns the count or -1 when @max is
 * too small. Every rep is a COMPLETE permutation. PURE. */
int rswb_relative_order(int nrung, int rep, uint64_t seed, int *out, int max);

/**
 * rswb_sample_worker_index - which worker samples this logical cell.
 *
 * (rep + queue_row_index + rung_index) mod @nworker, patch §3.3, verbatim.
 *
 * WHY IT ROTATES. A fixed sampler samples ONE shard for the whole campaign,
 * and in a pool that splits, that shard's fate (fast survivor or slow loser)
 * decides every latency number the run publishes. Rotating spreads the
 * sampled shard over the pool; it does NOT make one cell's sample a pool
 * average, which is why the patch's blind spot 3 still asks for bimodality to
 * be reported rather than averaged away.
 *
 * All matched PMON passes of one logical cell must be given the SAME index --
 * the caller computes it once, outside the pass loop. Returns -1 on a bad
 * worker count. PURE. */
int rswb_sample_worker_index(int rep, int qrow, int rung, int nworker);

/* ---- PA disjointness (G_DISJOINT) --------------------------------------- */

/* 1 iff no [lo,hi) interval of set A intersects any of set B. Both lists are
 * (lo, hi) pairs, @na and @nb intervals long. O(na * nb) -- the lists are a
 * handful of hugepage chunks. PURE. */
int rswb_pa_disjoint(const uint64_t *a_lo, const uint64_t *a_hi, size_t na,
                     const uint64_t *b_lo, const uint64_t *b_hi, size_t nb);

#endif /* RSWB_PLAN_H */
