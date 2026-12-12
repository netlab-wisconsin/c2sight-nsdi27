/**
 * File: src/experiments/cha_imc_bottleneck/gd_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §2, §4, §5.2, §7.1.
 *   Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §8, §9.
 *
 *   THE VOCABULARY, THE MATRIX, THE GATES AND THE FROZEN CSV SCHEMA -- all the
 *   parts of this experiment that are DECISIONS rather than measurements, in
 *   one pure file so tests/unit can drive every one of them with no root, no
 *   PMU and no hardware.
 *
 *   A SET GATE BIT MEANS THE GATE FAILED. Same convention as hi_plan.h and
 *   ipm_vector.h; a clean cell writes gate_flags = 0.
 *
 *   THE SCHEMA IS FROZEN. GD_CSV_HEADER is ds §7.1 verbatim. Adding a column
 *   is a schema bump (GD_SCHEMA_VERSION), not an edit -- python/experiments/
 *   cha_imc_bottleneck/reduce_cha_imc_bottleneck.py mirrors both.
 */

#ifndef GD_PLAN_H
#define GD_PLAN_H

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"

#define GD_SCHEMA_VERSION 2

/* ---- placement (ds §2 `loc_rel`) --------------------------------------- */

typedef enum {
    GD_SS = 0,   /* same CHA, same IMC   */
    GD_SD = 1,   /* same CHA, diff IMC   */
    GD_DS = 2,   /* diff CHA, same IMC   */
    GD_DD = 3,   /* diff CHA, diff IMC   */
    GD_LOC_N = 4
} gd_loc_t;

const char *gd_loc_name(gd_loc_t l);            /* "SS" ... "DD", "?" on bad */
int         gd_loc_parse(const char *s, gd_loc_t *out);   /* 0 / -1         */
int         gd_loc_cha_same(gd_loc_t l);        /* 1 = pressure sits on CHA X */
int         gd_loc_imc_same(gd_loc_t l);        /* 1 = pressure sits on IMC M */
/* ds §2 `cha_mode`: SS/SD are `single`, DS/DD are `spread`. */
const char *gd_cha_mode_name(gd_loc_t l);

/* ---- the rung ladder (ds §4.3) ----------------------------------------- */

/* Two sentinel fractions, chosen negative so they can never collide with a
 * real fraction of a ceiling. `parked` is the matched-solo-only rung: the
 * pressure workers run BALLAST, not memory traffic (plan §5). */
#define GD_RUNG_PARKED  (-2.0)
#define GD_RUNG_UNPACED (-1.0)
#define GD_NRUNG 8
extern const double GD_RUNGS[GD_NRUNG];

/* "parked" / "unpaced" / "0.125" ... into @buf; returns @buf. */
const char *gd_rung_name(double frac, char *buf, size_t n);
/* Parse one rung token. Returns 0 / -1. */
int gd_rung_parse(const char *s, double *out);

/* ---- companion CHA selection (ds §3.1, plan §8) ------------------------- */

typedef struct {
    int      n;
    int      cha[PLAT_CHA_MAX];
    uint64_t weight_id;     /* stable hash of the sorted member list         */
} gd_cha_set_t;

/**
 * gd_pick_alt_box - the alternate controller D for victim (@cha_x, @box_m).
 *
 * @reach: reach[cha][box] != 0 means the census saw @cha reach @box with a
 *         pool-ready count. Rows beyond @ncha and columns beyond @nbox are
 *         ignored.
 *
 * Returns the lowest reachable box that is not @box_m, or -1 when @cha_x
 * reaches only @box_m (which makes SD and DD unbuildable in principle, not by
 * sampling -- ds §10 item 9 says that leaves the figure BLANK, never a zero).
 * PURE.
 */
int gd_pick_alt_box(const uint8_t *reach, int ncha, int nbox,
                    int cha_x, int box_m);

/**
 * gd_pick_companions - Y = { cha != X | reachable[cha][M] && reachable[cha][D] }.
 *
 * @restrict_to/@nrestrict: optional narrowing (--pool-cha-y). A member that is
 *        not in the computed Y is an ERROR, not a silent drop: a hand-picked
 *        companion from the other half of the CHA space makes DS and DD
 *        unreachable and every gate still passes (ds §4.3 of the mapping
 *        results). Pass NULL/0 for "all of Y".
 * @max_n: 0 = no cap, else keep at most that many, lowest ids first.
 *
 * Returns the member count (0 means the four cells are not comparable and the
 * caller must refuse), or -1 on a bad argument or an out-of-Y restriction.
 * PURE.
 */
int gd_pick_companions(const uint8_t *reach, int ncha, int nbox,
                       int cha_x, int box_m, int box_d,
                       const int *restrict_to, int nrestrict, int max_n,
                       gd_cha_set_t *out);

/* ---- gate bits (ds §5.2, plan §9) --------------------------------------- */

#define GD_G_MAP_EPOCH   0x0001u  /* mapping sha/epoch vs the pool artifact   */
#define GD_G_IMC_MODEL   0x0002u  /* window seed/shadow verification          */
#define GD_G_COLD_PROBE  0x0004u  /* probe hitme/dir signature                */
#define GD_G_COLD_PRESS  0x0008u  /* pressure hitme/dir signature (net)       */
#define GD_G_MEMORY      0x0010u  /* M2M/iMC per completed op out of band     */
#define GD_G_LOC_CHA     0x0020u  /* pressure CHA share / spread weights      */
#define GD_G_LOC_IMC     0x0040u  /* pressure IMC vector share                */
#define GD_G_DISJOINT    0x0080u  /* probe/pressure PA intersection           */
#define GD_G_NO_REUSE    0x0100u  /* a window consumed more than its sub-pool */
#define GD_G_RATE        0x0200u  /* achieved/target off the ladder           */
#define GD_G_PASS_MATCH  0x0400u  /* reducer: required passes / tolerance     */
#define GD_G_SOLO_DRIFT  0x0800u  /* before/after solo p50 drift              */
#define GD_G_FREQ        0x1000u  /* ramp floor / core clock                  */
#define GD_G_IDLE        0x2000u  /* foreign traffic in the matched windows   */

#define GD_G_ALL         0x3fffu

/* Human name of ONE bit, or "?" -- used by report.txt and mirrored in the
 * reducer's GATES table. */
const char *gd_gate_name(unsigned bit);

/* ---- gate thresholds ---------------------------------------------------- */

typedef struct {
    double cold_hit_max;      /* HITME_HIT per op ceiling            0.15    */
    double cold_dir_min;      /* DIR_LOOKUP per op floor             0.80    */
    double loc_cha_min;       /* single-mode target CHA share        0.95    */
    double loc_cha_l1_max;    /* spread-mode L1 distance to plan     0.30    */
    double loc_imc_min;       /* target box CAS share                0.90    */
    double loc_imc_other_max; /* non-target box CAS share            0.10    */
    double rate_lo, rate_hi;  /* achieved/target band          0.90 .. 1.10  */
    double solo_drift_ns;     /* absolute solo drift allowance       3.0     */
    double solo_drift_rel;    /* relative solo drift allowance       0.03    */
    double mem_cas_lo;        /* iMC CAS_RD per completed pressure op 0.80   */
    double mem_cas_hi;        /*                                      1.30   */
    double mem_m2m_lo;        /* M2M IMC_READS per completed op       0.70   */
    double mem_m2m_hi;        /*                                      1.40   */
    double idle_frac_max;     /* solo CAS_RD / loaded CAS_RD ceiling  0.20   */
    double freq_floor_ns;     /* probe ramp bracket floor            26.0    */
} gd_thresh_t;

void gd_thresh_default(gd_thresh_t *t);

/* ---- the metrics the gates read ---------------------------------------- */

typedef struct {
    gd_loc_t loc;
    double   target_frac;         /* GD_RUNG_* or a fraction of the ceiling  */
    /* probe path identity, from the loaded window's CHA-H slots */
    double   probe_hit_per_op;
    double   probe_dir_per_op;
    /* pressure path identity, from net = loaded - interpolated solo          */
    double   press_hit_per_op;
    double   press_dir_per_op;
    /* placement witnesses */
    double   cha_share;           /* single mode: net DIR_LOOKUP share at X/Y */
    double   cha_l1;              /* spread mode: L1 distance to plan weights */
    double   imc_share;           /* net CAS_RD share on the target box       */
    double   imc_other;           /* summed share of the NON-target boxes     */
    /* memory-side ratios */
    double   cas_per_op;
    double   m2m_per_op;
    /* rate */
    double   achieved_bps, target_bps;
    /* pool integrity */
    int      press_starved;       /* a worker ran out of its slice           */
    int      probe_starved;
    int      disjoint_ok;
    /* matched solo */
    double   solo_before_p50, solo_after_p50;
    /* frequency */
    double   ramp_floor_ns;
    /* Ambient, for G_IDLE -- and NOT what the names first suggest.
     * @solo_cas_rd is how much the TWO solo windows DISAGREE with each other
     * (|rate_before - rate_after|, read CAS per second), and @loaded_cas_rd is
     * the loaded window's own read-CAS rate. Comparing a solo window's
     * absolute rate against the loaded one would flag every low rung, because
     * the probe reads DRAM in all three windows; what the gate is actually
     * after is foreign traffic that MOVED during the cell. */
    double   solo_cas_rd, loaded_cas_rd;
    /* 1 when THIS counter pass actually programmed the path-identity and
     * memory-side witnesses (i.e. it is `base`). The `queue` pass programs
     * TOR/RxC on the CHA and the RPQ/WPQ pair on the iMC, so it has no
     * DIR_LOOKUP, no HITME and no CAS_COUNT at all -- reading its slots as if
     * it did turns an RPQ OCCUPANCY in uncore cycles into a "bandwidth"
     * (measured: campaign4_20260827_234739 reported 130 GB/s that way before
     * this flag existed). With witness_pass == 0 the five gates that need
     * those counters are NOT JUDGED here; the `base` pass of the same
     * logical_cell_id judges them, and the reducer's G_PASS_MATCH is what
     * ties the two passes together. */
    int      witness_pass;
    /* run-level bits the caller already knows */
    unsigned inherited;           /* GD_G_MAP_EPOCH / GD_G_IMC_MODEL etc.    */
} gd_metrics_t;

/* Evaluate every cell-level gate. Run-level bits in @m->inherited are OR'd
 * through unchanged. PURE. */
unsigned gd_gates(const gd_metrics_t *m, const gd_thresh_t *t);

/* ---- the frozen result.csv schema (ds §7.1) ----------------------------- */

#define GD_CSV_HEADER \
    "schema_version,run_id,git_sha,host_id,boot_id,logical_cell_id,pass_id," \
    "cell_seq,rep,order_idx,mapping_epoch,map_sha,imc_model_id," \
    "home_socket,requester_socket,probe_cpu,loc_rel,cha_mode,cha_x," \
    "pressure_cha_id,cha_weight_id,imc_box_m,pressure_imc_box," \
    "pool_window_set_id,probe_pool_id,pressure_pool_id," \
    "pressure_target_frac,pressure_target_gbps,pressure_target_mops," \
    "pressure_completed_ops,pressure_achieved_mops,pressure_lookup_per_op," \
    "pressure_hit_per_op,pressure_dir_per_op,pressure_gdir_mops," \
    "pressure_dram_gbps,probe_samples,probe_completed_ops," \
    "solo_before_p50_ns,solo_after_p50_ns,matched_solo_p50_ns,loaded_p25_ns," \
    "loaded_p50_ns,loaded_p75_ns,loaded_p95_ns,loaded_p99_ns,delta_p50_ns," \
    "cha_tor_inserts,cha_tor_occupancy,cha_ingress_inserts,cha_ingress_rejects," \
    "m2m_dir_lookup,m2m_imc_reads,imc_cas_rd,imc_cas_wr,imc_rpq_inserts," \
    "imc_rpq_occupancy,probe_core_khz,pf_0x1a4,gate_flags"

#define GD_CSV_NCOL 60

/* Every column of one row, in header order. Strings are borrowed and must
 * outlive the gd_row_fmt() call. A counter the run could not open is written
 * EMPTY (NaN in, empty out) so a reader sees NaN and never a measured zero;
 * pass NAN for such a field. */
typedef struct {
    const char *run_id, *git_sha, *host_id, *boot_id;
    const char *logical_cell_id, *pass_id;
    long        cell_seq;
    int         rep, order_idx;
    const char *mapping_epoch, *map_sha;
    uint64_t    imc_model_id;
    int         home_socket, requester_socket, probe_cpu;
    gd_loc_t    loc;
    int         cha_x, pressure_cha_id;   /* pressure_cha_id = -1 for spread */
    uint64_t    cha_weight_id;
    int         imc_box_m, pressure_imc_box;
    uint64_t    pool_window_set_id, probe_pool_id, pressure_pool_id;
    double      pressure_target_frac, pressure_target_gbps, pressure_target_mops;
    uint64_t    pressure_completed_ops;
    double      pressure_achieved_mops, pressure_lookup_per_op;
    double      pressure_hit_per_op, pressure_dir_per_op;
    double      pressure_gdir_mops, pressure_dram_gbps;
    long        probe_samples;
    uint64_t    probe_completed_ops;
    double      solo_before_p50_ns, solo_after_p50_ns, matched_solo_p50_ns;
    double      loaded_p25_ns, loaded_p50_ns, loaded_p75_ns;
    double      loaded_p95_ns, loaded_p99_ns, delta_p50_ns;
    double      cha_tor_inserts, cha_tor_occupancy;
    double      cha_ingress_inserts, cha_ingress_rejects;
    double      m2m_dir_lookup, m2m_imc_reads;
    double      imc_cas_rd, imc_cas_wr, imc_rpq_inserts, imc_rpq_occupancy;
    double      probe_core_khz;
    long long   pf_0x1a4;
    unsigned    gate_flags;
} gd_row_t;

/* Format one CSV row (no trailing newline) into @buf. Returns the number of
 * bytes that WOULD have been written, snprintf-style, so a caller can assert
 * it fit. Every double is written with %.6g, a NaN as the empty string, and
 * the field count is exactly GD_CSV_NCOL. PURE. */
int gd_row_fmt(const gd_row_t *r, char *buf, size_t n);

/* Count the commas of a formatted row + 1, for the unit test that pins the
 * header and the row to the same width. PURE. */
int gd_csv_count_fields(const char *line);

/* ---- Latin-square cell order (ds §4.3) ---------------------------------- */

/**
 * gd_order_shuffle - a seeded permutation of the (loc_rel x rung) product for
 * ONE repetition.
 *
 * @nloc/@nrung: the axis sizes.
 * @rep:         the repetition index, mixed into the seed so no two reps use
 *               the same order.
 * @seed:        the run seed, from the manifest.
 * @out:         receives @nloc * @nrung entries, each encoding
 *               loc * @nrung + rung.
 * @max:         capacity of @out.
 *
 * Returns the number written, or -1 when @max is too small. The three windows
 * of one cell are never split -- this orders CELLS, and the cell body owns the
 * solo/loaded/solo triple. PURE.
 */
int gd_order_shuffle(int nloc, int nrung, int rep, uint64_t seed,
                     int *out, int max);

#endif /* GD_PLAN_H */
