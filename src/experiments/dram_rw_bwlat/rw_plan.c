/**
 * File: src/experiments/dram_rw_bwlat/rw_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md
 *                §2, §3.1, §4, §5.2, §7.1.
 *
 *   The pure half of the experiment: the two added axes, the two added gates
 *   and the frozen row. No hardware, no I/O, no allocation -- tests/unit
 *   drives all of it with no root, no PMU and no FPGA.
 */

#include "rw_plan.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* ---- traffic_dir -------------------------------------------------------- */

const char *rw_dir_name(rw_dir_t d)
{
    switch (d) {
    case RW_DIR_READ:  return "read";
    case RW_DIR_WRITE: return "write";
    default:           return "?";
    }
}

int rw_dir_parse(const char *s, rw_dir_t *out)
{
    if (!s || !out) return -1;
    if (!strcasecmp(s, "read"))  { *out = RW_DIR_READ;  return 0; }
    if (!strcasecmp(s, "write")) { *out = RW_DIR_WRITE; return 0; }
    return -1;
}

const char *rw_press_opcode(rw_dir_t d)
{
    switch (d) {
    case RW_DIR_READ:  return "scatter_read";
    /* ds §2.1: two 32 B stream stores per line, never one 8-byte MOVNTI. A
     * partial line lets the iMC turn the write into a read-modify-write, and
     * the READ CAS that produces would land on the WRITE panel's x. */
    case RW_DIR_WRITE: return "nt_store";
    default:           return "?";
    }
}

const char *rw_x_witness(rw_dir_t d)
{
    switch (d) {
    case RW_DIR_READ:  return "imc_cas_rd";
    case RW_DIR_WRITE: return "imc_cas_wr";
    default:           return "?";
    }
}

/* ---- the four probes (ds §2.2) ------------------------------------------ */

const char *rw_probe_opcode(rw_dir_t probe_dir, db_path_t p)
{
    const int dev = db_path_is_device(p);
    if (probe_dir == RW_DIR_WRITE)
        /* TGEN_HINT_WR_NC on a FULL 64 B line. `WOWrInvF`, NEVER `WrCur` --
         * that is a CXL 3.0 opcode and this is a CXL 1.1/2.0 IP, so it is not
         * reachable through any hint (rw_plan.h, doc/fpga_spec.md §4.7). */
        return dev ? "WOWrInvF" : "clflush_writeback";
    return dev ? "RdCurr" : "load";
}

const char *rw_probe_completion(rw_dir_t probe_dir, db_path_t p)
{
    const int dev = db_path_is_device(p);
    if (probe_dir == RW_DIR_WRITE)
        /* The device boundary includes the Write-Barrier, not just B: B fires
         * when the DCOH COMMITS and the line may still be draining.
         *
         * The host boundary NAMES ITS FENCE, and the fence is MFENCE because
         * Phase 0 measured all three candidates on 2026-09-01 (ds §2.2.3):
         * SFENCE left p50 at the 2 ns timer floor while CAS_WR stayed at 1.34
         * per op -- the writeback happened and simply was not inside the timed
         * interval -- and MFENCE+load reached 242 ns but pulled CAS_RD from
         * 0.32 to 2.61 per op, i.e. it timed a flush AND a refill. MFENCE came
         * in at 125 ns with the media account unchanged. */
        return dev ? "wowrinvf_barrier" : "clflush_mfence";
    return dev ? "rdcurr_data" : "dependent_load";
}

const char *rw_probe_seed_state(rw_dir_t probe_dir, db_path_t p)
{
    /* The host write probe is the ONE probe that needs state construction: a
     * line has to be dirty in a private cache before a CLFLUSH can measure
     * writing it back. The other three start cold. */
    if (probe_dir == RW_DIR_WRITE && !db_path_is_device(p))
        return "dirty_private";
    return "cold";
}

int rw_probe_is_write(rw_dir_t probe_dir) { return probe_dir == RW_DIR_WRITE; }

const char *rw_pass_name(gd_pass_t p)
{
    /* gd_pmon's `queue` IS this experiment's `queue_read`; it could not be
     * renamed there because two other experiments publish that string in their
     * frozen pass_id columns (gd_pmon.h). Here it must say which queue.
     *
     * SPELLED OUT RATHER THAN DELEGATED to gd_pass_name() for the other three.
     * This file is PURE -- tests/unit drives every function in it with no
     * root, no PMU and no FPGA -- and calling into gd_pmon.c would drag the
     * CHA MSR and perf-uncore machinery into that link for four string
     * literals. tests/unit/rw_plan_test.c pins these four names, and the
     * probe's own --selftest pins that gd_pass_parse() round-trips both
     * spellings, so the two tables cannot drift unnoticed. */
    switch (p) {
    case GD_PASS_BASE:     return "base";
    case GD_PASS_QUEUE:    return "queue_read";
    case GD_PASS_QUEUE_WR: return "queue_write";
    case GD_PASS_DEEP:     return "deep";
    default:               return "?";
    }
}

const char *rw_cha_witness(rw_dir_t d)
{
    switch (d) {
    case RW_DIR_READ:  return "measured";   /* net DIR_LOOKUP, ~1.00/op      */
    case RW_DIR_WRITE: return "planned";    /* the pool's line census        */
    default:           return "?";
    }
}

/* ---- figures ------------------------------------------------------------ */

const char *rw_fig_name(rw_fig_t f)
{
    switch (f) {
    case RW_FIG_PATH2: return "path2";
    case RW_FIG_PATH4: return "path4";
    default:           return "?";
    }
}

int rw_fig_parse(const char *s, rw_fig_t *out)
{
    if (!s || !out) return -1;
    if (!strcasecmp(s, "path2")) { *out = RW_FIG_PATH2; return 0; }
    if (!strcasecmp(s, "path4")) { *out = RW_FIG_PATH4; return 0; }
    return -1;
}

int rw_fig_home_socket(rw_fig_t f)
{
    switch (f) {
    case RW_FIG_PATH2: return 1;
    case RW_FIG_PATH4: return 0;
    default:           return -1;
    }
}

/*
 * DERIVED, NOT DECLARED. The figure is the home socket, and db_plan.h already
 * owns the path -> home socket table. Writing a second table here is how the
 * withdrawn design's seven-row list drifted from the four paths it was meant
 * to describe.
 */
rw_fig_t rw_fig_of_path(db_path_t p)
{
    const int s = db_path_home_socket(p);
    if (s == 1) return RW_FIG_PATH2;
    if (s == 0) return RW_FIG_PATH4;
    return RW_FIG_N;
}

int rw_path_in_fig(rw_fig_t f, db_path_t p)
{
    if (f != RW_FIG_PATH2 && f != RW_FIG_PATH4) return 0;
    return rw_fig_of_path(p) == f;
}

int rw_fig_paths(rw_fig_t f, db_path_t *out, int max)
{
    if (!out || max < RW_PATHS_PER_FIG) return -1;
    /* Host path first, device path second -- the legend order the four-line
     * figure is drawn in (ds §3.1). */
    if (f == RW_FIG_PATH2) {
        out[0] = DB_PATH_INTRAC;
        out[1] = DB_PATH_INTERD;
        return RW_PATHS_PER_FIG;
    }
    if (f == RW_FIG_PATH4) {
        out[0] = DB_PATH_INTERC;
        out[1] = DB_PATH_INTERCD;
        return RW_PATHS_PER_FIG;
    }
    return -1;
}

const char *rw_line_id(db_path_t p, db_imc_rel_t r, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    snprintf(buf, n, "%s-%s", db_path_name(p), db_imc_rel_cli(r));
    return buf;
}

const char *rw_panel_id(rw_fig_t f, rw_dir_t probe_dir, rw_dir_t pressure_dir,
                        char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    snprintf(buf, n, "%s_probe_%s_pressure_%s", rw_fig_name(f),
             rw_dir_name(probe_dir), rw_dir_name(pressure_dir));
    return buf;
}

const char *rw_cell_id(rw_fig_t f, rw_dir_t probe_dir, rw_dir_t pressure_dir,
                       db_path_t p, db_imc_rel_t r,
                       const char *rate_level, int rep, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    /* BOTH axes carry their name. With two directions an unlabelled pair in a
     * log line is a coin flip for whoever reads it next. */
    snprintf(buf, n, "%s.probe_%s.pressure_%s.%s.%s.%s.r%d",
             rw_fig_name(f), rw_dir_name(probe_dir), rw_dir_name(pressure_dir),
             db_path_name(p), db_imc_rel_cli(r),
             rate_level ? rate_level : "?", rep);
    return buf;
}

/* ---- cell order --------------------------------------------------------- */

int rw_order_shuffle(int npdir, int nsdir, int npath, int nrel, int nrate,
                     int rep, uint64_t seed, int *out, int max)
{
    if (npdir <= 0 || nsdir <= 0 || npath <= 0) return -1;
    /* db_order_shuffle's first axis carries (probe_dir, pressure_dir, path)
     * folded together, so the permutation is the tree's one Fisher-Yates and
     * the encoding it documents stays true:
     *     combo = (pdir * nsdir + sdir) * npath + path
     *     code  = (combo * nrel + rel) * nrate + rate */
    return db_order_shuffle(npdir * nsdir * npath, nrel, nrate, rep, seed,
                            out, max);
}

void rw_order_decode(int code, int nsdir, int npath, int nrel, int nrate,
                     int *pdir, int *sdir, int *path, int *rel, int *rate)
{
    if (nsdir <= 0 || npath <= 0 || nrel <= 0 || nrate <= 0) return;
    const int rt    = code % nrate;
    const int rest  = code / nrate;
    const int rl    = rest % nrel;
    const int combo = rest / nrel;
    if (rate) *rate = rt;
    if (rel)  *rel  = rl;
    if (path) *path = combo % npath;
    const int dcombo = combo / npath;
    if (sdir) *sdir = dcombo % nsdir;
    if (pdir) *pdir = dcombo / nsdir;
}

/* ---- gates -------------------------------------------------------------- */

const char *rw_gate_name(unsigned bit)
{
    switch (bit) {
    case RW_G_TOPOLOGY:       return "G_TOPOLOGY";
    case RW_G_MEDIA_DIR:      return "G_MEDIA_DIR";
    case RW_G_PROBE_DIR:      return "G_PROBE_DIR";
    case RW_G_PROBE_OPCODE:   return "G_PROBE_OPCODE";
    case RW_G_PROBE_MEDIA:    return "G_PROBE_MEDIA";
    case RW_G_PROBE_STATE:    return "G_PROBE_STATE";
    case RW_G_PROBE_DATA:     return "G_PROBE_DATA";
    case RW_G_PROBE_COMPLETE: return "G_PROBE_COMPLETE";
    case RW_G_PMON_AVAIL:     return "G_PMON_AVAIL";
    case RW_G_QUEUE_CLASS:    return "G_QUEUE_CLASS";
    case RW_G_PMON_PASS_MATCH: return "G_PMON_PASS_MATCH";
    default:                  return db_gate_name(bit);
    }
}

const char *rw_gate_names(unsigned flags, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    buf[0] = 0;
    size_t off = 0;
    for (unsigned b = 1; b && b <= RW_G_ALL; b <<= 1) {
        if (!(flags & b)) continue;
        const char *nm = rw_gate_name(b);
        const int k = snprintf(buf + off, n - off, "%s%s", off ? "|" : "", nm);
        if (k < 0 || (size_t)k >= n - off) break;
        off += (size_t)k;
    }
    return buf;
}

const char *rw_reject_reason(unsigned flags)
{
    if (!flags) return "";
    for (unsigned b = 1; b && b <= RW_G_ALL; b <<= 1)
        if (flags & b) return rw_gate_name(b);
    return "";
}

unsigned rw_extra_gates(const rw_meas_t *m)
{
    /* A NULL measurement fails every gate this function owns. "I could not
     * ask" and "it passed" must never share an encoding. */
    if (!m) return RW_G_C_SIDE & ~DB_G_ALL;

    unsigned g = 0;

    /* --- G_TOPOLOGY ------------------------------------------------------
     * ds §3.1: Path2's pressure is S1 host cores, Path4's is S0. This gate
     * judges what the run USED: pressure_socket comes from the cpu list and
     * the topology table, so a mis-typed --press-cpus-s1 fails here and a
     * correct construction cannot. */
    const int home = rw_fig_home_socket(m->fig);
    if (home < 0)                     g |= RW_G_TOPOLOGY;
    if (m->pressure_socket != home)   g |= RW_G_TOPOLOGY;
    if (!rw_path_in_fig(m->fig, m->path)) g |= RW_G_TOPOLOGY;
    /* The probe core must not be one of the pressure cores: it would then be
     * timing its own interferer's issue stream. */
    if (m->probe_cpu_in_press)        g |= RW_G_TOPOLOGY;

    /* --- G_MEDIA_DIR -----------------------------------------------------
     * ds §5.3. Four separate claims. The direction here is the PRESSURE's
     * (ds §5.4) -- this gate is about the x axis, and the x axis is what the
     * pressure made. */
    if (!m->x_from_sel)               g |= RW_G_MEDIA_DIR;   /* wiring       */
    if (m->witness_pass && !m->parked) {
        if (!(m->net_cas_sel > 0.0))  g |= RW_G_MEDIA_DIR;   /* no media     */
        if (m->pressure_dir == RW_DIR_WRITE &&
            !(m->net_cas_sel > m->net_cas_opp))
            g |= RW_G_MEDIA_DIR;      /* a write cell carried mostly reads   */
        /* ds §5.5: when the probe runs in the SAME direction as the pressure
         * it deposits its own CAS on the counter that IS the x axis, and a
         * write probe deposits a whole line per sample. Not subtracting it is
         * not a rounding error, it is the x axis counting the probe. The flag
         * is the wiring assertion; the magnitude test below is what catches a
         * subtraction that silently did nothing. */
        if (m->probe_dir == m->pressure_dir) {
            if (!m->x_probe_subtracted) g |= RW_G_MEDIA_DIR;
            else if (m->probe_own_cas_sel > 0.0 &&
                     m->net_cas_sel_raw == m->net_cas_sel)
                g |= RW_G_MEDIA_DIR;
        }
    }

    /* --- G_PROBE_DIR -----------------------------------------------------
     * The completion string the EXECUTED branch produced must be the one this
     * cell's (probe_dir, path) calls for. A dispatch that fell through to the
     * read path on a write cell fails here rather than drawing a mislabelled
     * curve. */
    {
        const char *want = rw_probe_completion(m->probe_dir, m->path);
        if (!m->ran_completion || strcmp(m->ran_completion, want) != 0)
            g |= RW_G_PROBE_DIR;
    }

    /* --- G_PROBE_OPCODE --------------------------------------------------
     * requested == observed, and neither says `WrCur`. A NULL observed is a
     * FAILURE, not a pass: an opcode nobody captured may not be named in a
     * figure. */
    {
        const char *req = m->opcode_requested;
        const char *obs = m->opcode_observed;
        if (!req || !obs || strcmp(req, obs) != 0) g |= RW_G_PROBE_OPCODE;
        /* Belt and braces. rw_probe_opcode() cannot return this string, so
         * reaching it means somebody wrote a literal somewhere. */
        if ((req && strstr(req, "WrCur")) || (obs && strstr(obs, "WrCur")))
            g |= RW_G_PROBE_OPCODE;
    }

    /* --- G_PROBE_MEDIA ---------------------------------------------------
     * The probe's own media debt, measured in the SOLO windows where no
     * pressure exists. WHICH counter is judged follows the PROBE's direction,
     * not the pressure's: a cold read owes one read CAS, a full-line write
     * owes one write CAS. This is the one rule that INVERTED between rev 1 and
     * rev 2 -- rev 1's probe was always a read, so it always judged CAS_RD.
     *
     * Only judged on host paths and only when the ambient is small enough for
     * a per-op ratio to mean anything. A serialized device probe issues ~25
     * kop/s against an ambient of 1e5, so its per-op ratio has an ambient term
     * ten to a hundred times its signal (ds §5.7) -- the device path is
     * defended by its latency floor, its BSTAT identities and its
     * no-allocation oracle instead. */
    if (!db_path_is_device(m->path) && m->witness_pass && !m->probe_media_blind) {
        const double own = (m->probe_dir == RW_DIR_WRITE)
                         ? m->probe_cas_wr_per_op : m->probe_cas_rd_per_op;
        const double other = (m->probe_dir == RW_DIR_WRITE)
                           ? m->probe_cas_rd_per_op : m->probe_cas_wr_per_op;
        /* One 64 B access is one CAS on its box. The band is deliberately
         * wide: the ambient subtraction is noisy at these denominators, and
         * this gate is meant to catch "the probe did not touch media at all"
         * or "it did the other direction", not to calibrate. */
        if (!(own > 0.5 && own < 2.0)) g |= RW_G_PROBE_MEDIA;
        /* THE CROSS-DIRECTION CHECK IS FOR THE WRITE PROBE ONLY, and that is a
         * measurement rather than a convenience.
         *
         * What it is for: a "full-line write" that the controller turned into a
         * read-modify-write would show more reads than writes, and no
         * issued-op column could see that. It is a real failure mode of a
         * write, and the reason the pressure's NT stores must be full-line
         * too (ds §2.1).
         *
         * Why it cannot be asked of a READ probe: a cold read does not
         * generate writes, so every write on the box during its solo windows
         * belongs to somebody else. The ambient subtraction removes the
         * average of the two bracket windows, but ambient is not stationary
         * (ds §10 blind spot 10), and the residual of a quantity the probe
         * owes ~0 of is compared against a quantity it owes ~1 of. The test
         * then measures the machine's other tenants.
         *
         * MEASURED 2026-09-01. In formal_20260901_200210_rev2, 72 of 73
         * G_PROBE_MEDIA failures were InterC READ probes whose own read CAS per
         * op was 0.99-1.04 -- dead centre of the band above. Adding the missing
         * ambient subtraction to the opposite term (which was a genuine bug,
         * fixed) recovered the `same` arm and left the `diff` arm still
         * failing: InterC and InterCD are homed on socket 0, the busier socket
         * of this shared machine, and on the `diff` arm the probe's own box
         * carries no pressure at all, so its write column is pure ambient.
         *
         * This is the same argument the ds already makes twice: §5.6, where a
         * full-line NT store leaves no per-CHA traffic witness so the write arm
         * is judged on the pool instead; and §5.7, where a serialized device
         * probe's per-op ratios are recorded and not judged. A witness whose
         * ambient exceeds its signal is not a weak witness, it is a census of
         * the ambient. The ratio is still published in every row. */
        if (m->probe_dir == RW_DIR_WRITE && isfinite(other) && other > own)
            g |= RW_G_PROBE_MEDIA;
    }

    /* --- the three evidence bits ----------------------------------------
     * The caller sets these to 1 on the arms where the question does not
     * arise -- a read probe has no payload to verify -- the same idiom
     * db_gates() uses for dev_issued on a host row. */
    if (!m->state_ok)    g |= RW_G_PROBE_STATE;
    if (!m->data_ok)     g |= RW_G_PROBE_DATA;
    if (!m->complete_ok) g |= RW_G_PROBE_COMPLETE;

    /* --- G_PMON_AVAIL ----------------------------------------------------
     * A (box, event) whose fd never opened reads back 0, and 0 is a legal
     * measured value, so an unavailable counter can only be reported out of
     * band. This bit is deliberately NOT in RW_G_CURVE: a dead queue counter
     * kills the queue attribution, never the latency point (ds §8). */
    if (m->pmon_unavail > 0) g |= RW_G_PMON_AVAIL;

    return g;
}

unsigned rw_gates(const db_metrics_t *dm, const rw_meas_t *m,
                  const db_thresh_t *t)
{
    return db_gates(dm, t) | rw_extra_gates(m);
}

/* ---- the row ------------------------------------------------------------ */

void rw_row_init(rw_row_t *r)
{
    if (!r) return;
    memset(r, 0, sizeof(*r));
    r->fig = RW_FIG_PATH2;
    r->probe_dir = RW_DIR_READ;
    r->pressure_dir = RW_DIR_READ;
    r->pressure_requester_kind = "host_core";
    r->pressure_requester_socket = -1;

    r->pressure_cha_planned = "";
    /* EMPTY, not a name. An opcode nobody captured must not appear in a row
     * as though it had been observed -- G_PROBE_OPCODE fails on this. */
    r->probe_opcode_observed = "";

    /* Every double EMPTY until something measures it. A counter that never
     * opened must not appear as a measured zero. */
    r->opposite_gbps        = NAN;
    r->net_imc_cas_opp      = NAN;
    r->net_imc_cas_sel_raw  = NAN;
    r->probe_own_cas_sel    = NAN;
    r->probe_own_cas_opp    = NAN;

    double *d[] = {
        &r->db.target_dram_gbps, &r->db.pressure_dram_gbps, &r->db.phase_time_ns,
        &r->db.net_dir_lookup, &r->db.net_hitme_hit, &r->db.net_imc_cas_rd,
        &r->db.net_m2m_reads, &r->db.solo_before_ns, &r->db.loaded_latency_ns,
        &r->db.solo_after_ns, &r->db.solo_interp_ns, &r->db.delta_latency_ns,
        &r->db.device_dcoh, &r->db.pressure_target_frac,
        &r->db.pressure_achieved_mops, &r->db.pressure_cha_leak,
        &r->db.pressure_cha_maxdev, &r->db.imc_target_share,
        &r->db.imc_other_share, &r->db.probe_dir_per_op, &r->db.probe_hit_per_op,
        &r->db.probe_cas_per_op, &r->db.ambient_ns, &r->db.ambient_dir_per_s,
        &r->db.ambient_hit_per_s, &r->db.ambient_cas_per_s,
        &r->db.parked_net_gbps, &r->db.loaded_p25_ns, &r->db.loaded_p50_ns,
        &r->db.loaded_p75_ns, &r->db.loaded_p95_ns, &r->db.loaded_p99_ns,
        &r->db.solo_before_p25_ns, &r->db.solo_before_p75_ns,
        &r->db.solo_after_p25_ns, &r->db.solo_after_p75_ns,
        &r->db.net_imc_cas_wr, &r->db.net_imc_rpq_inserts,
        &r->db.net_imc_rpq_occupancy, &r->db.cha_tor_inserts,
        &r->db.cha_tor_occupancy, &r->db.probe_core_khz,
    };
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) *d[i] = NAN;
}

static int rw_put_d(char *buf, size_t n, size_t off, double v)
{
    if (isnan(v)) return snprintf(buf + (off < n ? off : n),
                                  off < n ? n - off : 0, ",");
    return snprintf(buf + (off < n ? off : n), off < n ? n - off : 0,
                    ",%.6g", v);
}

int rw_row_fmt(const rw_row_t *r, char *buf, size_t n)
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
        k = rw_put_d(buf, n, off, (v));                                         \
        if (k < 0) return -1;                                                   \
        off += (size_t)k;                                                       \
    } while (0)
#define S(p) ((p) ? (p) : "")

    /* --- the identity block (16 columns) -------------------------------- */
    char line[64], panel[96];
    APPEND("%s", RW_EXPERIMENT_ID);
    APPEND(",%d", RW_SCHEMA_VERSION);
    APPEND(",%s", rw_panel_id(r->fig, r->probe_dir, r->pressure_dir,
                              panel, sizeof panel));
    APPEND(",%s", rw_fig_name(r->fig));
    APPEND(",%s", rw_dir_name(r->probe_dir));
    APPEND(",%s", rw_dir_name(r->pressure_dir));
    APPEND(",%s", rw_line_id(r->db.path, r->db.rel, line, sizeof line));
    APPEND(",%s", db_path_requester_kind(r->db.path));
    APPEND(",%d", r->db.requester_socket);
    APPEND(",%s", rw_probe_opcode(r->probe_dir, r->db.path));
    APPEND(",%s", S(r->probe_opcode_observed));
    APPEND(",%s", rw_probe_completion(r->probe_dir, r->db.path));
    APPEND(",%s", rw_probe_seed_state(r->probe_dir, r->db.path));
    APPEND(",%s", S(r->pressure_requester_kind));
    APPEND(",%d", r->pressure_requester_socket);
    /* THE PRESSURE OPCODE FOLLOWS THE PRESSURE DIRECTION. Passing probe_dir
     * here would label an nt_store cell "scatter_read" on every write-probe
     * row and nothing would complain. */
    APPEND(",%s", rw_press_opcode(r->pressure_dir));

    /* --- db_plan.h's 89 columns, written by its own formatter ------------ */
    APPEND(",");
    const size_t room = off < n ? n - off : 0;
    k = db_row_fmt(&r->db, buf + (off < n ? off : n), room);
    if (k < 0) return -1;
    off += (size_t)k;

    /* --- the additions (20 columns) -------------------------------------
     * x_witness and cha_witness BOTH follow the PRESSURE direction (ds §5.4):
     * the first names the counter the x axis came from, the second names whose
     * per-CHA distribution is being asserted. Neither has anything to do with
     * what the probe did. */
    APPEND(",%s", rw_x_witness(r->pressure_dir));
    APPEND(",%s", rw_cha_witness(r->pressure_dir));
    APPEND(",%s", S(r->pressure_cha_planned));
    APPEND_D(r->opposite_gbps);
    APPEND_D(r->net_imc_cas_opp);
    APPEND(",%d", r->press_group);
    APPEND(",%d", r->press_starved);
    APPEND(",%llu", (unsigned long long)r->press_wraps);
    APPEND_D(r->net_imc_cas_sel_raw);
    APPEND_D(r->probe_own_cas_sel);
    APPEND_D(r->probe_own_cas_opp);
    APPEND(",%d", r->probe_state_ok);
    APPEND(",%d", r->probe_data_ok);
    APPEND(",%d", r->probe_complete_ok);
    APPEND(",%llu", (unsigned long long)r->dev_bstat_aw_fire);
    APPEND(",%llu", (unsigned long long)r->dev_bstat_w_fire);
    APPEND(",%llu", (unsigned long long)r->dev_bstat_b_fire);
    APPEND(",%llu", (unsigned long long)r->dev_barrier_bad);
    APPEND(",%d", r->curve_admitted);
    APPEND(",%d", r->pmon_admitted);

#undef APPEND
#undef APPEND_D
#undef S
    return (int)off;
}

int rw_csv_count_fields(const char *line)
{
    if (!line) return -1;
    int n = 1;
    for (const char *p = line; *p; p++) if (*p == ',') n++;
    return n;
}
