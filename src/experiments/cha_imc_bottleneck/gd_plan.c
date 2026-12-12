/**
 * File: src/experiments/cha_imc_bottleneck/gd_plan.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The tables, the selectors, the gate judge, the row writer and the cell
 *   order declared in gd_plan.h -- every part of this experiment that is a
 *   DECISION rather than a measurement.
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §2, §3.1,
 *   §4.3, §5.2, §7.1. Execution plan: the same date's -plan.zh.md §8, §9.
 *
 *   PURE. No hardware, no privilege, no globals, no allocation, and no I/O
 *   beyond snprintf into a caller's buffer -- tests/unit/gd_plan_test.c drives
 *   all of it on a laptop, with no root, no PMU and no FPGA. Keep it that way:
 *   the moment a policy decision needs a counter to decide it, it belongs in
 *   gd_pmon.c, not here.
 *
 *   THREE CONVENTIONS THIS FILE ENFORCES, EACH OF WHICH HAS COST US A RUN
 *   SOMEWHERE ELSE IN THE REPO:
 *
 *   1. A SET GATE BIT MEANS THE GATE FAILED (hi_plan.h, ipm_vector.h). A clean
 *      cell writes gate_flags = 0. gd_gates() never clears a bit the caller
 *      already set in m->inherited.
 *
 *   2. AN UNMEASURABLE WITNESS IS A FAILURE, NOT A PASS. Every IEEE comparison
 *      against NaN is false, so writing the gates as plain `>` / `<` tests
 *      would turn "the counter never opened" into "the gate passed" -- exactly
 *      the shape of the helper-mailbox bug (a flat 0 % ramp that looked like a
 *      result). Each gate therefore tests isnan() on the inputs it needs, on
 *      the rungs where it applies, and SETS itself when one is missing. The
 *      single documented exception is m2m_per_op: the M2M boxes are genuinely
 *      optional on this rig, and ds §5.1 asks for them as corroboration of the
 *      iMC CAS witness, not as its replacement.
 *
 *   3. A NaN NUMBER LEAVES THE CSV AS THE EMPTY STRING, never as 0. A reader
 *      that sees 0.0 cannot tell "measured zero" from "never opened"; an empty
 *      field parses to NaN in pandas and to NULL in sqlite, which is what it
 *      actually was.
 *
 *   The frozen schema is GD_CSV_HEADER in the header, ds §7.1 verbatim, and
 *   python/experiments/cha_imc_bottleneck/reduce_cha_imc_bottleneck.py mirrors both it and
 *   the gate table below. Adding a column is a GD_SCHEMA_VERSION bump.
 */

#include "gd_plan.h"

#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

/* ====================================================================== */
/* placement (ds §2 `loc_rel`)                                            */
/* ====================================================================== */

const char *gd_loc_name(gd_loc_t l)
{
    switch (l) {
    case GD_SS: return "SS";
    case GD_SD: return "SD";
    case GD_DS: return "DS";
    case GD_DD: return "DD";
    default:    return "?";
    }
}

int gd_loc_parse(const char *s, gd_loc_t *out)
{
    if (!s || !out) return -1;
    /* Case-insensitive because the campaign runner passes the label straight
     * through from a YAML/CLI list; the CSV always carries the upper form that
     * gd_loc_name() writes, so the figure vocabulary stays single-valued. */
    for (int i = 0; i < GD_LOC_N; i++) {
        if (strcasecmp(s, gd_loc_name((gd_loc_t)i)) == 0) {
            *out = (gd_loc_t)i;
            return 0;
        }
    }
    return -1;
}

/* First letter of the label: S = pressure shares CHA X with the probe. */
int gd_loc_cha_same(gd_loc_t l)
{
    return (l == GD_SS || l == GD_SD) ? 1 : 0;
}

/* Second letter: S = pressure shares IMC M with the probe. */
int gd_loc_imc_same(gd_loc_t l)
{
    return (l == GD_SS || l == GD_DS) ? 1 : 0;
}

/* ds §2 / plan §8: a same-CHA arm pins ALL of its pressure on CHA X, so it is
 * `single`; a diff-CHA arm spreads over the companion set Y with the frozen
 * uniform weights, so it is `spread`. The mode is a function of the placement
 * alone -- it is not a separate axis, and nothing may set it per cell. */
const char *gd_cha_mode_name(gd_loc_t l)
{
    switch (l) {
    case GD_SS:
    case GD_SD: return "single";
    case GD_DS:
    case GD_DD: return "spread";
    default:    return "?";
    }
}

/* ====================================================================== */
/* the rung ladder (ds §4.3)                                              */
/* ====================================================================== */

const double GD_RUNGS[GD_NRUNG] = {
    GD_RUNG_PARKED,
    0.125, 0.25, 0.50, 0.75, 0.90, 1.00,
    GD_RUNG_UNPACED,
};
_Static_assert(sizeof GD_RUNGS / sizeof GD_RUNGS[0] == GD_NRUNG,
               "GD_RUNGS drifted from GD_NRUNG");

/* The two sentinels are exact small negative doubles, and they only ever reach
 * this code by being copied out of GD_RUNGS (or out of gd_rung_parse), so an
 * exact == is the right test: no arithmetic is ever done on them. Anything a
 * caller derives from a ceiling is a strictly positive fraction and can never
 * collide. */
static int gd_rung_is(double frac, double sentinel)
{
    return frac == sentinel;
}

const char *gd_rung_name(double frac, char *buf, size_t n)
{
    if (!buf || n == 0) return buf;
    if (gd_rung_is(frac, GD_RUNG_PARKED))       snprintf(buf, n, "parked");
    else if (gd_rung_is(frac, GD_RUNG_UNPACED)) snprintf(buf, n, "unpaced");
    /* %.3g so 0.125 stays "0.125" and 1.00 collapses to "1" -- the same token
     * gd_rung_parse() takes back, which is what makes a manifest round-trip. */
    else                                        snprintf(buf, n, "%.3g", frac);
    return buf;
}

int gd_rung_parse(const char *s, double *out)
{
    if (!s || !out) return -1;
    if (strcasecmp(s, "parked") == 0)  { *out = GD_RUNG_PARKED;  return 0; }
    if (strcasecmp(s, "unpaced") == 0) { *out = GD_RUNG_UNPACED; return 0; }

    /* strtod with an endptr check, NOT atoi: atoi maps "abc" to 0, which here
     * would silently become a 0.0 fraction -- a rung the ladder does not have
     * and the pacer would read as "ballast" (plan §4's three-value target
     * convention). A bad token must be a REFUSAL. */
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || !end || *end != '\0') return -1;
    /* Only a strictly positive, finite fraction of the ceiling is a rung. The
     * negative sentinels are reachable by NAME only: accepting "-1" here would
     * let a typo in the ladder become a legitimate-looking unpaced cell whose
     * provenance nobody could reconstruct. */
    if (!(v > 0.0) || !isfinite(v)) return -1;
    *out = v;
    return 0;
}

/* ====================================================================== */
/* companion CHA selection (ds §3.1, plan §8)                             */
/* ====================================================================== */

static int gd_reach(const uint8_t *reach, int nbox, int cha, int box)
{
    return reach[(size_t)cha * (size_t)nbox + (size_t)box] != 0;
}

int gd_pick_alt_box(const uint8_t *reach, int ncha, int nbox,
                    int cha_x, int box_m)
{
    if (!reach || ncha <= 0 || nbox <= 0)     return -1;
    if (cha_x < 0 || cha_x >= ncha)           return -1;
    if (box_m < 0 || box_m >= nbox)           return -1;

    /* Deliberately NOT re-checking that cha_x reaches box_m. The caller picked
     * (X, M) out of the same census this table came from, and a wrong M is
     * caught by measurement -- G_LOC_IMC on the target box share -- not by a
     * second lookup in the table that produced it. */
    for (int b = 0; b < nbox; b++) {
        if (b == box_m) continue;
        if (gd_reach(reach, nbox, cha_x, b)) return b;
    }
    /* CHA X reaches only M. SD and DD are unbuildable IN PRINCIPLE, not by
     * sampling: ds §10 item 9 says that leaves the figure BLANK, and the
     * caller must refuse rather than plot a zero. */
    return -1;
}

/* FNV-1a 64, the reducer mirrors it byte for byte. The message is the sorted
 * member list, one byte per CHA id, followed by ONE byte of member count. The
 * count is in the message so that a prefix of a longer set can never hash to
 * the same value as the shorter set it is a prefix of; one byte is enough
 * because PLAT_CHA_MAX is 64. Endian-independent by construction: it consumes
 * bytes, never a multi-byte integer. */
static uint64_t gd_weight_id(const int *sorted, int n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < n; i++) {
        h ^= (uint64_t)(unsigned char)(sorted[i] & 0xff);
        h *= 0x100000001b3ull;
    }
    h ^= (uint64_t)(unsigned char)(n & 0xff);
    h *= 0x100000001b3ull;
    return h;
}

int gd_pick_companions(const uint8_t *reach, int ncha, int nbox,
                       int cha_x, int box_m, int box_d,
                       const int *restrict_to, int nrestrict, int max_n,
                       gd_cha_set_t *out)
{
    if (!reach || !out || ncha <= 0 || nbox <= 0)   return -1;
    if (cha_x < 0 || cha_x >= ncha)                 return -1;
    if (box_m < 0 || box_m >= nbox)                 return -1;
    if (box_d < 0 || box_d >= nbox)                 return -1;
    if (box_m == box_d)                             return -1;
    if (nrestrict < 0 || max_n < 0)                 return -1;
    if (restrict_to == NULL && nrestrict > 0)       return -1;
    /* out->cha is PLAT_CHA_MAX wide. A machine with more CHAs than that is a
     * different topology and needs a wider set type, not a silent clamp that
     * would drop companions without saying so. */
    if (ncha > PLAT_CHA_MAX)                        return -1;

    /* Y = { cha != X | reachable[cha][M] && reachable[cha][D] }  (ds §3.1).
     * On this rig CHA 0..15 reach only boxes {0,2} and CHA 16..31 only {4,6},
     * so Y is always inside X's own half of the CHA space. That is a topology
     * fact, not a sampling limit -- ds §10 item 3. */
    int y[PLAT_CHA_MAX];
    int ny = 0;
    for (int c = 0; c < ncha; c++) {
        if (c == cha_x) continue;
        if (!gd_reach(reach, nbox, c, box_m)) continue;
        if (!gd_reach(reach, nbox, c, box_d)) continue;
        y[ny++] = c;                   /* ascending by construction */
    }

    int n = 0;
    if (nrestrict > 0) {
        /* --pool-cha-y may only NARROW Y. A hand-picked companion from the
         * other half of the CHA space cannot reach M or D at all, so its DS
         * and DD pools would come out empty-but-plausible and EVERY gate would
         * still pass -- the placement gates measure the share of the traffic
         * that landed on the target, and traffic that was never generated has
         * no share to fail. So an out-of-Y member is a REFUSAL, not a drop. */
        if (nrestrict > PLAT_CHA_MAX) return -1;
        for (int i = 0; i < nrestrict; i++) {
            int c = restrict_to[i];
            int in_y = 0;
            for (int k = 0; k < ny; k++) if (y[k] == c) { in_y = 1; break; }
            if (!in_y) return -1;
            /* A repeated id would be counted twice by the pool splitter and
             * would change weight_id, so DS and DD could no longer be proven
             * to share the companion set. Refuse. */
            for (int k = 0; k < n; k++) if (out->cha[k] == c) return -1;
            out->cha[n++] = c;
        }
        /* Ascending, so the id is a property of the SET and not of the order
         * the operator happened to type it in. Insertion sort: n <= 64. */
        for (int i = 1; i < n; i++) {
            int v = out->cha[i], j = i - 1;
            while (j >= 0 && out->cha[j] > v) { out->cha[j + 1] = out->cha[j]; j--; }
            out->cha[j + 1] = v;
        }
    } else {
        for (int i = 0; i < ny; i++) out->cha[n++] = y[i];
    }

    /* The cap keeps the LOWEST ids so that a capped run is a prefix of the
     * uncapped one and the two are visibly related in the manifest. */
    if (max_n > 0 && n > max_n) n = max_n;

    out->n         = n;
    out->weight_id = gd_weight_id(out->cha, n);
    /* n == 0 is not an error here: it is the statement "the four cells are not
     * comparable for this (X, M, D)", and ds §4.1 makes that a matrix deletion
     * the caller performs, with the placement left blank in the figure. */
    return n;
}

/* ====================================================================== */
/* gate names (ds §5.2, plan §9)                                          */
/* ====================================================================== */

static const struct { unsigned bit; const char *name; } GD_GATE_NAMES[] = {
    { GD_G_MAP_EPOCH,  "G_MAP_EPOCH"  },
    { GD_G_IMC_MODEL,  "G_IMC_MODEL"  },
    { GD_G_COLD_PROBE, "G_COLD_PROBE" },
    { GD_G_COLD_PRESS, "G_COLD_PRESS" },
    { GD_G_MEMORY,     "G_MEMORY"     },
    { GD_G_LOC_CHA,    "G_LOC_CHA"    },
    { GD_G_LOC_IMC,    "G_LOC_IMC"    },
    { GD_G_DISJOINT,   "G_DISJOINT"   },
    { GD_G_NO_REUSE,   "G_NO_REUSE"   },
    { GD_G_RATE,       "G_RATE"       },
    { GD_G_PASS_MATCH, "G_PASS_MATCH" },
    { GD_G_SOLO_DRIFT, "G_SOLO_DRIFT" },
    { GD_G_FREQ,       "G_FREQ"       },
    { GD_G_IDLE,       "G_IDLE"       },
};
#define GD_GATE_NAME_N ((int)(sizeof GD_GATE_NAMES / sizeof GD_GATE_NAMES[0]))

/* Every named bit is in GD_G_ALL and nothing else is -- so a new gate that
 * forgets to widen GD_G_ALL fails the build instead of quietly never being
 * reported. */
_Static_assert((GD_G_MAP_EPOCH | GD_G_IMC_MODEL | GD_G_COLD_PROBE
                | GD_G_COLD_PRESS | GD_G_MEMORY | GD_G_LOC_CHA | GD_G_LOC_IMC
                | GD_G_DISJOINT | GD_G_NO_REUSE | GD_G_RATE | GD_G_PASS_MATCH
                | GD_G_SOLO_DRIFT | GD_G_FREQ | GD_G_IDLE) == GD_G_ALL,
               "GD_G_ALL drifted from the named gate bits");

const char *gd_gate_name(unsigned bit)
{
    /* ONE bit only. A mask of several has no single name, and answering with
     * the lowest member's name would let report.txt print a half-truth. */
    if (bit == 0 || (bit & (bit - 1)) != 0) return "?";
    for (int i = 0; i < GD_GATE_NAME_N; i++)
        if (GD_GATE_NAMES[i].bit == bit) return GD_GATE_NAMES[i].name;
    return "?";
}

/* ====================================================================== */
/* gate thresholds                                                        */
/* ====================================================================== */

/* ds §5.2 numbers, and only those. Phase 0 may freeze proportional RANGES on
 * top of these; ds §5.2 forbids widening any of them from a formal result. */
void gd_thresh_default(gd_thresh_t *t)
{
    if (!t) return;
    t->cold_hit_max      = 0.15;   /* HITME_HIT per op ceiling                */
    t->cold_dir_min      = 0.80;   /* DIR_LOOKUP per op floor                 */
    t->loc_cha_min       = 0.95;   /* single-mode target CHA share            */
    t->loc_cha_l1_max    = 0.30;   /* spread-mode L1 distance to plan weights */
    t->loc_imc_min       = 0.90;   /* target box CAS share                    */
    t->loc_imc_other_max = 0.10;   /* non-target box CAS share, summed        */
    t->rate_lo           = 0.90;   /* achieved/target band, ds §5.2 G_RATE    */
    t->rate_hi           = 1.10;
    t->solo_drift_ns     = 3.0;    /* max(3 ns, 0.03 x median), ds §5.2       */
    t->solo_drift_rel    = 0.03;
    t->mem_cas_lo        = 0.80;   /* iMC CAS_RD per completed pressure op    */
    t->mem_cas_hi        = 1.30;
    t->mem_m2m_lo        = 0.70;   /* M2M IMC_READS per completed op          */
    t->mem_m2m_hi        = 1.40;
    t->idle_frac_max     = 0.20;   /* solo CAS_RD / loaded CAS_RD ceiling     */
    t->freq_floor_ns     = 26.0;   /* probe ramp bracket floor                */
}

/* ====================================================================== */
/* the gate judge (ds §5.2)                                               */
/* ====================================================================== */

/* "This number is missing." See convention 2 in the file header: a missing
 * witness must SET its gate, because every ordinary comparison against NaN is
 * false and would report a pass. */
static int gd_missing(double v)
{
    return isnan(v);
}

static int gd_missing2(double a, double b)
{
    return isnan(a) || isnan(b);
}

unsigned gd_gates(const gd_metrics_t *m, const gd_thresh_t *t)
{
    /* No metrics and no thresholds is not an empty verdict, it is a total
     * one: nothing about this cell was judged, so nothing about it passed. */
    if (!m || !t) return GD_G_ALL;

    unsigned g = m->inherited;   /* run-level bits pass through UNCHANGED */

    const int parked  = gd_rung_is(m->target_frac, GD_RUNG_PARKED);
    const int unpaced = gd_rung_is(m->target_frac, GD_RUNG_UNPACED);

    /* --- G_COLD_PROBE: the probe really is on the GDIR/DRAM path ---------
     * Applies on EVERY rung, parked included: the parked rung's matched-solo
     * latency is the y-axis baseline, so a probe that was not cold there
     * poisons every delta computed against it. */
    if (m->witness_pass
        && (gd_missing2(m->probe_hit_per_op, m->probe_dir_per_op)
            || m->probe_hit_per_op > t->cold_hit_max
            || m->probe_dir_per_op < t->cold_dir_min))
        g |= GD_G_COLD_PROBE;

    /* --- G_COLD_PRESS: so is the pressure -------------------------------
     * SKIPPED on the parked rung. plan §6 computes these from the NET
     * (loaded - interpolated solo); on a parked rung the workers run ballast,
     * which touches no line, so the net is definitionally 0 and a "dir/op
     * >= 0.80" test on it would fail every single parked cell for a reason
     * that is not a defect. */
    if (!parked && m->witness_pass) {
        if (gd_missing2(m->press_hit_per_op, m->press_dir_per_op)
            || m->press_hit_per_op > t->cold_hit_max
            || m->press_dir_per_op < t->cold_dir_min)
            g |= GD_G_COLD_PRESS;
    }

    /* --- G_MEMORY: the pressure reached the memory-side target ----------
     * Also skipped on parked, and for the same reason: the ratios are per
     * completed pressure op, and a parked rung completes none.
     *
     * cas_per_op is REQUIRED -- ds §5.1 makes iMC-CAS part of the formal
     * pass set, so a NaN there means the pass did not happen and the cell
     * cannot be admitted. m2m_per_op is CORROBORATION: the M2M boxes are not
     * always openable, and plat_imc_unavailable() is explicitly not a
     * measured zero, so a NaN there is UNMEASURED, not a failure. */
    if (!parked && m->witness_pass) {
        if (gd_missing(m->cas_per_op)
            || m->cas_per_op < t->mem_cas_lo || m->cas_per_op > t->mem_cas_hi)
            g |= GD_G_MEMORY;
        if (!isnan(m->m2m_per_op)
            && (m->m2m_per_op < t->mem_m2m_lo || m->m2m_per_op > t->mem_m2m_hi))
            g |= GD_G_MEMORY;
    }

    /* --- G_LOC_CHA: the pressure landed on the CHAs the placement claims -
     * The witness differs by cha_mode (gd_cha_mode_name): a `single` arm is
     * judged on the share that hit its one CHA, a `spread` arm on the L1
     * distance between the measured weights and the planned uniform ones.
     * Skipped on parked -- there is no pressure to locate. */
    if (!parked) {
        if (gd_loc_cha_same(m->loc)) {
            if (gd_missing(m->cha_share) || m->cha_share < t->loc_cha_min)
                g |= GD_G_LOC_CHA;
        } else {
            if (gd_missing(m->cha_l1) || m->cha_l1 > t->loc_cha_l1_max)
                g |= GD_G_LOC_CHA;
        }
    }

    /* --- G_LOC_IMC: ... and on the controller the placement claims ------
     * Two-sided on purpose (ds §5.2): a high target share alone does not rule
     * out a heavy tail spread over the other three boxes. Skipped on parked. */
    if (!parked && m->witness_pass) {
        if (gd_missing2(m->imc_share, m->imc_other)
            || m->imc_share < t->loc_imc_min
            || m->imc_other > t->loc_imc_other_max)
            g |= GD_G_LOC_IMC;
    }

    /* --- G_NO_REUSE: nobody wrapped inside its own window ---------------
     * plan §2: this judges a WINDOW-internal wrap, i.e. an actor that
     * completed more lines than its sub-pool holds and started re-reading
     * warm ones. Cross-cell PA reuse is a manifest fact (pool_generation),
     * not a gate failure. */
    if (m->press_starved || m->probe_starved) g |= GD_G_NO_REUSE;

    /* --- G_DISJOINT: probe and pressure never shared a line -------------- */
    if (!m->disjoint_ok) g |= GD_G_DISJOINT;

    /* --- G_RATE: the pacer delivered the rung it was asked for -----------
     * ONLY on a real fraction. `parked` offers nothing and `unpaced` asks for
     * nothing, so neither has a target to be within 10 % of -- ds §5.2 says
     * the band applies to the non-unpaced rungs, and ds §4.3 keeps the
     * original rows anyway (the reducer bins on ACHIEVED x, never on target).
     * A non-positive or missing target on a paced rung is itself the failure:
     * it means the ceiling calibration did not produce a rate for this
     * placement, so achieved/target is not a number anyone may divide. */
    if (!parked && !unpaced) {
        if (gd_missing2(m->achieved_bps, m->target_bps) || !(m->target_bps > 0.0)) {
            g |= GD_G_RATE;
        } else {
            double r = m->achieved_bps / m->target_bps;
            if (r < t->rate_lo || r > t->rate_hi) g |= GD_G_RATE;
        }
    }

    /* --- G_SOLO_DRIFT: the two bracketing solo windows agree -------------
     * This is the precondition of plan §6's subtraction: `net` is only the
     * pressure's own contribution if the probe behaved the same way in the
     * solo and loaded windows. Read this gate together with G_COLD_PRESS --
     * neither means anything without the other. */
    {
        double a = m->solo_before_p50, b = m->solo_after_p50;
        if (gd_missing2(a, b)) {
            g |= GD_G_SOLO_DRIFT;
        } else {
            double mid   = (a + b) / 2.0;
            double rel   = t->solo_drift_rel * mid;
            double allow = t->solo_drift_ns > rel ? t->solo_drift_ns : rel;
            if (fabs(a - b) > allow) g |= GD_G_SOLO_DRIFT;
        }
    }

    /* --- G_FREQ: the probe core was at its ramped frequency --------------
     * ramp_floor_ns is the canary from the idle-core turbo artifact: idle
     * cores push the probe into a higher turbo bin and the floor drops. A
     * floor ABOVE the threshold means the core was slower than the bracket
     * allows, which inflates every latency in the cell. */
    if (gd_missing(m->ramp_floor_ns) || m->ramp_floor_ns > t->freq_floor_ns)
        g |= GD_G_FREQ;

    /* --- G_IDLE: no foreign traffic inside the matched windows -----------
     * Ambient CAS during the solo window, as a fraction of the loaded
     * window's CAS, bounds how much of the loaded traffic was somebody else's.
     * Skipped on parked: a parked rung generates NO loaded traffic to compare
     * against, so the ratio is ~1 by construction and the gate would fail
     * every baseline cell.
     *
     * loaded_cas_rd <= 0 on a paced rung is deliberately NOT this gate's
     * failure -- it is G_MEMORY's, which already refuses cas_per_op < 0.80.
     * Missing counters do set it: a ratio nobody could compute is not a pass. */
    if (!parked && m->witness_pass) {
        if (gd_missing2(m->solo_cas_rd, m->loaded_cas_rd))
            g |= GD_G_IDLE;
        else if (m->loaded_cas_rd > 0.0
                 && m->solo_cas_rd / m->loaded_cas_rd > t->idle_frac_max)
            g |= GD_G_IDLE;
    }

    return g;
}

/* ====================================================================== */
/* the frozen result.csv row (ds §7.1)                                    */
/* ====================================================================== */

/* snprintf accumulation: @total is the length the row WOULD have, so it keeps
 * growing past @n and the caller can detect truncation by comparing the return
 * of gd_row_fmt() against its buffer size -- exactly snprintf's own contract.
 * When the buffer is already full we hand vsnprintf a NULL/0 destination,
 * which C11 7.21.6.5 explicitly allows and which still returns the length. */
static int gd_add(char *buf, size_t n, int total, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int gd_add(char *buf, size_t n, int total, const char *fmt, ...)
{
    char  *p    = NULL;
    size_t room = 0;
    if (buf && total >= 0 && (size_t)total < n) {
        p    = buf + total;
        room = n - (size_t)total;
    }
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(p, room, fmt, ap);
    va_end(ap);
    if (k < 0) return total;      /* encoding error: stop growing, never move back */
    return total + k;
}

/* A borrowed string field. NULL prints EMPTY rather than "(null)": a column
 * the run did not fill is absent, and glibc's "(null)" would parse as data. */
static const char *gd_s(const char *s)
{
    return s ? s : "";
}

/* One double column. NaN -> the empty field (convention 3 in the file header).
 * %.6g everywhere, which keeps a nanosecond p50 exact to the tenth and a
 * GB/s to six significant figures, and never emits an exponent for the
 * magnitudes this experiment produces. An infinity is written as the C
 * spelling and shows up as inf in the reducer, which is the correct alarm. */
static int gd_add_d(char *buf, size_t n, int total, double v)
{
    if (isnan(v)) return gd_add(buf, n, total, ",");
    return gd_add(buf, n, total, ",%.6g", v);
}

int gd_row_fmt(const gd_row_t *r, char *buf, size_t n)
{
    if (buf && n) buf[0] = '\0';
    if (!r) return 0;

    int c = 0;   /* running snprintf-style length */

    /* --- identity (cols 0-12) ------------------------------------------- */
    c = gd_add(buf, n, c, "%d", GD_SCHEMA_VERSION);
    c = gd_add(buf, n, c, ",%s", gd_s(r->run_id));
    c = gd_add(buf, n, c, ",%s", gd_s(r->git_sha));
    c = gd_add(buf, n, c, ",%s", gd_s(r->host_id));
    c = gd_add(buf, n, c, ",%s", gd_s(r->boot_id));
    c = gd_add(buf, n, c, ",%s", gd_s(r->logical_cell_id));
    c = gd_add(buf, n, c, ",%s", gd_s(r->pass_id));
    c = gd_add(buf, n, c, ",%ld", r->cell_seq);
    c = gd_add(buf, n, c, ",%d", r->rep);
    c = gd_add(buf, n, c, ",%d", r->order_idx);
    c = gd_add(buf, n, c, ",%s", gd_s(r->mapping_epoch));
    c = gd_add(buf, n, c, ",%s", gd_s(r->map_sha));
    /* The five 64-bit ids are hashes, not counts: hex, zero-padded and fixed
     * width so a human diffing two runs sees the change at a glance and a
     * spreadsheet cannot round one to a float. */
    c = gd_add(buf, n, c, ",0x%016llx", (unsigned long long)r->imc_model_id);

    /* --- placement (cols 13-25) ----------------------------------------- */
    c = gd_add(buf, n, c, ",%d", r->home_socket);
    c = gd_add(buf, n, c, ",%d", r->requester_socket);
    c = gd_add(buf, n, c, ",%d", r->probe_cpu);
    c = gd_add(buf, n, c, ",%s", gd_loc_name(r->loc));
    c = gd_add(buf, n, c, ",%s", gd_cha_mode_name(r->loc));
    c = gd_add(buf, n, c, ",%d", r->cha_x);
    c = gd_add(buf, n, c, ",%d", r->pressure_cha_id);   /* -1 = spread */
    c = gd_add(buf, n, c, ",0x%016llx", (unsigned long long)r->cha_weight_id);
    c = gd_add(buf, n, c, ",%d", r->imc_box_m);
    c = gd_add(buf, n, c, ",%d", r->pressure_imc_box);
    c = gd_add(buf, n, c, ",0x%016llx", (unsigned long long)r->pool_window_set_id);
    c = gd_add(buf, n, c, ",0x%016llx", (unsigned long long)r->probe_pool_id);
    c = gd_add(buf, n, c, ",0x%016llx", (unsigned long long)r->pressure_pool_id);

    /* --- pressure plan and achievement (cols 26-35) ---------------------- */
    /* pressure_target_frac carries the sentinels as -2 (parked) / -1
     * (unpaced); gd_rung_name() is the human spelling and lives in report.txt,
     * the CSV keeps the number so the reducer can filter arithmetically. */
    c = gd_add_d(buf, n, c, r->pressure_target_frac);
    c = gd_add_d(buf, n, c, r->pressure_target_gbps);
    c = gd_add_d(buf, n, c, r->pressure_target_mops);
    c = gd_add(buf, n, c, ",%llu", (unsigned long long)r->pressure_completed_ops);
    c = gd_add_d(buf, n, c, r->pressure_achieved_mops);
    c = gd_add_d(buf, n, c, r->pressure_lookup_per_op);
    c = gd_add_d(buf, n, c, r->pressure_hit_per_op);
    c = gd_add_d(buf, n, c, r->pressure_dir_per_op);
    c = gd_add_d(buf, n, c, r->pressure_gdir_mops);
    c = gd_add_d(buf, n, c, r->pressure_dram_gbps);

    /* --- the probe sample (cols 36-46) ----------------------------------- */
    c = gd_add(buf, n, c, ",%ld", r->probe_samples);
    c = gd_add(buf, n, c, ",%llu", (unsigned long long)r->probe_completed_ops);
    c = gd_add_d(buf, n, c, r->solo_before_p50_ns);
    c = gd_add_d(buf, n, c, r->solo_after_p50_ns);
    c = gd_add_d(buf, n, c, r->matched_solo_p50_ns);
    c = gd_add_d(buf, n, c, r->loaded_p25_ns);
    c = gd_add_d(buf, n, c, r->loaded_p50_ns);
    c = gd_add_d(buf, n, c, r->loaded_p75_ns);
    c = gd_add_d(buf, n, c, r->loaded_p95_ns);
    c = gd_add_d(buf, n, c, r->loaded_p99_ns);
    c = gd_add_d(buf, n, c, r->delta_p50_ns);

    /* --- the localization witnesses (cols 47-56) ------------------------- */
    c = gd_add_d(buf, n, c, r->cha_tor_inserts);
    c = gd_add_d(buf, n, c, r->cha_tor_occupancy);
    c = gd_add_d(buf, n, c, r->cha_ingress_inserts);
    c = gd_add_d(buf, n, c, r->cha_ingress_rejects);
    c = gd_add_d(buf, n, c, r->m2m_dir_lookup);
    c = gd_add_d(buf, n, c, r->m2m_imc_reads);
    c = gd_add_d(buf, n, c, r->imc_cas_rd);
    c = gd_add_d(buf, n, c, r->imc_cas_wr);
    c = gd_add_d(buf, n, c, r->imc_rpq_inserts);
    c = gd_add_d(buf, n, c, r->imc_rpq_occupancy);

    /* --- machine state and the verdict (cols 57-59) ---------------------- */
    c = gd_add_d(buf, n, c, r->probe_core_khz);
    /* The as-found 0x1a4, recorded not restored-to-a-constant. It is signed
     * so a run that could not read the MSR can write -1 and be told apart
     * from a genuine 0. */
    c = gd_add(buf, n, c, ",%lld", r->pf_0x1a4);
    /* 14 gates today, so four hex digits are exact and stable; widening the
     * mask past 0xffff is a schema bump, like adding a column. */
    c = gd_add(buf, n, c, ",0x%04x", r->gate_flags & 0xffffu);

    return c;
}

int gd_csv_count_fields(const char *line)
{
    if (!line || !*line) return 0;
    int n = 1;
    for (const char *p = line; *p; p++) if (*p == ',') n++;
    return n;
}

/* ====================================================================== */
/* Latin-square cell order (ds §4.3)                                      */
/* ====================================================================== */

/* splitmix64 -- the same stream hi_chain.c and src/coherence/hi_lists.c use,
 * so an order is reproducible from (seed, rep) alone and the manifest needs to
 * freeze nothing else. */
static uint64_t gd_split(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

int gd_order_shuffle(int nloc, int nrung, int rep, uint64_t seed,
                     int *out, int max)
{
    if (!out || nloc <= 0 || nrung <= 0 || max < 0) return -1;
    if (nloc > INT_MAX / nrung) return -1;      /* the product must be an int */

    const int total = nloc * nrung;
    if (max < total) return -1;

    for (int i = 0; i < total; i++) out[i] = i;   /* loc * nrung + rung */

    /* The rep is folded in with the golden ratio so consecutive reps get
     * unrelated streams rather than adjacent ones -- ds §4.3 wants each rep to
     * be an independent ordering of the same product, not a rotation of it.
     * A negative rep is accepted and simply selects another stream. */
    uint64_t st = seed ^ (0x9E3779B97F4A7C15ull * (uint64_t)(int64_t)rep);

    /* Fisher-Yates, high to low. The `% (i+1)` bias is below 2^-58 for any
     * product this matrix can have (4 x 8), and matching hi_chain.c matters
     * more here than removing it. */
    for (int i = total - 1; i > 0; i--) {
        int j = (int)(gd_split(&st) % (uint64_t)(i + 1));
        int tmp = out[i]; out[i] = out[j]; out[j] = tmp;
    }
    return total;
}
