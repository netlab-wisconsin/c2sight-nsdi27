/**
 * File: src/experiments/dram_bwlat/db_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-dram-bwlat-ds.zh.md §2, §3.1, §4, §5, §7.
 *   Execution plan: doc/specs/2026-08-28-dram-bwlat-plan.zh.md Task 1.
 *
 *   THE VOCABULARY, THE MATRIX, THE GATES AND THE FROZEN CSV SCHEMA. Everything
 *   in this experiment that is a DECISION rather than a measurement, in one pure
 *   file, so tests/unit can drive all of it with no root, no PMU and no FPGA.
 *
 *   A SET GATE BIT MEANS THE GATE FAILED. Same convention as gd_plan.h,
 *   hi_plan.h and ipm_vector.h; a clean cell writes gate_flags = 0.
 *
 *   `same` AND `diff` MEAN THE IMC RELATION AND NOTHING ELSE (ds §2). This
 *   experiment has no CHA relation axis: both arms draw from the SAME common
 *   home-CHA set C with the SAME uniform weight template, and the only thing
 *   that moves between them is which memory controller the pressure targets.
 *   `SS/SD/DS/DD` are the sibling experiment's vocabulary
 *   (doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md) and must never appear
 *   here -- not in a CLI token, not in a CSV value, not in a legend.
 *
 *   THE SCHEMA IS FROZEN. Version 3 adds `witness_blind` and
 *   `parked_net_gbps`; version 2 added the four `ambient_*` columns; the
 *   2026-08-28 construction smokes under log/dram_bwlat/smoke... are version 1
 *   and have 83 columns, so a reader must switch on `schema_version` rather
 *   than on the file. DB_CSV_HEADER opens with ds §7's column list in ds
 *   order; the columns after `reject_reason` are this implementation's
 *   additions, which ds §7 permits ("at least contains"). Adding or reordering
 *   a column is a schema bump (DB_SCHEMA_VERSION), not an edit --
 *   python/experiments/dram_bwlat/reduce_dram_bwlat.py mirrors both.
 */

#ifndef DB_PLAN_H
#define DB_PLAN_H

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_pmon_cha.h"

#define DB_SCHEMA_VERSION 3

/* ---- the four requester paths (ds §3.1) --------------------------------- */

typedef enum {
    DB_PATH_INTRAC  = 0,   /* S1 host core  -> S1 DRAM                      */
    DB_PATH_INTERC  = 1,   /* S1 host core  -> UPI -> S0 DRAM               */
    DB_PATH_INTERD  = 2,   /* CXL device    -> CXL/S1 -> S1 DRAM            */
    DB_PATH_INTERCD = 3,   /* CXL device    -> CXL/S1 -> UPI -> S0 DRAM     */
    DB_PATH_N       = 4
} db_path_t;

/* "IntraC" / "InterC" / "InterD" / "InterCD"; "?" on a bad enum. */
const char *db_path_name(db_path_t p);
/* Case-insensitive parse of the four names. Returns 0 / -1. */
int         db_path_parse(const char *s, db_path_t *out);
/* 1 for InterD/InterCD -- the probe is the CXL device, not a host core. */
int         db_path_is_device(db_path_t p);
/* The socket whose DRAM backs the probe pool: 1,0,1,0. Also the socket the
 * pressure worker pool is pinned to (ds §3.2 -- pressure is ALWAYS
 * home-local, for every path, which is what keeps the x axis a memory-side
 * load rather than a requester-ingress ceiling). */
int         db_path_home_socket(db_path_t p);
/* The socket the request enters the fabric on. 1 for all four paths: the host
 * probe cores are pinned to S1, and the CXL device attaches to S1. */
int         db_path_requester_socket(db_path_t p);
/* "host_core" or "cxl_device" -- the CSV `requester_kind` value. */
const char *db_path_requester_kind(db_path_t p);
/* "load" (dependent host chase) or "RdCurr" (serialized device read). */
const char *db_path_probe_opcode(db_path_t p);

/* ---- the IMC relation (ds §2) ------------------------------------------ */

typedef enum {
    DB_IMC_SAME = 0,   /* pressure targets IMC M, the probe's controller     */
    DB_IMC_DIFF = 1,   /* pressure targets IMC D, the alternate controller   */
    DB_IMC_REL_N = 2
} db_imc_rel_t;

/* Three spellings of ONE axis, so prose, CLI, CSV and legend cannot drift:
 *   db_imc_rel_cli()   "same" / "diff"          -- ds §4's matrix token
 *   db_imc_rel_name()  "same_imc" / "different_imc" -- the CSV value
 *   db_imc_rel_label() "same IMC" / "different IMC" -- the figure legend
 * The parser accepts all three spellings of either arm. */
const char *db_imc_rel_cli(db_imc_rel_t r);
const char *db_imc_rel_name(db_imc_rel_t r);
const char *db_imc_rel_label(db_imc_rel_t r);
int         db_imc_rel_parse(const char *s, db_imc_rel_t *out);

/* ---- the rate ladder (ds §4) -------------------------------------------- */

/* Two sentinel fractions, negative so they can never collide with a real
 * fraction of a ceiling.
 *   DB_RUNG_PARKED  the matched-solo-only rung. The pressure workers are up
 *                   and pinned but run BALLAST: no DRAM traffic. ds §4 writes
 *                   it as the ladder's `0`, and it is rate level 0.
 *   DB_RUNG_UNPACED the token bucket is off. Phase 0 / Phase 1 only -- it is
 *                   how the per-controller ceiling is measured, and it is NOT
 *                   a formal rung, because same and diff must be sampled on a
 *                   COMMON absolute x ladder (ds §4 Phase 1). */
#define DB_RUNG_PARKED  (-2.0)
#define DB_RUNG_UNPACED (-1.0)

/* The frozen formal ladder: parked plus six fractions of the COMMON ceiling
 * min(ceiling_M, ceiling_D). Seven rate levels; ds §4. */
#define DB_NRUNG 7
extern const double DB_RUNGS[DB_NRUNG];

/* "parked" / "unpaced" / "0.10" ... into @buf; returns @buf. */
const char *db_rung_name(double frac, char *buf, size_t n);
/* Parse one rung token ("parked", "unpaced", or a fraction). Returns 0 / -1. */
int db_rung_parse(const char *s, double *out);

/**
 * db_ladder_targets - the COMMON absolute-x ladder for one home socket.
 *
 * @ceiling_m/@ceiling_d: the uniform-CHA unpaced ceiling measured in Phase 1
 *        on controller M and on controller D, in bytes/s.
 * @out:  receives DB_NRUNG absolute targets in bytes/s, out[0] = 0 (parked).
 *
 * Both arms of a home socket get the SAME absolute targets, derived from
 * min(ceiling_M, ceiling_D). ds §4 forbids binning each placement against its
 * own ceiling, which is what made the predecessor's two arms incomparable.
 * Returns 0, or -1 when either ceiling is not finite and positive. PURE.
 */
int db_ladder_targets(double ceiling_m, double ceiling_d, double *out);

/* ---- the common home-CHA set C (ds §3.3) -------------------------------- */

typedef struct {
    int      n;
    int      cha[PLAT_CHA_MAX];
    uint64_t set_id;        /* stable hash of the sorted member list        */
} db_cha_set_t;

/**
 * db_common_cha_set - C = { cha | reachable[cha][M] && reachable[cha][D] }.
 *
 * @reach: reach[cha * @nbox + box] != 0 means the imc_pa_mapping census saw
 *         @cha reach @box with a pool-ready count.
 * @restrict_to/@nrestrict: optional narrowing (--cha-set). A member that is
 *         not in the computed C is an ERROR, not a silent drop -- on this rig
 *         CHA 0-15 reach boxes {0,2} and CHA 16-31 reach {4,6}
 *         (doc/opened_issues/imc_pa_mapping/README.md §4.3), so a hand-picked
 *         CHA from the other half makes the arm unreachable in principle
 *         while every share gate still passes. Pass NULL/0 for "all of C".
 * @max_n: 0 = no cap, else keep at most that many, lowest ids first.
 *
 * Returns |C|, or -1 on a bad argument or an out-of-C restriction. A return of
 * 0 means (M,D) share no home CHA at all: the caller must HARD FAIL, never
 * fall back to a single CHA -- that is the sibling experiment's construction
 * and this one forbids it (ds §0, plan Task 1 acceptance). PURE.
 */
int db_common_cha_set(const uint8_t *reach, int ncha, int nbox,
                      int box_m, int box_d,
                      const int *restrict_to, int nrestrict, int max_n,
                      db_cha_set_t *out);

/**
 * db_read_reach - load imc_pa_mapping's reachability.csv into @reach.
 *
 * @path:  log/imc_pa_mapping/<run>/reachability.csv, whose columns are
 *         mapping_epoch,socket,cha_id,imc_box,imc_id,candidate_count,
 *         verified_count,median_purity,pool_ready
 * @epoch: only rows whose mapping_epoch matches EXACTLY are read; the artifact
 *         does not survive a reboot (ds §10).
 * @reach: receives reach[cha * @nbox + box] = 1 for every row that is
 *         `pool_ready` AND has `verified_count > 0`. NOT zeroed first.
 *
 * Returns the number of rows kept, or -1 when the file cannot be opened.
 *
 * SHARED BECAUSE THE SECOND COPY WAS WRONG. This was a static in
 * dram_bwlat_probe.c until 2026-09-01, when dram_rw_bwlat_probe.c grew a
 * hand-written variant that scanned only the first five columns -- so it read
 * `imc_id` where it meant `verified_count`, silently dropped every imc_box 0
 * row (imc_id 0 is not > 0), and made the common CHA set EMPTY on a machine
 * where CHA 0-15 reach exactly boxes {0, 2}. The run refused with "C has 0
 * members" and the reachability artifact looked like the culprit. One parser,
 * one place. PURE apart from the fopen.
 */
long db_read_reach(const char *path, const char *epoch, int sock,
                   uint8_t *reach, int ncha, int nbox);

/**
 * db_pick_alt_box - the alternate controller D for a probe on @box_m, chosen
 * so that C is as large as possible.
 *
 * Returns the reachable box != @box_m that shares the most home CHAs with
 * @box_m, or -1 when no box shares any. PURE.
 */
int db_pick_alt_box(const uint8_t *reach, int ncha, int nbox, int box_m);

/**
 * db_uniform_weights - the frozen target weight vector over C: 1/|C| each.
 *
 * Both arms use THIS vector. It is a separate function rather than an inline
 * 1.0/n so the unit test that pins "same and diff request the identical
 * template" has one object to compare. Returns 0 / -1. PURE.
 */
int db_uniform_weights(const db_cha_set_t *c, double *out, int max);

/**
 * db_cha_vector_l1 - sum |a[i] - b[i]| over @n entries.
 *
 * Both vectors must be indexed in C's member order. Used for G_CHA_UNIFORM
 * (actual vs the uniform template) and, in the reducer, for G_CHA_MATCH
 * (the same arm's actual vs the diff arm's actual). PURE.
 */
double db_cha_vector_l1(const double *a, const double *b, int n);

/**
 * db_cha_vector_maxdev - max over i of |a[i] - target| / target.
 *
 * The per-CHA form G_CHA_UNIFORM judges (ds §5: each CHA's share deviates from
 * 1/|C| by at most 20%). Returns 0 for @n <= 0. PURE.
 */
double db_cha_vector_maxdev(const double *a, int n, double target);

/* ---- gate bits (ds §5) -------------------------------------------------- */

#define DB_G_PATH        0x001u  /* probe is not a cold DRAM service         */
#define DB_G_IMC_TARGET  0x002u  /* target read-CAS share / non-target leak  */
#define DB_G_CHA_COVER   0x004u  /* a CHA of C saw no pressure, or leak > 5% */
#define DB_G_CHA_UNIFORM 0x008u  /* a CHA's share is >20% off 1/|C|          */
#define DB_G_CHA_MATCH   0x010u  /* REDUCER: L1(same, diff) > 0.05           */
#define DB_G_DISJOINT    0x020u  /* probe/pressure PA intersection non-empty */
#define DB_G_RATE        0x040u  /* achieved/target outside [0.90, 1.10]     */
#define DB_G_PASS_MATCH  0x080u  /* passes disagree on ops / time / frequency*/
#define DB_G_SOLO_DRIFT  0x100u  /* solo before/after drift over threshold   */
#define DB_G_DEVICE      0x200u  /* command count, BSTAT, DCOH oracle, cleanup*/
#define DB_G_IDLE        0x400u  /* foreign traffic moved during the cell    */

#define DB_G_ALL         0x7ffu

/* DB_G_CHA_MATCH IS THE ONE GATE THIS BINARY CANNOT JUDGE. It compares the
 * `same` arm's measured CHA vector against the `diff` arm's, and those are two
 * different cells written at two different times. The C side always writes it
 * CLEAR and publishes `pressure_cha_vector` so the reducer can compute it when
 * it joins the arms; reduce_dram_bwlat.py ORs the bit into gate_flags and into
 * `admitted`. Never read a C-written gate_flags as final. */

/* Human name of ONE bit, or "?". Mirrored in the reducer's GATES table. */
const char *db_gate_name(unsigned bit);

/* ---- gate thresholds (ds §5) -------------------------------------------- */

typedef struct {
    /* G_PATH: the probe must be a cold DRAM service. Three witnesses, and
     * they are NOT equally tight. DIR_LOOKUP summed over C is the targeted
     * one -- a cold read that no cache can answer does one directory lookup at
     * its home CHA -- so it carries the narrow band. Target-box read CAS is
     * the ds's own wording, but it is a per-box SOCKET-WIDE counter whose
     * denominator here is only a few thousand probe ops, so ambient DRAM
     * traffic lands in the numerator; it gets a band wide enough to catch a
     * gross failure (an LLC-answered probe reads far below 0.6) without
     * failing a quiet machine for being awake. */
    double path_dir_lo;        /* DIR_LOOKUP per probe op         0.80       */
    double path_dir_hi;        /*                                 1.30       */
    double path_hit_max;       /* HITME_HIT per probe op ceiling  0.15       */
    double path_cas_lo;        /* target read CAS per probe op    0.60       */
    double path_cas_hi;        /*                                 2.20       */
    /* THE UPPER BANDS ARE SET BY RESIDUAL AMBIENT, NOT BY THE PHYSICS. A cold
     * read owes exactly one directory lookup and one read CAS. After the
     * ambient bracket, the clean cells of the 2026-08-28 construction smokes
     * measured dir/op 1.00-1.09 with one excursion to 1.30, and a cell whose
     * ambient genuinely moved mid-window read 4.40. 1.40 admits the first and
     * rejects the second; the LOWER bound is what catches the failure that
     * would change a conclusion -- a probe answered by a cache reads far below
     * 0.80.
     *
     * THE DEVICE PATHS ARE JUDGED DIFFERENTLY, and not as a concession. A
     * serialized device probe issues ~128 reads across a ~5 ms window -- about
     * 25 kop/s -- because each one is its own MMIO-launched task. The ambient
     * runs at 10^5-10^6 lookups/s, so a per-op host-side ratio has an ambient
     * term 10 to 100 times its signal and measures nothing: the Phase-0 smoke
     * read dir/op of -15.8, +10.6 and +51.6 on cells whose device instrument
     * was perfect. Those ratios are RECORDED and not gated. What is gated
     * instead is what the device probe can actually prove: its own latency. A
     * read answered by the DCOH or by a host cache comes back far below a DRAM
     * service (395 ns measured on node-1 DRAM, 450 ns across UPI), so a solo
     * p50 under this floor means the line was not cold. */
    double dev_path_floor_ns;  /* device solo p50 floor           200.0      */
    double host_path_floor_ns; /* host solo p50 floor              60.0      */
    /* G_IMC_TARGET (ds §5: >=90% on target, <=10% elsewhere).               */
    double imc_share_min;      /* 0.90                                       */
    double imc_other_max;      /* 0.10                                       */
    /* G_CHA_COVER / G_CHA_UNIFORM (ds §5).                                  */
    double cha_leak_max;       /* share outside C                 0.05       */
    double cha_maxdev;         /* per-CHA deviation from 1/|C|    0.20       */
    /* G_CHA_MATCH, judged by the reducer.                                   */
    double cha_match_l1;       /* 0.05                                       */
    /* G_RATE (ds §5).                                                       */
    double rate_lo, rate_hi;   /* 0.90 .. 1.10                               */
    /* G_PASS_MATCH: how far two passes of one logical cell may disagree.    */
    double pass_ops_rel;       /* completed pressure ops          0.05       */
    double pass_time_rel;      /* window duration                 0.05       */
    double pass_freq_rel;      /* probe core frequency            0.02       */
    /* G_SOLO_DRIFT: host uses max(abs, rel); the device gets its own, wider
     * absolute allowance because a device-frame sample is a whole CXL round
     * trip and its floor moves more than a core's (ds §5). */
    double solo_drift_ns;      /* host absolute                   3.0        */
    double solo_drift_rel;     /* host relative                   0.03       */
    double solo_drift_dev_ns;  /* device absolute                 20.0       */
    double solo_drift_dev_rel; /* device relative                 0.03       */
    /* G_DEVICE.                                                             */
    double dev_resp_rel;       /* |resp - issued| / issued        0.001      */
    double dev_dcoh_max;       /* fraction of samples under the hit floor
                                * -- a non-allocating RdCurr must never leave
                                * a line the next read can hit    0.02       */
    /* G_IDLE: how much the two solo windows may disagree on read-CAS rate,
     * as a fraction of the loaded window's own rate.                        */
    double idle_frac_max;      /* 0.20                                       */
    /* A PARKED cell has no loaded rate to form a ratio against, so G_IDLE
     * judges it on the absolute residual instead: with no pressure op issued
     * at all, the net read CAS on the target controller must be ~0. Measured
     * on 2026-08-28, one parked cell came back with 25 631 net read CAS over
     * 2.6 ms -- 3.2 GB/s of somebody else's traffic -- and passed every gate,
     * because the placement gates are skipped when parked and G_IDLE only
     * compared the two solo windows to each other. It then took its place on
     * the curve at x = 3.2 GB/s, beside the 0.10 rung. */
    double idle_parked_gbps;   /* parked net target-box BW ceiling   0.50    */
    /* FOREIGN TRAFFIC IS G_IDLE'S JOB, NOT G_PATH'S. ds section 5 gives G_IDLE
     * "non-target IMC traffic and external PMON/benchmark contamination below
     * a threshold", and that is exactly what the ambient bracket measures. On
     * 2026-08-28 the ambient on the common CHA set ran at a median of
     * 0.14 M lookups/s but a p90 of 2.15 and a maximum of 10.27, against a
     * probe that issues about 10 M ops/s -- and every cell whose corrected
     * dir/op came back negative was one where the ambient had moved between
     * the bracket and the windows it was correcting. Those cells are not
     * cells whose probe took the wrong path; they are cells whose witness
     * could not be measured, and they must be rejected under that name. */
    /* WHAT THE AMBIENT IS COMPARED AGAINST DECIDES WHETHER THIS GATE MEANS
     * ANYTHING. Scaled against the PROBE's request rate it rejected 130 of 168
     * ladder cells on 2026-08-28 -- and every device cell by construction,
     * since a serialized device probe issues 25 kop/s against an ambient of
     * 10^5. But the ambient's effect on the MEASUREMENT is its share of the
     * LOAD, and 2 M lookups/s beside 30 GB/s of pressure is 0.4 %. So G_IDLE
     * scales it against the loaded window's own read-CAS rate, which is what
     * "foreign traffic changed what this cell was measuring" actually means.
     * The witness ratios are protected separately, by witness_ambient_frac. */
    double idle_ambient_frac;  /* ambient CAS / loaded CAS rate      0.10    */
    /* Above this ratio of ambient-to-probe REQUEST rate, the per-op witnesses
     * cannot be measured at all and are NOT JUDGED -- the cell records
     * witness_blind = 1 instead. "Failed" and "never asked" are different
     * facts, and the latency floor still proves the path either way. */
    double witness_ambient_frac; /* ambient dir / probe request rate 0.20    */
} db_thresh_t;

void db_thresh_default(db_thresh_t *t);

/* ---- the metrics the gates read ---------------------------------------- */

typedef struct {
    db_path_t    path;
    db_imc_rel_t rel;
    double       target_frac;      /* DB_RUNG_* or a fraction of the ceiling */

    /* G_PATH -- the probe's own signature, read from the two SOLO windows
     * and NOT from the loaded one: in the loaded window these counters carry
     * the pressure too, and the pressure is a hundred times the probe. The
     * three ratios are AMBIENT-CORRECTED: this is a shared machine, and the
     * measured ambient on the common CHA set was ~60 % of the probe's own
     * request rate on 2026-08-28 (log/dram_bwlat/smoke5_20260828_051625,
     * dir/op 1.09-2.22 where a cold read owes exactly 1). The correction is
     * the AMBIENT BRACKET window, and its rates are published beside these so
     * the subtraction is auditable rather than a threshold nobody can see. */
    double probe_dir_per_op;
    double probe_hit_per_op;
    double probe_cas_per_op;
    /* The path witness that no amount of foreign traffic can move: the
     * unloaded latency. A read answered by any cache comes back far below a
     * DRAM service on every one of the four paths. */
    double probe_solo_p50_ns;
    /* The ambient bracket's rate over the common CHA set, and the probe's own
     * request rate, both in ops/s. Their ratio is what G_IDLE judges. */
    double ambient_dir_rate;   /* ambient DIR_LOOKUP/s over C               */
    double ambient_cas_rate;   /* ambient read CAS/s on the target box       */
    double probe_rate;         /* the probe's own ops/s                      */

    /* G_IMC_TARGET -- net read-CAS shares over the populated boxes.         */
    double imc_share;              /* on the arm's target box                */
    double imc_other;              /* summed share of every non-target box   */

    /* G_CHA_COVER / G_CHA_UNIFORM -- the measured pressure CHA vector.      */
    int    cha_n;                  /* |C|                                    */
    int    cha_zero_members;       /* members of C that saw no pressure op   */
    double cha_leak;               /* share of pressure ops outside C        */
    double cha_maxdev;             /* db_cha_vector_maxdev() of the vector   */

    /* G_DISJOINT -- computed by the pool builder, not by a counter.         */
    int    disjoint_ok;

    /* G_RATE.                                                               */
    double achieved_bps, target_bps;

    /* G_PASS_MATCH -- this pass vs the logical cell's reference pass. Set
     * the three *_rel fields to 0 on the reference pass itself.             */
    double pass_ops_rel, pass_time_rel, pass_freq_rel;

    /* G_SOLO_DRIFT.                                                         */
    double solo_before_ns, solo_after_ns;

    /* G_DEVICE. Host paths leave these at their clean values: dev_issued 0
     * makes the gate a no-op.                                               */
    uint64_t dev_issued, dev_resp;
    double   dev_dcoh_frac;
    int      dev_cleanup_ok;

    /* G_IDLE -- NOT what the names first suggest, and the same trap gd_plan.h
     * documents: @solo_cas_rd is how much the two solo windows DISAGREE with
     * each other (|rate_before - rate_after|, read CAS per second), not a
     * window's absolute rate. Comparing a solo window's absolute rate to the
     * loaded one would flag every low rung, because the probe reads DRAM in
     * all three windows. What the gate is after is foreign traffic that MOVED
     * during the cell.                                                       */
    double solo_cas_rd, loaded_cas_rd;
    /* The parked residual: net read CAS on the target box x 64 / window, in
     * bytes/s. Judged only when the cell is parked. */
    double parked_net_bps;

    /* 1 when THIS counter pass programmed the CAS/DIR/HITME witnesses. The
     * queue pass programs RPQ/TOR instead and has no CAS_COUNT at all, so
     * reading its slots as bandwidth turns an occupancy in uncore cycles into
     * a GB/s (gd_plan.h records a measured 130 GB/s from exactly that bug).
     * With witness_pass == 0 the counter-fed gates are NOT judged here; the
     * base pass of the same logical_cell_id judges them and G_PASS_MATCH ties
     * the two together.                                                      */
    int witness_pass;

    /* 1 = THE PER-OP RATIOS DO NOT APPLY TO THIS PROBE, so G_PATH judges the
     * latency floor and nothing else. Default 0; dram_bwlat never sets it and
     * its behaviour is unchanged.
     *
     * Added 2026-09-01 for dram_rw_bwlat rev 2's host WRITE probe, and the
     * reason is a measurement, not a convenience. G_PATH's bands were
     * calibrated on a cold READ, which owes ~1 in-memory directory lookup and
     * ~1 read CAS. A CLFLUSH-triggered writeback owes NEITHER: it reads no
     * directory at all -- the same mechanism that makes a full-line NT store
     * read none (dram_rw_bwlat ds §5.6), and measured here at 0.00-0.12
     * lookups per op across a 32-cell smoke -- and its media debt is a WRITE
     * CAS, which `probe_cas_per_op` is not scored on.
     *
     * THERE IS NO IN-BAND SENTINEL, which is why this is a flag and not a
     * magic value: below()/above() are written so that a NaN or a 0.0 FAILS,
     * deliberately, because "I could not measure it" must never read as "it
     * passed". A caller that wants the gate skipped has to say so. What still
     * defends such a probe is its own gate -- RW_G_PROBE_MEDIA, which scores
     * the direction the probe actually owes and checks the other one for
     * contamination. */
    int perop_na;

    /* Run-level bits the caller already knows; OR'd through unchanged.      */
    unsigned inherited;
} db_metrics_t;

/* Evaluate every cell-level gate. DB_G_CHA_MATCH is never set here -- see the
 * note beside the bit. PURE. */
unsigned db_gates(const db_metrics_t *m, const db_thresh_t *t);

/* The first failing gate's name, for `reject_reason`; "" when @flags == 0. */
const char *db_reject_reason(unsigned flags);

/* ---- the frozen result.csv schema (ds §7) ------------------------------- */

/* ds §7's list, verbatim and in ds order, after a leading schema_version; then
 * this implementation's additions, which ds §7 explicitly permits. The vector
 * columns hold '|'-separated lists in C's member order:
 *   common_cha_set        "0|1|...|15"
 *   probe_cha_vector      "0.0625|0.0631|..."   (probe sample shares)
 *   pressure_cha_vector   "0.0630|0.0620|..."   (pressure op shares)
 */
#define DB_CSV_HEADER \
    "schema_version,run_id,logical_cell_id,rep,probe_path,requester_kind," \
    "requester_socket,home_socket,imc_rel,imc_box_m,pressure_imc_box," \
    "common_cha_set,probe_cha_vector,pressure_cha_vector,rate_level," \
    "target_dram_gbps,pressure_dram_gbps,pressure_completed_ops,phase_time_ns," \
    "net_dir_lookup,net_hitme_hit,net_imc_cas_rd,net_m2m_reads," \
    "solo_before_ns,loaded_latency_ns,solo_after_ns,solo_interp_ns," \
    "delta_latency_ns,device_cmds,device_bstat,device_dcoh,gate_mask,admitted," \
    "reject_reason," \
    "git_sha,host_id,boot_id,mapping_epoch,map_sha,imc_model_id,pass_id," \
    "cell_seq,order_idx,probe_cpu,pressure_cpu_n,probe_opcode,imc_box_d," \
    "cha_set_id,cha_weight_id,probe_pool_id,pressure_pool_id," \
    "pool_window_set_id,rate_level_idx,pressure_target_frac," \
    "pressure_achieved_mops,pressure_cha_leak,pressure_cha_maxdev," \
    "pressure_cha_zero_members,imc_target_share,imc_other_share," \
    "probe_samples,probe_dir_per_op,probe_hit_per_op,probe_cas_per_op," \
    "ambient_ns,ambient_dir_per_s,ambient_hit_per_s,ambient_cas_per_s," \
    "witness_blind,parked_net_gbps," \
    "loaded_p25_ns,loaded_p50_ns,loaded_p75_ns,loaded_p95_ns,loaded_p99_ns," \
    "solo_before_p25_ns,solo_before_p75_ns,solo_after_p25_ns,solo_after_p75_ns," \
    "net_imc_cas_wr,net_imc_rpq_inserts,net_imc_rpq_occupancy," \
    "cha_tor_inserts,cha_tor_occupancy,device_resp,device_cleanup_ok," \
    "probe_core_khz,pf_0x1a4,witness_pass"

#define DB_CSV_NCOL 89

/* Every column of one row, in header order. Strings are borrowed and must
 * outlive the db_row_fmt() call. A counter the run could not open is written
 * EMPTY (pass NAN) so a reader sees NaN and never a measured zero. */
typedef struct {
    /* ds §7's block */
    const char  *run_id, *logical_cell_id;
    int          rep;
    db_path_t    path;
    int          requester_socket, home_socket;
    db_imc_rel_t rel;
    int          imc_box_m, pressure_imc_box;
    const char  *common_cha_set;        /* "0|1|..."                        */
    const char  *probe_cha_vector;      /* "0.0625|..."                     */
    const char  *pressure_cha_vector;
    const char  *rate_level;            /* "parked" / "0.50" / "unpaced"    */
    double       target_dram_gbps, pressure_dram_gbps;
    uint64_t     pressure_completed_ops;
    double       phase_time_ns;
    double       net_dir_lookup, net_hitme_hit, net_imc_cas_rd, net_m2m_reads;
    double       solo_before_ns, loaded_latency_ns, solo_after_ns;
    double       solo_interp_ns, delta_latency_ns;
    uint64_t     device_cmds, device_bstat;
    double       device_dcoh;
    unsigned     gate_mask;
    int          admitted;
    const char  *reject_reason;
    /* additions */
    const char  *git_sha, *host_id, *boot_id, *mapping_epoch, *map_sha;
    uint64_t     imc_model_id;
    const char  *pass_id;
    long         cell_seq;
    int          order_idx, probe_cpu, pressure_cpu_n;
    int          imc_box_d;
    uint64_t     cha_set_id, cha_weight_id;
    uint64_t     probe_pool_id, pressure_pool_id, pool_window_set_id;
    int          rate_level_idx;
    double       pressure_target_frac, pressure_achieved_mops;
    double       pressure_cha_leak, pressure_cha_maxdev;
    int          pressure_cha_zero_members;
    double       imc_target_share, imc_other_share;
    long         probe_samples;
    double       probe_dir_per_op, probe_hit_per_op, probe_cas_per_op;
    double       ambient_ns, ambient_dir_per_s, ambient_hit_per_s;
    double       ambient_cas_per_s;
    int          witness_blind;      /* 1 = the per-op witnesses were not
                                      * judged: the ambient was too large for
                                      * them to mean anything               */
    double       parked_net_gbps;    /* a parked cell's residual, see G_IDLE */
    double       loaded_p25_ns, loaded_p50_ns, loaded_p75_ns;
    double       loaded_p95_ns, loaded_p99_ns;
    double       solo_before_p25_ns, solo_before_p75_ns;
    double       solo_after_p25_ns, solo_after_p75_ns;
    double       net_imc_cas_wr, net_imc_rpq_inserts, net_imc_rpq_occupancy;
    double       cha_tor_inserts, cha_tor_occupancy;
    uint64_t     device_resp;
    int          device_cleanup_ok;
    double       probe_core_khz;
    long long    pf_0x1a4;
    int          witness_pass;
} db_row_t;

/* Format one CSV row (no trailing newline) into @buf. Returns the number of
 * bytes that WOULD have been written, snprintf-style, so a caller can assert
 * it fit. Every double is written with %.6g, a NaN as the empty string, and
 * the field count is exactly DB_CSV_NCOL. PURE. */
int db_row_fmt(const db_row_t *r, char *buf, size_t n);

/* Count the commas of a formatted row + 1, for the unit test that pins the
 * header and the row to the same width. PURE. */
int db_csv_count_fields(const char *line);

/**
 * db_round_down_mult - the largest multiple of @m that is <= @v, or 0.
 *
 * The pool's takes round DOWN, never up: rounding up would hand out more lines
 * than the caller sized its window for, and a pressure slice one group too
 * long is a ring wrap wearing another name. PURE.
 */
long db_round_down_mult(long v, long m);

/* ---- cell order (ds §4 Phase 2) ---------------------------------------- */

/**
 * db_order_shuffle - a seeded balanced permutation of the
 * (probe_path x imc_rel x rate) product for ONE repetition.
 *
 * @npath/@nrel/@nrate: the axis sizes.
 * @rep:   the repetition index, mixed into the seed so no two reps share an
 *         order. ds §4 puts `rep` OUTERMOST: a whole matrix is swept, then the
 *         next repetition starts, so a slow thermal drift shows up as a
 *         between-rep difference instead of hiding inside one arm.
 * @seed:  the run seed, recorded in the manifest.
 * @out:   receives @npath * @nrel * @nrate entries, each encoding
 *         (path * @nrel + rel) * @nrate + rate.
 * @max:   capacity of @out.
 *
 * Returns the number written, or -1 when @max is too small. This orders CELLS;
 * the solo/loaded/solo triple inside one cell is never split. PURE.
 */
int db_order_shuffle(int npath, int nrel, int nrate, int rep, uint64_t seed,
                     int *out, int max);

/**
 * db_cell_id - the logical cell identity, "<path>.<rel>.<rate>.r<rep>".
 *
 * Every counter pass of one cell shares this string; `pass_id` is what
 * distinguishes them, and G_PASS_MATCH is what ties them back together.
 * Returns @buf. PURE.
 */
const char *db_cell_id(db_path_t p, db_imc_rel_t r, const char *rate_level,
                       int rep, char *buf, size_t n);

#endif /* DB_PLAN_H */
