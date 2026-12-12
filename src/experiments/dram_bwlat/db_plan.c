/**
 * File: src/experiments/dram_bwlat/db_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Implementation of db_plan.h -- the vocabulary, the matrix, the gates and
 *   the frozen CSV schema of doc/specs/2026-08-28-dram-bwlat-ds.zh.md.
 *
 *   PURE. No hardware, no I/O, no allocation, no libc beyond string/math.
 *   tests/unit/dram_bwlat_plan_test.c drives every function here.
 */

#include "db_plan.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the four requester paths ------------------------------------------ */

/* One table, four rows, so a new path cannot be added to one accessor and
 * forgotten in the next. Column order matches the ds §3.1 table. */
static const struct {
    const char *name;
    int         is_device;
    int         home_socket;
    int         requester_socket;
    const char *requester_kind;
    const char *probe_opcode;
} DB_PATHS[DB_PATH_N] = {
    { "IntraC",  0, 1, 1, "host_core",  "load"   },
    { "InterC",  0, 0, 1, "host_core",  "load"   },
    { "InterD",  1, 1, 1, "cxl_device", "RdCurr" },
    { "InterCD", 1, 0, 1, "cxl_device", "RdCurr" },
};

static int path_ok(db_path_t p) { return p >= 0 && p < DB_PATH_N; }

const char *db_path_name(db_path_t p)
{
    return path_ok(p) ? DB_PATHS[p].name : "?";
}

int db_path_parse(const char *s, db_path_t *out)
{
    if (!s || !out) return -1;
    for (int i = 0; i < DB_PATH_N; i++) {
        if (strcasecmp(s, DB_PATHS[i].name) == 0) { *out = (db_path_t)i; return 0; }
    }
    return -1;
}

int db_path_is_device(db_path_t p)
{
    return path_ok(p) ? DB_PATHS[p].is_device : 0;
}

int db_path_home_socket(db_path_t p)
{
    return path_ok(p) ? DB_PATHS[p].home_socket : -1;
}

int db_path_requester_socket(db_path_t p)
{
    return path_ok(p) ? DB_PATHS[p].requester_socket : -1;
}

const char *db_path_requester_kind(db_path_t p)
{
    return path_ok(p) ? DB_PATHS[p].requester_kind : "?";
}

const char *db_path_probe_opcode(db_path_t p)
{
    return path_ok(p) ? DB_PATHS[p].probe_opcode : "?";
}

/* ---- the IMC relation --------------------------------------------------- */

static const struct {
    const char *cli;
    const char *name;
    const char *label;
} DB_RELS[DB_IMC_REL_N] = {
    { "same", "same_imc",      "same IMC"      },
    { "diff", "different_imc", "different IMC" },
};

static int rel_ok(db_imc_rel_t r) { return r >= 0 && r < DB_IMC_REL_N; }

const char *db_imc_rel_cli(db_imc_rel_t r)
{
    return rel_ok(r) ? DB_RELS[r].cli : "?";
}

const char *db_imc_rel_name(db_imc_rel_t r)
{
    return rel_ok(r) ? DB_RELS[r].name : "?";
}

const char *db_imc_rel_label(db_imc_rel_t r)
{
    return rel_ok(r) ? DB_RELS[r].label : "?";
}

int db_imc_rel_parse(const char *s, db_imc_rel_t *out)
{
    if (!s || !out) return -1;
    for (int i = 0; i < DB_IMC_REL_N; i++) {
        if (strcasecmp(s, DB_RELS[i].cli) == 0 ||
            strcasecmp(s, DB_RELS[i].name) == 0 ||
            strcasecmp(s, DB_RELS[i].label) == 0) {
            *out = (db_imc_rel_t)i;
            return 0;
        }
    }
    /* "different" on its own is the one abbreviation worth accepting: it is
     * how the legend and the prose spell the arm. "SS"/"SD"/"DS"/"DD" are NOT
     * accepted -- they are the sibling experiment's vocabulary and letting one
     * through here is how the two experiments' CSVs would merge by accident. */
    if (strcasecmp(s, "different") == 0) { *out = DB_IMC_DIFF; return 0; }
    return -1;
}

/* ---- the rate ladder ---------------------------------------------------- */

const double DB_RUNGS[DB_NRUNG] = {
    DB_RUNG_PARKED, 0.10, 0.25, 0.50, 0.70, 0.85, 0.95
};

const char *db_rung_name(double frac, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    if (frac == DB_RUNG_PARKED)       snprintf(buf, n, "parked");
    else if (frac == DB_RUNG_UNPACED) snprintf(buf, n, "unpaced");
    else                              snprintf(buf, n, "%.2f", frac);
    return buf;
}

int db_rung_parse(const char *s, double *out)
{
    if (!s || !out) return -1;
    if (strcasecmp(s, "parked") == 0)  { *out = DB_RUNG_PARKED;  return 0; }
    if (strcasecmp(s, "unpaced") == 0) { *out = DB_RUNG_UNPACED; return 0; }
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || (end && *end) || !(v > 0.0) || v > 1.0) return -1;
    *out = v;
    return 0;
}

int db_ladder_targets(double ceiling_m, double ceiling_d, double *out)
{
    if (!out) return -1;
    if (!(ceiling_m > 0.0) || !isfinite(ceiling_m)) return -1;
    if (!(ceiling_d > 0.0) || !isfinite(ceiling_d)) return -1;
    const double c = ceiling_m < ceiling_d ? ceiling_m : ceiling_d;
    for (int i = 0; i < DB_NRUNG; i++) {
        out[i] = (DB_RUNGS[i] == DB_RUNG_PARKED) ? 0.0 : DB_RUNGS[i] * c;
    }
    return 0;
}

/* ---- the common home-CHA set C ------------------------------------------ */

/* FNV-1a over the member list, so a set's identity travels in the CSV and the
 * reducer can refuse to join two cells built over different sets. */
static uint64_t set_hash(const int *cha, int n)
{
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < n; i++) {
        uint32_t v = (uint32_t)cha[i];
        for (int b = 0; b < 4; b++) {
            h ^= (uint64_t)((v >> (8 * b)) & 0xffu);
            h *= 1099511628211ULL;
        }
    }
    return h;
}

static int reach_at(const uint8_t *reach, int nbox, int cha, int box)
{
    return reach[(size_t)cha * (size_t)nbox + (size_t)box] != 0;
}

int db_common_cha_set(const uint8_t *reach, int ncha, int nbox,
                      int box_m, int box_d,
                      const int *restrict_to, int nrestrict, int max_n,
                      db_cha_set_t *out)
{
    if (!reach || !out) return -1;
    if (ncha <= 0 || ncha > PLAT_CHA_MAX) return -1;
    if (nbox <= 0) return -1;
    if (box_m < 0 || box_m >= nbox) return -1;
    if (box_d < 0 || box_d >= nbox) return -1;
    if (box_m == box_d) return -1;
    if (nrestrict < 0 || (nrestrict > 0 && !restrict_to)) return -1;
    if (max_n < 0) return -1;

    memset(out, 0, sizeof(*out));

    int full[PLAT_CHA_MAX];
    int nfull = 0;
    for (int c = 0; c < ncha; c++) {
        if (reach_at(reach, nbox, c, box_m) && reach_at(reach, nbox, c, box_d))
            full[nfull++] = c;
    }

    if (nrestrict > 0) {
        /* A member outside C is an ERROR, never a silent drop. */
        for (int i = 0; i < nrestrict; i++) {
            int found = 0;
            for (int j = 0; j < nfull; j++)
                if (full[j] == restrict_to[i]) { found = 1; break; }
            if (!found) return -1;
        }
        /* Keep C's own order (ascending), not the caller's argument order. */
        int keep[PLAT_CHA_MAX];
        int nkeep = 0;
        for (int j = 0; j < nfull; j++) {
            for (int i = 0; i < nrestrict; i++)
                if (full[j] == restrict_to[i]) { keep[nkeep++] = full[j]; break; }
        }
        memcpy(full, keep, (size_t)nkeep * sizeof(int));
        nfull = nkeep;
    }

    if (max_n > 0 && nfull > max_n) nfull = max_n;

    out->n = nfull;
    memcpy(out->cha, full, (size_t)nfull * sizeof(int));
    out->set_id = set_hash(out->cha, out->n);
    return nfull;
}

long db_read_reach(const char *path, const char *epoch, int sock,
                   uint8_t *reach, int ncha, int nbox)
{
    if (!path || !epoch || !reach) return -1;
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "REFUSED: cannot read %s\n", path); return -1; }
    char line[512];
    long n = 0;
    if (!fgets(line, sizeof(line), f)) { fclose(f); return -1; }   /* header */
    while (fgets(line, sizeof(line), f)) {
        char ep[192];
        int s, cha, box, imc_id, cand, ver, ready;
        double pur;
        if (sscanf(line, "%191[^,],%d,%d,%d,%d,%d,%d,%lf,%d",
                   ep, &s, &cha, &box, &imc_id, &cand, &ver, &pur, &ready) != 9)
            continue;
        if (strcmp(ep, epoch) != 0) continue;
        if (s != sock || !ready || ver <= 0) continue;
        if (cha < 0 || cha >= ncha || box < 0 || box >= nbox) continue;
        reach[cha * nbox + box] = 1;
        n++;
    }
    fclose(f);
    return n;
}

int db_pick_alt_box(const uint8_t *reach, int ncha, int nbox, int box_m)
{
    if (!reach || ncha <= 0 || ncha > PLAT_CHA_MAX) return -1;
    if (nbox <= 0 || box_m < 0 || box_m >= nbox) return -1;

    int best = -1, best_n = 0;
    for (int b = 0; b < nbox; b++) {
        if (b == box_m) continue;
        int n = 0;
        for (int c = 0; c < ncha; c++)
            if (reach_at(reach, nbox, c, box_m) && reach_at(reach, nbox, c, b)) n++;
        if (n > best_n) { best_n = n; best = b; }
    }
    return best_n > 0 ? best : -1;
}

int db_uniform_weights(const db_cha_set_t *c, double *out, int max)
{
    if (!c || !out || c->n <= 0 || max < c->n) return -1;
    const double w = 1.0 / (double)c->n;
    for (int i = 0; i < c->n; i++) out[i] = w;
    return 0;
}

double db_cha_vector_l1(const double *a, const double *b, int n)
{
    if (!a || !b || n <= 0) return 0.0;
    double s = 0.0;
    for (int i = 0; i < n; i++) s += fabs(a[i] - b[i]);
    return s;
}

double db_cha_vector_maxdev(const double *a, int n, double target)
{
    if (!a || n <= 0 || !(target > 0.0)) return 0.0;
    double worst = 0.0;
    for (int i = 0; i < n; i++) {
        const double d = fabs(a[i] - target) / target;
        if (d > worst) worst = d;
    }
    return worst;
}

/* ---- gates -------------------------------------------------------------- */

const char *db_gate_name(unsigned bit)
{
    switch (bit) {
    case DB_G_PATH:        return "G_PATH";
    case DB_G_IMC_TARGET:  return "G_IMC_TARGET";
    case DB_G_CHA_COVER:   return "G_CHA_COVER";
    case DB_G_CHA_UNIFORM: return "G_CHA_UNIFORM";
    case DB_G_CHA_MATCH:   return "G_CHA_MATCH";
    case DB_G_DISJOINT:    return "G_DISJOINT";
    case DB_G_RATE:        return "G_RATE";
    case DB_G_PASS_MATCH:  return "G_PASS_MATCH";
    case DB_G_SOLO_DRIFT:  return "G_SOLO_DRIFT";
    case DB_G_DEVICE:      return "G_DEVICE";
    case DB_G_IDLE:        return "G_IDLE";
    default:               return "?";
    }
}

void db_thresh_default(db_thresh_t *t)
{
    if (!t) return;
    memset(t, 0, sizeof(*t));
    t->path_dir_lo        = 0.30;
    t->path_dir_hi        = 3.00;
    t->path_hit_max       = 0.15;
    t->path_cas_lo        = 0.20;
    t->path_cas_hi        = 4.00;
    t->dev_path_floor_ns  = 200.0;
    t->host_path_floor_ns = 60.0;
    t->imc_share_min      = 0.90;
    t->imc_other_max      = 0.10;
    t->cha_leak_max       = 0.05;
    t->cha_maxdev         = 0.20;
    t->cha_match_l1       = 0.05;
    t->rate_lo            = 0.90;
    t->rate_hi            = 1.10;
    t->pass_ops_rel       = 0.05;
    t->pass_time_rel      = 0.05;
    t->pass_freq_rel      = 0.02;
    t->solo_drift_ns      = 3.0;
    t->solo_drift_rel     = 0.03;
    t->solo_drift_dev_ns  = 20.0;
    t->solo_drift_dev_rel = 0.03;
    t->dev_resp_rel       = 0.001;
    t->dev_dcoh_max       = 0.02;
    t->idle_frac_max      = 0.20;
    t->idle_parked_gbps   = 0.50;
    t->idle_ambient_frac  = 0.10;
    t->witness_ambient_frac = 0.20;
}

/* A metric the run could not measure arrives as NaN. Judging NaN with < or >
 * is always false, so a missing witness would silently PASS every gate. Route
 * every comparison through these two helpers instead: a NaN fails. */
static int below(double v, double lo) { return !(v >= lo); }
static int above(double v, double hi) { return !(v <= hi); }

unsigned db_gates(const db_metrics_t *m, const db_thresh_t *t)
{
    if (!m || !t) return DB_G_ALL;

    unsigned f = m->inherited;
    const int parked = (m->target_frac == DB_RUNG_PARKED);

    /* G_PATH -- the probe is a cold DRAM service. The two kinds of probe are
     * judged on different witnesses; see dev_path_floor_ns in db_plan.h. */
    if (below(m->probe_solo_p50_ns,
              db_path_is_device(m->path) ? t->dev_path_floor_ns
                                         : t->host_path_floor_ns))
        f |= DB_G_PATH;
    /* Can the per-op witnesses be measured at all in this cell? */
    const int blind = !(m->probe_rate > 0.0) ||
                      (m->ambient_dir_rate / m->probe_rate > t->witness_ambient_frac);
    /* EVERY per-op witness obeys `blind`, the HitMe ratio included. It has the
     * same denominator as the others, and on a device cell that denominator is
     * ~256 ops against an ambient of 10^5/s: all 84 device cells of the
     * 2026-08-28 v4 campaign read a HitMe ratio between 7.8 and 35.5 -- for a
     * probe whose own solo latency (395-450 ns) says plainly that nothing
     * answered it from a cache. */
    if (m->witness_pass && !blind && above(m->probe_hit_per_op, t->path_hit_max))
        f |= DB_G_PATH;
    if (!db_path_is_device(m->path) && m->witness_pass && !blind && !m->perop_na) {
        /* The per-op ratios are the ds's own wording for this gate, and they
         * stay -- but as a GROSS-ERROR band, because after the ambient
         * correction their spread is set by foreign traffic rather than by the
         * path. A probe answered by a cache reads near 0 here AND fails the
         * latency floor above; a cell that merely shared the machine with
         * somebody reads 1.5 or -2 and is rejected by G_IDLE, under the name
         * of what actually happened. Only the witness pass has these counters
         * programmed at all. */
        if (below(m->probe_dir_per_op, t->path_dir_lo) ||
            above(m->probe_dir_per_op, t->path_dir_hi) ||
            below(m->probe_cas_per_op, t->path_cas_lo) ||
            above(m->probe_cas_per_op, t->path_cas_hi))
            f |= DB_G_PATH;
    }

    /* The placement witnesses only mean anything when pressure is actually
     * running. A parked cell issues no pressure op, so its CHA vector and its
     * IMC share are empty by construction, not wrong. */
    if (!parked && m->witness_pass) {
        if (below(m->imc_share, t->imc_share_min) ||
            above(m->imc_other, t->imc_other_max))
            f |= DB_G_IMC_TARGET;

        if (m->cha_zero_members > 0 || above(m->cha_leak, t->cha_leak_max))
            f |= DB_G_CHA_COVER;

        if (m->cha_n <= 0 || above(m->cha_maxdev, t->cha_maxdev))
            f |= DB_G_CHA_UNIFORM;
    }

    /* G_DISJOINT is a pool-construction fact, judged in every pass. */
    if (!m->disjoint_ok) f |= DB_G_DISJOINT;

    /* G_RATE -- ds §5 judges only the non-parked cells. `unpaced` has no
     * target to hit, so it is exempt too: it IS the ceiling measurement. */
    if (!parked && m->target_frac != DB_RUNG_UNPACED) {
        if (!(m->target_bps > 0.0)) {
            f |= DB_G_RATE;
        } else {
            const double r = m->achieved_bps / m->target_bps;
            if (below(r, t->rate_lo) || above(r, t->rate_hi)) f |= DB_G_RATE;
        }
    }

    /* G_PASS_MATCH -- the reference pass reports 0 for all three. */
    if (above(m->pass_ops_rel, t->pass_ops_rel) ||
        above(m->pass_time_rel, t->pass_time_rel) ||
        above(m->pass_freq_rel, t->pass_freq_rel))
        f |= DB_G_PASS_MATCH;

    /* G_SOLO_DRIFT -- device paths get their own, wider absolute allowance. */
    {
        const int dev = db_path_is_device(m->path);
        const double abs_ok = dev ? t->solo_drift_dev_ns  : t->solo_drift_ns;
        const double rel_ok = dev ? t->solo_drift_dev_rel : t->solo_drift_rel;
        const double a = m->solo_before_ns, b = m->solo_after_ns;
        const double drift = fabs(a - b);
        const double base  = (a + b) * 0.5;
        double allow = abs_ok;
        if (base > 0.0 && rel_ok * base > allow) allow = rel_ok * base;
        if (!isfinite(drift) || drift > allow) f |= DB_G_SOLO_DRIFT;
    }

    /* G_DEVICE -- a no-op on the two host paths (dev_issued == 0). */
    if (db_path_is_device(m->path)) {
        if (m->dev_issued == 0) {
            f |= DB_G_DEVICE;
        } else {
            const double miss = (double)(m->dev_issued > m->dev_resp
                                         ? m->dev_issued - m->dev_resp
                                         : m->dev_resp - m->dev_issued);
            if (above(miss / (double)m->dev_issued, t->dev_resp_rel) ||
                above(m->dev_dcoh_frac, t->dev_dcoh_max) ||
                !m->dev_cleanup_ok)
                f |= DB_G_DEVICE;
        }
    }

    /* G_IDLE -- how far the two solo windows disagree, as a fraction of the
     * loaded window's own read-CAS rate. A parked cell's loaded window IS a
     * solo window, so there is no ratio to form. */
    if (m->witness_pass) {
        /* (a) foreign traffic large enough to change the LOAD this cell was
         *     measuring. Not "large enough to blind the witness" -- that is
         *     witness_ambient_frac, and it sets witness_blind, not a gate. */
        if (!parked && m->loaded_cas_rd > 0.0 &&
            above(m->ambient_cas_rate / m->loaded_cas_rd, t->idle_ambient_frac))
            f |= DB_G_IDLE;
        /* (b) the two solo windows disagreeing with each other, or -- when
         *     parked -- a net that should be zero and is not. */
        if (parked) {
            if (above(fabs(m->parked_net_bps) / 1e9, t->idle_parked_gbps))
                f |= DB_G_IDLE;
        } else if (!(m->loaded_cas_rd > 0.0)) {
            f |= DB_G_IDLE;
        } else if (above(m->solo_cas_rd / m->loaded_cas_rd, t->idle_frac_max)) {
            f |= DB_G_IDLE;
        }
    }

    return f;
}

const char *db_reject_reason(unsigned flags)
{
    if (flags == 0) return "";
    for (unsigned b = 1; b <= DB_G_IDLE; b <<= 1)
        if (flags & b) return db_gate_name(b);
    return "?";
}

/* ---- the frozen CSV row ------------------------------------------------- */

/* One %.6g field, or the empty string for NaN -- a counter the run could not
 * open must never read back as a measured zero. */
static int put_d(char *buf, size_t n, size_t off, double v)
{
    if (isnan(v)) return snprintf(buf + (off < n ? off : n), off < n ? n - off : 0, ",");
    return snprintf(buf + (off < n ? off : n), off < n ? n - off : 0, ",%.6g", v);
}

int db_row_fmt(const db_row_t *r, char *buf, size_t n)
{
    if (!r || !buf) return -1;

    size_t off = 0;
    int k;

#define APPEND(...)                                                            \
    do {                                                                       \
        k = snprintf(buf + (off < n ? off : n), off < n ? n - off : 0,          \
                     __VA_ARGS__);                                             \
        if (k < 0) return -1;                                                   \
        off += (size_t)k;                                                       \
    } while (0)
#define APPEND_D(v)                                                            \
    do {                                                                       \
        k = put_d(buf, n, off, (v));                                            \
        if (k < 0) return -1;                                                   \
        off += (size_t)k;                                                       \
    } while (0)
#define S(p) ((p) ? (p) : "")

    /* ds §7's block, in ds order. */
    APPEND("%d", DB_SCHEMA_VERSION);
    APPEND(",%s", S(r->run_id));
    APPEND(",%s", S(r->logical_cell_id));
    APPEND(",%d", r->rep);
    APPEND(",%s", db_path_name(r->path));
    APPEND(",%s", db_path_requester_kind(r->path));
    APPEND(",%d", r->requester_socket);
    APPEND(",%d", r->home_socket);
    APPEND(",%s", db_imc_rel_name(r->rel));
    APPEND(",%d", r->imc_box_m);
    APPEND(",%d", r->pressure_imc_box);
    APPEND(",%s", S(r->common_cha_set));
    APPEND(",%s", S(r->probe_cha_vector));
    APPEND(",%s", S(r->pressure_cha_vector));
    APPEND(",%s", S(r->rate_level));
    APPEND_D(r->target_dram_gbps);
    APPEND_D(r->pressure_dram_gbps);
    APPEND(",%llu", (unsigned long long)r->pressure_completed_ops);
    APPEND_D(r->phase_time_ns);
    APPEND_D(r->net_dir_lookup);
    APPEND_D(r->net_hitme_hit);
    APPEND_D(r->net_imc_cas_rd);
    APPEND_D(r->net_m2m_reads);
    APPEND_D(r->solo_before_ns);
    APPEND_D(r->loaded_latency_ns);
    APPEND_D(r->solo_after_ns);
    APPEND_D(r->solo_interp_ns);
    APPEND_D(r->delta_latency_ns);
    APPEND(",%llu", (unsigned long long)r->device_cmds);
    APPEND(",%llu", (unsigned long long)r->device_bstat);
    APPEND_D(r->device_dcoh);
    APPEND(",0x%x", r->gate_mask);
    APPEND(",%d", r->admitted ? 1 : 0);
    APPEND(",%s", S(r->reject_reason));

    /* this implementation's additions */
    APPEND(",%s", S(r->git_sha));
    APPEND(",%s", S(r->host_id));
    APPEND(",%s", S(r->boot_id));
    APPEND(",%s", S(r->mapping_epoch));
    APPEND(",%s", S(r->map_sha));
    APPEND(",%llu", (unsigned long long)r->imc_model_id);
    APPEND(",%s", S(r->pass_id));
    APPEND(",%ld", r->cell_seq);
    APPEND(",%d", r->order_idx);
    APPEND(",%d", r->probe_cpu);
    APPEND(",%d", r->pressure_cpu_n);
    APPEND(",%s", db_path_probe_opcode(r->path));
    APPEND(",%d", r->imc_box_d);
    APPEND(",%llu", (unsigned long long)r->cha_set_id);
    APPEND(",%llu", (unsigned long long)r->cha_weight_id);
    APPEND(",%llu", (unsigned long long)r->probe_pool_id);
    APPEND(",%llu", (unsigned long long)r->pressure_pool_id);
    APPEND(",%llu", (unsigned long long)r->pool_window_set_id);
    APPEND(",%d", r->rate_level_idx);
    APPEND_D(r->pressure_target_frac);
    APPEND_D(r->pressure_achieved_mops);
    APPEND_D(r->pressure_cha_leak);
    APPEND_D(r->pressure_cha_maxdev);
    APPEND(",%d", r->pressure_cha_zero_members);
    APPEND_D(r->imc_target_share);
    APPEND_D(r->imc_other_share);
    APPEND(",%ld", r->probe_samples);
    APPEND_D(r->probe_dir_per_op);
    APPEND_D(r->probe_hit_per_op);
    APPEND_D(r->probe_cas_per_op);
    APPEND_D(r->ambient_ns);
    APPEND_D(r->ambient_dir_per_s);
    APPEND_D(r->ambient_hit_per_s);
    APPEND_D(r->ambient_cas_per_s);
    APPEND(",%d", r->witness_blind ? 1 : 0);
    APPEND_D(r->parked_net_gbps);
    APPEND_D(r->loaded_p25_ns);
    APPEND_D(r->loaded_p50_ns);
    APPEND_D(r->loaded_p75_ns);
    APPEND_D(r->loaded_p95_ns);
    APPEND_D(r->loaded_p99_ns);
    APPEND_D(r->solo_before_p25_ns);
    APPEND_D(r->solo_before_p75_ns);
    APPEND_D(r->solo_after_p25_ns);
    APPEND_D(r->solo_after_p75_ns);
    APPEND_D(r->net_imc_cas_wr);
    APPEND_D(r->net_imc_rpq_inserts);
    APPEND_D(r->net_imc_rpq_occupancy);
    APPEND_D(r->cha_tor_inserts);
    APPEND_D(r->cha_tor_occupancy);
    APPEND(",%llu", (unsigned long long)r->device_resp);
    APPEND(",%d", r->device_cleanup_ok ? 1 : 0);
    APPEND_D(r->probe_core_khz);
    APPEND(",%lld", r->pf_0x1a4);
    APPEND(",%d", r->witness_pass ? 1 : 0);

#undef S
#undef APPEND_D
#undef APPEND

    return (int)off;
}

int db_csv_count_fields(const char *line)
{
    if (!line) return -1;
    int n = 1;
    for (const char *p = line; *p; p++)
        if (*p == ',') n++;
    return n;
}

long db_round_down_mult(long v, long m)
{
    if (m <= 0 || v <= 0) return 0;
    return (v / m) * m;
}

/* ---- cell order --------------------------------------------------------- */

/* splitmix64: a self-contained, reproducible PRNG. The order has to be
 * replayable from (seed, rep) alone -- the manifest records both, and a
 * reviewer must be able to regenerate the sweep order without the binary. */
static uint64_t sm64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

int db_order_shuffle(int npath, int nrel, int nrate, int rep, uint64_t seed,
                     int *out, int max)
{
    if (npath <= 0 || nrel <= 0 || nrate <= 0 || !out) return -1;
    const long total = (long)npath * (long)nrel * (long)nrate;
    if (total > (long)max) return -1;

    for (long i = 0; i < total; i++) out[i] = (int)i;

    uint64_t s = seed ^ (0x5DEECE66DULL * (uint64_t)(rep + 1));
    for (long i = total - 1; i > 0; i--) {
        const long j = (long)(sm64(&s) % (uint64_t)(i + 1));
        const int tmp = out[i]; out[i] = out[j]; out[j] = tmp;
    }
    return (int)total;
}

const char *db_cell_id(db_path_t p, db_imc_rel_t r, const char *rate_level,
                       int rep, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    snprintf(buf, n, "%s.%s.%s.r%d", db_path_name(p), db_imc_rel_cli(r),
             rate_level ? rate_level : "?", rep);
    return buf;
}
