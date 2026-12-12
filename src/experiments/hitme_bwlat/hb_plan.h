/**
 * File: src/experiments/hitme_bwlat/hb_plan.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The FROZEN VOCABULARY of the HitMe bw-lat experiment: the axis enums, the
 *   gate bits, the result.csv schema, and the one row struct every writer
 *   fills in. Design spec: doc/specs/2026-08-27-hitme-bwlat-ds.zh.md
 *   (methodology authority -- no measured number may be quoted from it, and
 *   when practice and spec disagree the spec wins).
 *
 *   WHY THE SCHEMA IS A STRING CONSTANT AND NOT A printf IN THE PROBE.
 *   ds section 7.1 freezes the column list. A header typed in one place and a
 *   row typed in another drift silently -- the reducer then reads the wrong
 *   column and every number after it is off by one field with no diagnostic.
 *   HB_CSV_HEADER and hb_row_fmt() are two halves of one contract and
 *   tests/unit/hb_schema_test.c counts the commas of both.
 *
 *   GATE ENCODING: 1 = PASS, 0 = FAIL, in every gate_* column. `admitted` is
 *   1 only when every gate REQUIRED for that row's probe path passed. A
 *   rejected row is KEPT with admitted=0 (ds section 7.1) -- the reducer must
 *   never delete evidence.
 *
 *   No root, no FPGA, no MSR: this header is pure tables and pure formatting.
 */

#ifndef __HB_PLAN_H__
#define __HB_PLAN_H__

#include <stdint.h>
#include <stdio.h>

#define HB_SCHEMA_VERSION 1

/* ---- axes (ds section 4) ------------------------------------------------ */

/* Which requester reaches the S0 home CHA. The `D` of InterCD is the
 * device/CXL hop -- it is NOT a GDIR miss (ds section 1). */
typedef enum { HB_PATH_INTERC = 0, HB_PATH_INTERCD = 1, HB_PATH_N } hb_path_t;

/* Where the pressure lives relative to the probe's home CHA X. */
typedef enum { HB_REL_SAME = 0, HB_REL_DIFF = 1, HB_REL_N } hb_rel_t;

/* The window a cell's numbers came from. The two solo windows bracket the
 * loaded one; the loaded baseline is their interpolation (ds section 5.2). */
typedef enum { HB_WIN_SOLO_BEFORE = 0, HB_WIN_LOADED, HB_WIN_SOLO_AFTER,
               HB_WIN_N } hb_win_t;

/* The CHA counter passes. Four slots per box, so the instrument list of
 * ds section 5.1 does not fit in one program; each pass re-runs the same
 * logical cell on a DISJOINT fresh probe bank (ds section 5.1). */
typedef enum { HB_PASS_H = 0,   /* HitMe / dir / clock  -- the gate pass    */
               HB_PASS_Q,       /* TOR inserts+occupancy / RRQ route        */
               HB_PASS_S,       /* snoops sent / snoop response / OSB       */
               HB_PASS_N } hb_pass_t;

const char *hb_path_name(hb_path_t p);
const char *hb_rel_name(hb_rel_t r);
const char *hb_win_name(hb_win_t w);
const char *hb_pass_name(hb_pass_t p);

/* The construction that leaves a STALE HitMe entry on S0 CHA X (ds 3.1).
 * Both variants are `S0 store -> S1 load (forward allocates the entry)`; they
 * differ only in how the S1 copy is removed so the probe's request actually
 * reaches the home CHA instead of hitting in a private cache:
 *
 *   HB_CONS_FLUSH  a CLFLUSH issued from the HOME socket. This is the ds's
 *                  own wording (3.1). It is also the variant that could
 *                  deallocate the entry -- CLFLUSH reaches the home CHA -- so
 *                  Phase 0 has to MEASURE that the entry survives.
 *   HB_CONS_EVICT  a silent capacity self-evict on the requester socket. The
 *                  directory is left stale by construction (nothing tells the
 *                  home a clean line was dropped). This is the shape the
 *                  `warm_e_fwd` arm of hitme_warm_cold_probe already uses.
 *
 * Neither is assumed: --construct picks one and G_PROBE_STALE decides.
 */
typedef enum { HB_CONS_FLUSH = 0, HB_CONS_EVICT = 1, HB_CONS_N } hb_cons_t;
const char *hb_cons_name(hb_cons_t c);

/* ---- gates (ds section 5.3) --------------------------------------------- */
enum {
    HB_G_PROBE_HIT    = 1u << 0,
    HB_G_PROBE_ROUTE  = 1u << 1,
    HB_G_PROBE_STALE  = 1u << 2,
    HB_G_INTERC_LOCAL = 1u << 3,
    HB_G_INTERCD_CACHE= 1u << 4,
    HB_G_PRESS_HIT    = 1u << 5,
    HB_G_PRESS_STAB   = 1u << 6,
    HB_G_NO_SYNC      = 1u << 7,
    HB_G_ATTEMPT      = 1u << 8,
    HB_G_CHA_REL      = 1u << 9,
    HB_G_IMC_BALANCE  = 1u << 10,
    HB_G_SET_SPLIT    = 1u << 11,
    HB_G_RATE         = 1u << 12,
    HB_G_PASS_MATCH   = 1u << 13,
    HB_G_SOLO_DRIFT   = 1u << 14,
    HB_G_FREQ         = 1u << 15,
    /* G_IDLE has no column of its own: ds section 7.1 freezes the header and
     * a parked cell's pressure_{lookup,hit,dir}_mops ARE the idle envelope,
     * so the check is expressible from columns that already exist. It is
     * still evaluated and reported -- see report.txt and the README. */
    HB_G_IDLE         = 1u << 16
};
#define HB_G_ALL_MASK  ((1u << 17) - 1u)

/* The gates a row must pass to be admitted, by probe path: the InterC local-
 * hit gate is meaningless for a device requester and the DCOH gate is
 * meaningless for a core requester, so neither is required of the other. */
uint32_t hb_required_gates(hb_path_t p);

/* "probe_hit,press_stab,..." -- the FAILED gates of @mask (which is a set of
 * PASSED gates), into @buf. Returns @buf. For report.txt and stderr. */
char *hb_gates_failed_str(uint32_t passed, uint32_t required,
                          char *buf, size_t n);

/* ---- the frozen result.csv schema (ds section 7.1) ---------------------- */

#define HB_CSV_HEADER \
"schema_version,run_id,git_sha,host_id,boot_id,mapping_epoch,logical_cell_id,pass_id,cell_id,rep,seed," \
"probe_path,probe_requester,probe_estimator,cha_rel,probe_cha,probe_imc," \
"pressure_cha_weight_id,pressure_imc_weight_id,probe_set_half,pressure_set_half," \
"probe_batch_id,probe_batch_entries,probe_entry_age_p50_ns,probe_entry_age_p99_ns," \
"pressure_topology_id,pressure_target_frac,pressure_target_attempt_mops," \
"pressure_s0_completed_writes,pressure_s1_completed_writes,pressure_elapsed_ns," \
"pressure_attempt_mops,pressure_lookup_mops,pressure_hit_mops,pressure_dir_mops," \
"pressure_hit_per_lookup,pressure_hit_efficiency,pressure_zero_bin_frac,pressure_hit_cv," \
"sample_id,sample_ops,sample_ticks,sample_ns,probe_local_hit,solo_interp_ns,delta_sample_ns," \
"cha_lookup,cha_hit,cha_dir,cha_tor_ins,cha_tor_occ,cha_rrq_ins,cha_snoop_rsp_i," \
"m2m_imc_reads,m2m_dir_lookup,imc_cas_rd_total,imc_cas_wr_total,imc_cas_vector," \
"device_completed_ops,device_serial_cycles,device_hint,dcoh_hit,dcoh_evict," \
"core_cycles,core_ref_cycles,temperature_c," \
"gate_probe_hit,gate_probe_route,gate_probe_stale,gate_interc_local,gate_intercd_cache," \
"gate_press_hit,gate_press_stability,gate_no_sync,gate_attempt,gate_cha_rel," \
"gate_imc_balance,gate_set_split,gate_rate,gate_pass_match,gate_solo_drift,gate_freq,admitted"

#define HB_CSV_NCOL 83

/* The identity part of a row -- everything constant across one cell. Kept as
 * its own struct so the per-sample writer copies a pointer, not 40 fields. */
typedef struct {
    const char *run_id, *git_sha, *host_id, *boot_id, *mapping_epoch;
    const char *logical_cell_id, *cell_id;
    int         pass_id;
    int         rep;
    uint64_t    seed;

    hb_path_t   probe_path;
    const char *probe_requester;   /* "s1_core:36" / "device_port1"        */
    const char *probe_estimator;   /* "host_tsc_load" / "tgen_cycles_read" */
    hb_rel_t    cha_rel;
    int         probe_cha;
    int         probe_imc;         /* -1 when the pool spans boxes          */

    const char *pressure_cha_weight_id;
    const char *pressure_imc_weight_id;
    int         probe_set_half, pressure_set_half;

    const char *probe_batch_id;
    int         probe_batch_entries;
    double      probe_entry_age_p50_ns, probe_entry_age_p99_ns;

    const char *pressure_topology_id;
    const char *pressure_target_frac;      /* "parked" / "0.500" / "unpaced" */
    double      pressure_target_attempt_mops;

    uint64_t    pressure_s0_completed_writes, pressure_s1_completed_writes;
    uint64_t    pressure_elapsed_ns;
    double      pressure_attempt_mops, pressure_lookup_mops;
    double      pressure_hit_mops, pressure_dir_mops;
    double      pressure_hit_per_lookup, pressure_hit_efficiency;
    double      pressure_zero_bin_frac, pressure_hit_cv;

    /* Window counters, per op of the probe where a per-op figure is meant. */
    double      cha_lookup, cha_hit, cha_dir, cha_tor_ins, cha_tor_occ;
    double      cha_rrq_ins, cha_snoop_rsp_i;
    double      m2m_imc_reads, m2m_dir_lookup;
    double      imc_cas_rd_total, imc_cas_wr_total;
    const char *imc_cas_vector;            /* "box:delta;box:delta" sorted   */

    uint64_t    device_completed_ops, device_serial_cycles;
    const char *device_hint;               /* "rd_nc" / "-"                  */
    double      dcoh_hit, dcoh_evict;      /* -1 = unsupported               */

    uint64_t    core_cycles, core_ref_cycles;
    double      temperature_c;             /* -1 = not read                  */

    uint32_t    gates_passed;              /* HB_G_* bits that PASSED        */
} hb_cell_t;

/* One probe sample (InterC) or one serialized block (InterCD). */
typedef struct {
    int      sample_id;
    uint64_t sample_ops;      /* 1 for a host load; the block size for device */
    uint64_t sample_ticks;    /* host TSC ticks, or FPGA PLD cycles           */
    double   sample_ns;
    int      probe_local_hit; /* 1 = classified as a private-cache hit        */
    double   solo_interp_ns;
    double   delta_sample_ns; /* sample_ns - solo_interp_ns                   */
} hb_sample_t;

/* Write HB_CSV_HEADER + '\n' to @f. */
void hb_csv_header(FILE *f);

/* Write ONE row. @admitted is computed here from @c->gates_passed and
 * hb_required_gates(@c->probe_path) -- never passed in, so a caller cannot
 * admit a row whose gates failed. */
void hb_csv_row(FILE *f, const hb_cell_t *c, const hb_sample_t *s);

/* The number of commas+1 in @line. For the schema test and for a reducer
 * sanity check at load time. */
int hb_csv_ncol(const char *line);

#endif /* __HB_PLAN_H__ */
