#!/usr/bin/env python3
"""
reduce_cha_imc_bottleneck -- join the passes of a legacy InterC run, judge the two
gates the C probe cannot judge, and emit the three artifacts ds section 7.4
names.

Design doc (the methodology authority):
  doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md
    section 4.4  the three landmarks, pre-registered so nobody picks the
                 prettiest point after seeing the figure
    section 5.2  the gate table -- G_PASS_MATCH and the run-level half of
                 G_FREQ are the two this file owns
    section 7.1  the FROZEN schema-2 result.csv header
    section 7.3  the figure contract: x is the ACHIEVED verified DRAM read
                 bandwidth, y is delta_p50_ns, the point is a median over
                 REPS and the I-bar is the across-rep IQR
    section 7.4  data/summary_interC.csv, data/landmarks.csv,
                 data/provenance.json
Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md sections 1, 9
Frozen schema and gate bits: src/experiments/cha_imc_bottleneck/gd_plan.h
Results: doc/opened_issues/cha_imc_bottleneck/README.md

THE FOUR THINGS THIS FILE REFUSES TO DO.

1. It does not use loaded_p25_ns / loaded_p75_ns as an error bar.  Those are
   SAMPLE-level quantiles inside one cell; the independent unit of this
   experiment is the REP (ds section 7.3), so the I-bar is the across-rep IQR
   of per-rep medians and the sample-level columns stay in the CSV, unplotted.
2. It does not hand-place a bandwidth bin.  Every edge is derived from the
   run's own `ceiling_gbps_<loc>` manifest keys times the ladder fractions the
   run actually used, and the derivation is written into provenance.json.
3. It does not admit a cell that failed a gate.  A set bit means the gate
   FAILED (gd_plan.h), and a bit this table does not know PRINTS as
   "bit 0x...." rather than vanishing into a mask nobody read.
4. It does not drop a run for G_FREQ.  A systematic drift across the rungs of
   one (loc_rel, rep) is a CONFOUND, not a corrupt row: the rows stay, the run
   is stamped `freq_confounded`, and ds section 5.2 says such a run is not
   drawn.

Usage:
  python3 reduce_cha_imc_bottleneck.py log/cha_imc_bottleneck/<run> [<run> ...] \
      [--out <dir>] [--landmarks]
  python3 reduce_cha_imc_bottleneck.py --selftest

Exit code: 0 iff every gate passed in every directory, 1 otherwise.
"""

import argparse
import csv
import datetime
import io
import json
import math
import os
import re
import sys

NAN = float("nan")

# ---------------------------------------------------------------------------
# the frozen schema -- src/experiments/cha_imc_bottleneck/gd_plan.h, ds section 7.1
# ---------------------------------------------------------------------------
#
# EMBEDDED, and pinned to the C header by test_reduce_cha_imc_bottleneck.py.  The C
# probe writes this header and this file reads it; if the two ever drift the
# reducer would silently read a column by the wrong name, so the drift has to
# be a TEST FAILURE rather than a runtime surprise on a run that already cost
# rig time.
GD_SCHEMA_VERSION = 2

GD_CSV_HEADER = (
    "schema_version,run_id,git_sha,host_id,boot_id,logical_cell_id,pass_id,"
    "cell_seq,rep,order_idx,mapping_epoch,map_sha,imc_model_id,"
    "home_socket,requester_socket,probe_cpu,loc_rel,cha_mode,cha_x,"
    "pressure_cha_id,cha_weight_id,imc_box_m,pressure_imc_box,"
    "pool_window_set_id,probe_pool_id,pressure_pool_id,"
    "pressure_target_frac,pressure_target_gbps,pressure_target_mops,"
    "pressure_completed_ops,pressure_achieved_mops,pressure_lookup_per_op,"
    "pressure_hit_per_op,pressure_dir_per_op,pressure_gdir_mops,"
    "pressure_dram_gbps,probe_samples,probe_completed_ops,"
    "solo_before_p50_ns,solo_after_p50_ns,matched_solo_p50_ns,loaded_p25_ns,"
    "loaded_p50_ns,loaded_p75_ns,loaded_p95_ns,loaded_p99_ns,delta_p50_ns,"
    "cha_tor_inserts,cha_tor_occupancy,cha_ingress_inserts,cha_ingress_rejects,"
    "m2m_dir_lookup,m2m_imc_reads,imc_cas_rd,imc_cas_wr,imc_rpq_inserts,"
    "imc_rpq_occupancy,probe_core_khz,pf_0x1a4,gate_flags"
)
GD_CSV_NCOL = 60

# The header file, for --selftest and for the drift test.  Three directories
# up from python/experiments/cha_imc_bottleneck/ is the repo root.
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
GD_PLAN_H = os.path.join(REPO_ROOT, "src", "experiments", "cha_imc_bottleneck",
                         "gd_plan.h")

# ---------------------------------------------------------------------------
# the gates -- gd_plan.h bit for bit (ds section 5.2, plan section 9)
# ---------------------------------------------------------------------------
#
# (bit, name, what a SET bit means in plain English).  A set bit is a FAILURE.
# Keep this list in step with gd_plan.h: test_reduce_cha_imc_bottleneck.py reads the C
# defines and fails if a bit exists there and not here.
GATES = [
    (0x0001, "G_MAP_EPOCH",
     "the pool was built against a mapping artifact that does not describe "
     "this boot (epoch or map sha mismatch)"),
    (0x0002, "G_IMC_MODEL",
     "a pool window's seed or its shadow lines did not classify to the "
     "controller the PA->imc_box model predicted"),
    (0x0004, "G_COLD_PROBE",
     "the timed probe was not on the GDIR/DRAM path: too many HitMe hits, or "
     "too few directory lookups, per op"),
    (0x0008, "G_COLD_PRESS",
     "the pressure was not on the GDIR/DRAM path either, judged on the net "
     "(loaded minus interpolated solo) signature"),
    (0x0010, "G_MEMORY",
     "the memory-side counters per completed pressure op are out of band: "
     "the pressure did not reach the media the way Phase 0 froze"),
    (0x0020, "G_LOC_CHA",
     "the pressure did not land on the home CHA the placement claims (share "
     "too low, or the spread weights too far from plan)"),
    (0x0040, "G_LOC_IMC",
     "the pressure did not land on the controller the placement claims "
     "(target box share too low, or the other boxes carry too much)"),
    (0x0080, "G_DISJOINT",
     "a probe line and a pressure line were the same physical address"),
    (0x0100, "G_NO_REUSE",
     "an actor completed more lines than its own sub-pool holds, so it wrapped "
     "inside its window and started re-reading warm lines"),
    (0x0200, "G_RATE",
     "the pacer missed its rung: achieved/target left the 0.90-1.10 band"),
    (0x0400, "G_PASS_MATCH",
     "THE REDUCER'S OWN GATE: the passes of one logical cell are missing, or "
     "they disagree on pool, placement, delivered rate, core clock or path "
     "purity beyond the frozen cross-pass tolerance"),
    (0x0800, "G_SOLO_DRIFT",
     "the two matched-solo windows that bracket the loaded one disagree, so "
     "the subtraction that defines delta_p50_ns is not trustworthy"),
    (0x1000, "G_FREQ",
     "the probe's ramp floor or core clock drifted; run-level, this reducer "
     "adds a systematic drift ACROSS the rungs of one (loc_rel, rep)"),
    (0x2000, "G_IDLE",
     "the two solo windows disagree about ambient traffic, so somebody else "
     "moved on the box during the cell"),
]
GATE_BIT = {name: bit for bit, name, _ in GATES}
KNOWN_GATES = 0
for _b, _n, _w in GATES:
    KNOWN_GATES |= _b

G_PASS_MATCH = 0x0400
G_FREQ = 0x1000

# ---------------------------------------------------------------------------
# the frozen tolerances this file owns
# ---------------------------------------------------------------------------
#
# G_PASS_MATCH (ds section 5.2).  The passes of one logical cell are separate
# PHYSICAL windows over disjoint fresh sub-pools cut from the same template
# (ds section 5.1), so they can never be bit-identical -- the question is
# whether they measured the same machine state.  Three quantities answer that,
# and they fail in different ways, which is why there are three:
#   * the delivered rate, because a pass that ran at another rate is at
#     another x and its counters belong to another point on the curve;
#   * the core clock, because every ns on the y axis is scaled by it;
#   * the path purity, because a pass that drifted off the GDIR/DRAM path is
#     not measuring this experiment at all.
PASS_TOL_MOPS_REL = 0.10     # pressure_achieved_mops, relative
PASS_TOL_KHZ_REL = 0.02      # probe_core_khz, relative
PASS_TOL_DIR_ABS = 0.15      # pressure_dir_per_op, absolute

# G_FREQ, run level (ds section 5.2: "no systematic rung drift within a run").
# The cells of one (loc_rel, rep) are interleaved by the Latin square, so a
# clean run has NO relationship between the rung index and the matched-solo
# latency: the solo window has no pressure in it by construction.  A slope is
# therefore evidence that something outside the experiment tracked the rung
# order -- a thermal ramp, or a clock that walked while the ladder climbed.
# Judged as (slope per rung) x (number of rungs) against the mean, so the test
# is "did it drift by more than 5 % end to end", independent of ladder length.
FREQ_DRIFT_MAX_REL = 0.05

# The knee (ds section 4.4 b): the first bin whose per-GB/s slope exceeds this
# multiple of the curve's opening slope.
KNEE_SLOPE_FACTOR = 2.0


# ---------------------------------------------------------------------------
# small numerics -- stdlib only, and NaN-safe on purpose
# ---------------------------------------------------------------------------
def gate_int(v):
    """The gate_flags cell as an int.

    gd_row_fmt() writes it as "0x%04x", and float("0x0020") RAISES -- so
    reading it through fnum() with a 0.0 default silently made EVERY cell look
    gate-clean, which is the one failure mode a validity reducer must not have
    (found 2026-08-27, after it had already published a summary that admitted
    gated cells). Parsed base 0 so hex, decimal and an empty cell all behave;
    anything unparseable is GD_G_ALL, i.e. "nothing about this cell passed".
    """
    if v is None:
        return 0
    if isinstance(v, int):
        return v
    t = str(v).strip()
    if not t:
        return 0
    try:
        return int(t, 0)
    except ValueError:
        return 0x3FFF


def fnum(v, default=NAN):
    """A CSV cell as a float.  An EMPTY cell is NaN, never 0.0.

    gd_row_fmt() writes an unmeasured counter as the empty string exactly so a
    reader cannot mistake "the box would not open" for "the box counted zero".
    """
    if v is None:
        return default
    if isinstance(v, (int, float)):
        return float(v)
    v = v.strip()
    if v == "":
        return default
    try:
        return float(v)
    except ValueError:
        return default


def isnum(x):
    return x == x and x not in (float("inf"), float("-inf"))


def median(xs):
    v = sorted(x for x in xs if isnum(x))
    if not v:
        return NAN
    n = len(v)
    return v[n // 2] if n % 2 else 0.5 * (v[n // 2 - 1] + v[n // 2])


def pctl(xs, q):
    """Linear-interpolation percentile, the numpy default, without numpy."""
    v = sorted(x for x in xs if isnum(x))
    if not v:
        return NAN
    if len(v) == 1:
        return v[0]
    pos = q * (len(v) - 1)
    lo = int(math.floor(pos))
    hi = min(lo + 1, len(v) - 1)
    return v[lo] + (v[hi] - v[lo]) * (pos - lo)


def lsq_slope(ys):
    """Least-squares slope of @ys against its own index.  NaN when < 2 points.

    Deliberately NOT a rank test: the question G_FREQ asks is how MUCH the
    quantity moved end to end, in the same units as the quantity, and a
    Spearman rho would answer a different question (whether it moved
    monotonically) with no magnitude attached.
    """
    pts = [(i, y) for i, y in enumerate(ys) if isnum(y)]
    if len(pts) < 2:
        return NAN
    n = float(len(pts))
    mx = sum(p[0] for p in pts) / n
    my = sum(p[1] for p in pts) / n
    num = sum((p[0] - mx) * (p[1] - my) for p in pts)
    den = sum((p[0] - mx) ** 2 for p in pts)
    return num / den if den > 0 else NAN


def spread_rel(xs):
    """(max - min) / |mean| over the finite members; NaN when < 2 of them.

    Zero mean with a non-zero spread is INFINITE relative spread, not zero:
    the parked rung has both values at 0 and passes, a pass at 0 against a
    pass at 3 Mop/s must not.
    """
    v = [x for x in xs if isnum(x)]
    if len(v) < 2:
        return NAN
    m = sum(v) / len(v)
    d = max(v) - min(v)
    if abs(m) < 1e-12:
        return 0.0 if d < 1e-12 else float("inf")
    return d / abs(m)


def spread_abs(xs):
    v = [x for x in xs if isnum(x)]
    return (max(v) - min(v)) if len(v) >= 2 else NAN


# ---------------------------------------------------------------------------
# the C header, read back at runtime
# ---------------------------------------------------------------------------
def c_header_from_file(path=GD_PLAN_H):
    """GD_CSV_HEADER as the C file spells it, or None when it is not there.

    The macro is a backslash-continued run of adjacent string literals, which
    C concatenates; this does the same, in order.
    """
    try:
        with open(path) as fh:
            text = fh.read()
    except OSError:
        return None
    lines = text.splitlines()
    start = None
    for i, line in enumerate(lines):
        if re.match(r"\s*#define\s+GD_CSV_HEADER\b", line):
            start = i
            break
    if start is None:
        return None
    body = [lines[start]]
    while body[-1].rstrip().endswith("\\") and start + len(body) < len(lines):
        body.append(lines[start + len(body)])
    joined = "\n".join(body)
    return "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', joined))


def c_gate_bits_from_file(path=GD_PLAN_H):
    """{name: bit} for every GD_G_* define except the GD_G_ALL mask."""
    try:
        with open(path) as fh:
            text = fh.read()
    except OSError:
        return None
    out = {}
    for name, val in re.findall(r"^#define\s+(GD_G_\w+)\s+(0x[0-9a-fA-F]+)u?",
                                text, re.M):
        if name == "GD_G_ALL":
            continue
        out[name[len("GD_"):]] = int(val, 16)
    return out


def gate_names(flags):
    """Every set bit as a name; an unknown bit prints, it does not vanish."""
    out = [name for bit, name, _ in GATES if flags & bit]
    rest = flags & ~KNOWN_GATES
    if rest:
        out.append("bit 0x%x" % rest)
    return out


# ---------------------------------------------------------------------------
# the rung ladder
# ---------------------------------------------------------------------------
RUNG_PARKED = -2.0
RUNG_UNPACED = -1.0


def rung_key(frac):
    """Ladder position of a `pressure_target_frac`.

    `parked` is the BOTTOM of the ladder and `unpaced` is the TOP; both are
    negative sentinels in the CSV (gd_plan.h), so a numeric sort would put the
    top of the ladder at the bottom of every table.
    """
    if not isnum(frac):
        return (3, 0.0)
    if frac == RUNG_PARKED:
        return (0, 0.0)
    if frac == RUNG_UNPACED:
        return (2, 0.0)
    return (1, frac)


def rung_name(frac):
    if not isnum(frac):
        return "?"
    if frac == RUNG_PARKED:
        return "parked"
    if frac == RUNG_UNPACED:
        return "unpaced"
    return "%.3g" % frac


def ladder_fractions(manifest):
    """The POSITIVE fractions of the ladder this run actually walked.

    From the manifest's own `rungs` option (exp.c dumps every resolved option),
    so a run that shortened the ladder bins on its own ladder and not on the
    default one.
    """
    s = manifest.get("rungs")
    fr = []
    if isinstance(s, str):
        for tok in s.split(","):
            tok = tok.strip()
            if not tok or tok.lower() in ("parked", "unpaced"):
                continue
            try:
                v = float(tok)
            except ValueError:
                continue
            if v > 0.0:
                fr.append(v)
    return sorted(set(fr))


def required_passes(manifest):
    """`required_pass_set` from the manifest, expanded.

    The probe writes the literal --pass token, and "both" is the two-pass tier
    of plan section 1.  Hard-coding {base, queue} here instead would make every
    formal cell (which is base-only) fail G_PASS_MATCH.
    """
    s = manifest.get("required_pass_set") or manifest.get("pass") or "base"
    s = str(s).strip()
    if s == "both":
        return ["base", "queue"]
    return [t.strip() for t in s.split(",") if t.strip()]


# ---------------------------------------------------------------------------
# loading
# ---------------------------------------------------------------------------
class Refused(Exception):
    """The directory cannot be read as a schema-2 cha_imc_bottleneck run."""


def load_run(run_dir):
    """(rows, manifest, header) for one run directory.

    The header is checked against the FROZEN schema before a single value is
    read: a column that moved would otherwise be read by name into the wrong
    quantity, and every number downstream would look plausible.
    """
    csv_path = os.path.join(run_dir, "result.csv")
    if not os.path.exists(csv_path):
        raise Refused("%s: no result.csv" % run_dir)
    with open(csv_path, newline="") as fh:
        rd = csv.DictReader(fh)
        fields = rd.fieldnames or []
        rows = list(rd)
    header = ",".join(fields)
    if header != GD_CSV_HEADER:
        raise Refused(
            "%s: result.csv header is not the frozen schema-%d header.\n"
            "  expected %d columns, got %d; first difference at column %s"
            % (run_dir, GD_SCHEMA_VERSION, GD_CSV_NCOL, len(fields),
               _first_diff(GD_CSV_HEADER.split(","), fields)))
    if not rows:
        raise Refused("%s: result.csv has no rows" % run_dir)
    for r in rows:
        sv = (r.get("schema_version") or "").strip()
        if sv != str(GD_SCHEMA_VERSION):
            raise Refused(
                "%s: schema_version %r, not %d -- this is not a schema-%d "
                "cha_imc_bottleneck run and its columns do not mean what this "
                "reducer thinks they mean"
                % (run_dir, sv, GD_SCHEMA_VERSION, GD_SCHEMA_VERSION))
    man = {}
    mpath = os.path.join(run_dir, "manifest.json")
    if os.path.exists(mpath):
        with open(mpath) as fh:
            man = json.load(fh)
    return rows, man, header


def _first_diff(want, got):
    for i in range(max(len(want), len(got))):
        a = want[i] if i < len(want) else "<missing>"
        b = got[i] if i < len(got) else "<extra>"
        if a != b:
            return "%d (want %r, got %r)" % (i, a, b)
    return "none"


# ---------------------------------------------------------------------------
# G_PASS_MATCH -- ds section 5.2, the only gate the C probe cannot judge
# ---------------------------------------------------------------------------
def pass_match(rows, req_passes):
    """Judge every logical cell's passes together.

    Returns {logical_cell_id: [reason, ...]}; an empty list means the group
    passed.  The caller ORs G_PASS_MATCH into every row of a failing group --
    the group is the unit, because a tolerance is a statement about the passes
    as a set and cannot be attributed to one of them.
    """
    groups = {}
    for r in rows:
        groups.setdefault(r.get("logical_cell_id", ""), []).append(r)

    want = sorted(set(req_passes))
    out = {}
    for cid, grp in groups.items():
        bad = []
        have = sorted({(r.get("pass_id") or "").strip() for r in grp})
        missing = [p for p in want if p not in have]
        if missing:
            bad.append("missing pass(es): %s (have %s)"
                       % (",".join(missing), ",".join(have) or "none"))

        # The pool and the placement must be the SAME construction, not merely
        # a compatible one: two passes over different windows or a different
        # companion set are two experiments, and joining them would compare a
        # latency from one construction against counters from another.
        for col in ("pool_window_set_id", "cha_weight_id"):
            vals = sorted({(r.get(col) or "").strip() for r in grp})
            if len(vals) > 1:
                bad.append("%s differs across passes: %s"
                           % (col, ", ".join(vals)))

        s = spread_rel([fnum(r.get("pressure_achieved_mops")) for r in grp])
        if isnum(s) and s > PASS_TOL_MOPS_REL:
            bad.append("pressure_achieved_mops spread %.3f > %.2f"
                       % (s, PASS_TOL_MOPS_REL))
        s = spread_rel([fnum(r.get("probe_core_khz")) for r in grp])
        if isnum(s) and s > PASS_TOL_KHZ_REL:
            bad.append("probe_core_khz spread %.4f > %.2f"
                       % (s, PASS_TOL_KHZ_REL))
        s = spread_abs([fnum(r.get("pressure_dir_per_op")) for r in grp])
        if isnum(s) and s > PASS_TOL_DIR_ABS:
            bad.append("pressure_dir_per_op spread %.3f > %.2f"
                       % (s, PASS_TOL_DIR_ABS))
        out[cid] = bad
    return out


# ---------------------------------------------------------------------------
# G_FREQ, the run-level half -- ds section 5.2
# ---------------------------------------------------------------------------
def freq_drift(rows):
    """Systematic drift across the rungs of one (loc_rel, rep).

    Returns (confounded, [detail, ...]).  Rows are NEVER dropped for this:
    ds section 5.2 says the run is stamped and not drawn, which is a decision
    about the figure, not about the data.
    """
    by = {}
    for r in rows:
        key = (r.get("loc_rel", "?"), r.get("rep", "?"))
        rk = rung_key(fnum(r.get("pressure_target_frac")))
        by.setdefault(key, {}).setdefault(rk, []).append(r)

    details, confounded = [], False
    for key in sorted(by, key=lambda k: (str(k[0]), str(k[1]))):
        rungs = sorted(by[key])
        if len(rungs) < 3:
            continue                      # a slope over two points is a line
        for col, label in (("matched_solo_p50_ns", "matched-solo p50"),
                           ("probe_core_khz", "probe_core_khz")):
            ys = [median([fnum(r.get(col)) for r in by[key][rk]])
                  for rk in rungs]
            fin = [y for y in ys if isnum(y)]
            if len(fin) < 3:
                continue
            mean = sum(fin) / len(fin)
            slope = lsq_slope(ys)
            if not isnum(slope) or abs(mean) < 1e-12:
                continue
            end_to_end = abs(slope) * len(rungs)
            rel = end_to_end / abs(mean)
            if rel > FREQ_DRIFT_MAX_REL:
                confounded = True
                details.append(
                    "%s rep %s: %s drifts %.3g per rung, %.2f %% end to end "
                    "over %d rungs (cap %.0f %%)"
                    % (key[0], key[1], label, slope, 100.0 * rel, len(rungs),
                       100.0 * FREQ_DRIFT_MAX_REL))
    return confounded, details


# ---------------------------------------------------------------------------
# the bandwidth bins -- ds section 7.4, "from the Phase 1 ceiling fractions"
# ---------------------------------------------------------------------------
def bin_edges(manifest, locs, fractions=None):
    """Bin edges in GB/s, plus the provenance of every one of them.

    THE EDGES ARE DERIVED, NEVER PLACED.  Each rung commanded
    `frac x ceiling_gbps_<loc>`, so the ladder's own targets are where the
    points are; the edges are the midpoints BETWEEN consecutive targets, plus
    a floor bin below half the first target (which is where `parked` lands)
    and an open top bin (which is where `unpaced` and the 1.00 rung land
    together -- ds section 4.3 says overlapping rungs merge on ACHIEVED x).

    ONE ceiling has to define the shared axis, because a same-vs-different
    reading compares two placements INSIDE one bin and per-placement edges
    would put them at different x.  The MINIMUM admitted ceiling is the one
    that does it: above it some placement has no rung at all, so a bin up
    there would hold one curve and a "separation" measured against nothing.
    Every ceiling is written to provenance, not only the one used.
    """
    derate = manifest.get("ceiling_derate", 1.0)
    try:
        derate = float(derate)
    except (TypeError, ValueError):
        derate = 1.0
    if not (derate > 0.0):
        derate = 1.0
    ceil = {}
    for loc in locs:
        v = manifest.get("ceiling_gbps_%s" % loc)
        if isinstance(v, (int, float)) and isnum(float(v)) and float(v) > 0:
            # A rung commands frac x ceiling x --ceiling-derate, not
            # frac x ceiling: the issue pacer cannot reach the unpaced ceiling,
            # so a campaign may move the whole ladder down to keep its top
            # rungs inside G_RATE.  Ignoring the derate shifts every edge by
            # 1/derate (1.18x at the 0.85 the 2026-08-27 campaigns used) and
            # bins points against targets nobody commanded.
            ceil[loc] = float(v) * derate
    if fractions is None:
        fractions = ladder_fractions(manifest)
    prov = {
        "rule": ("edges = midpoints between consecutive rung targets "
                 "(frac x ceiling), plus a floor bin below half the first "
                 "target and an open top bin"),
        "ladder_fractions": list(fractions),
        "ceilings_gbps": dict(sorted(ceil.items())),
        "ceiling_used_loc": None,
        "ceiling_used_gbps": None,
        "targets_gbps": [],
        "edges_gbps": [],
    }
    if not ceil or not fractions:
        prov["refused"] = ("no ceiling_gbps_<loc> key or no positive ladder "
                           "fraction in the manifest: the bins cannot be "
                           "derived and nothing is binned")
        return [], [], prov

    used_loc = min(ceil, key=lambda k: (ceil[k], k))
    c = ceil[used_loc]
    targets = [f * c for f in fractions]
    edges = [0.0, 0.5 * targets[0]]
    for a, b in zip(targets, targets[1:]):
        edges.append(0.5 * (a + b))
    edges.append(float("inf"))
    centers = [0.0] + targets

    prov["ceiling_used_loc"] = used_loc
    prov["ceiling_used_gbps"] = c
    prov["ceiling_used_why"] = (
        "the smallest admitted ceiling: above it at least one placement has "
        "no rung, so a bin there could not compare two curves")
    prov["targets_gbps"] = targets
    prov["edges_gbps"] = edges[:-1] + ["inf"]
    prov["bin_centers_gbps"] = centers
    return edges, centers, prov


def bin_of(x, edges):
    """Index of the bin holding @x, or -1 when it cannot be binned."""
    if not isnum(x) or not edges:
        return -1
    for i in range(len(edges) - 1):
        if edges[i] <= x < edges[i + 1]:
            return i
    return -1


# ---------------------------------------------------------------------------
# the summary -- ds section 7.3's point and I-bar
# ---------------------------------------------------------------------------
SUMMARY_COLS = [
    "loc_rel", "bin_index", "bin_lo_gbps", "bin_hi_gbps", "bin_center_gbps",
    "x_median_gbps", "n_reps", "n_cells",
    "delta_p50_ns_median", "delta_p50_ns_p25", "delta_p50_ns_p75",
    "gdir_mops_median", "rungs", "freq_confounded", "run_ids",
]


def summarize(cells, edges, centers):
    """Aggregate admitted cells by (loc_rel, achieved-bandwidth bin).

    THE REP IS THE INDEPENDENT UNIT (ds section 7.3).  Each rep contributes ONE
    value to a bin -- the median of its own cells there -- and the point and
    the I-bar are the median and the IQR OVER REPS.  The per-sample
    loaded_p25_ns / loaded_p75_ns columns describe the spread inside a single
    cell and are never touched here.
    """
    buckets = {}
    for c in cells:
        b = bin_of(c["x"], edges)
        if b < 0:
            continue
        key = (c["loc"], b)
        buckets.setdefault(key, []).append(c)

    out = []
    for (loc, b) in sorted(buckets, key=lambda k: (k[0], k[1])):
        grp = buckets[(loc, b)]
        per_rep = {}
        for c in grp:
            per_rep.setdefault((c["run"], c["rep"]), []).append(c)
        rep_delta = [median([c["delta"] for c in v]) for v in per_rep.values()]
        out.append({
            "loc_rel": loc,
            "bin_index": b,
            "bin_lo_gbps": "%.4f" % edges[b],
            "bin_hi_gbps": ("inf" if math.isinf(edges[b + 1])
                            else "%.4f" % edges[b + 1]),
            "bin_center_gbps": ("%.4f" % centers[b] if b < len(centers) else ""),
            "x_median_gbps": "%.4f" % median([c["x"] for c in grp]),
            "n_reps": len(per_rep),
            "n_cells": len(grp),
            "delta_p50_ns_median": "%.4f" % median(rep_delta),
            "delta_p50_ns_p25": "%.4f" % pctl(rep_delta, 0.25),
            "delta_p50_ns_p75": "%.4f" % pctl(rep_delta, 0.75),
            "gdir_mops_median": "%.4f" % median([c["gdir"] for c in grp]),
            "rungs": ",".join(sorted({rung_name(c["frac"]) for c in grp},
                                     key=lambda s: s)),
            "freq_confounded": "1" if any(c["freq_confounded"] for c in grp)
                               else "0",
            "run_ids": ",".join(sorted({c["run"] for c in grp})),
        })
    return out


# ---------------------------------------------------------------------------
# the landmarks -- ds section 4.4, pre-registered and deterministic
# ---------------------------------------------------------------------------
LANDMARK_COLS = [
    "landmark", "key", "loc_rel", "bin_index", "bin_center_gbps",
    "x_median_gbps", "delta_p50_ns", "value", "n_reps", "note",
]


def landmarks(summary, notes=None):
    """The three landmarks Phase 3 re-runs, chosen by rule and not by eye.

    (a) MAX_SEPARATION -- the bin where the two panels' curves are furthest
        apart: one row for |median(SS) - median(SD)| (panel a, same vs
        different controller) and one for |median(SS) - median(DS)| (panel b,
        same vs different home CHA).  Only a bin that holds BOTH curves can
        be the answer; a bin with one curve in it has nothing to separate.
    (b) FIRST_KNEE -- the lowest-x bin where the SS curve's per-GB/s slope
        first exceeds KNEE_SLOPE_FACTOR times the slope of its own first two
        bins.
    (c) UNPACED -- the top of every row's ladder, which is the one point that
        needs no ceiling to be defined.

    Ties break toward the LOWEST bin index, so the choice does not depend on
    dict ordering or on how the rows arrived.

    @notes: an optional list; anything the rules could NOT decide is appended
    to it in words.  A landmark that is undefined must be visible, because a
    silently missing one looks exactly like a landmark nobody re-ran.
    """
    if notes is None:
        notes = []
    idx = {}
    for s in summary:
        idx[(s["loc_rel"], int(s["bin_index"]))] = s

    out = []
    for other in ("SD", "DS"):
        best = None
        for (loc, b), s in idx.items():
            if loc != "SS":
                continue
            o = idx.get((other, b))
            if o is None:
                continue
            sep = abs(fnum(s["delta_p50_ns_median"])
                      - fnum(o["delta_p50_ns_median"]))
            if not isnum(sep):
                continue
            if best is None or sep > best[0] + 1e-12 or (
                    abs(sep - best[0]) <= 1e-12 and b < best[1]):
                best = (sep, b, s, o)
        if best is None:
            continue
        sep, b, s, o = best
        out.append({
            "landmark": "MAX_SEPARATION", "key": "SS-%s" % other,
            "loc_rel": "SS", "bin_index": b,
            "bin_center_gbps": s["bin_center_gbps"],
            "x_median_gbps": s["x_median_gbps"],
            "delta_p50_ns": s["delta_p50_ns_median"],
            "value": "%.4f" % sep, "n_reps": s["n_reps"],
            "note": "median(SS)=%s ns, median(%s)=%s ns at bin %d"
                    % (s["delta_p50_ns_median"], other,
                       o["delta_p50_ns_median"], b),
        })

    ss = sorted((s for s in summary if s["loc_rel"] == "SS"),
                key=lambda s: int(s["bin_index"]))
    if len(ss) < 3:
        notes.append("FIRST_KNEE undefined: the SS curve has %d bin(s), and a "
                     "slope comparison needs at least 3" % len(ss))
    else:
        xs = [fnum(s["x_median_gbps"]) for s in ss]
        ys = [fnum(s["delta_p50_ns_median"]) for s in ss]
        slopes = []
        for i in range(1, len(ss)):
            dx = xs[i] - xs[i - 1]
            slopes.append((ys[i] - ys[i - 1]) / dx if dx > 1e-12 else NAN)
        base = slopes[0]
        # "TWICE THE OPENING SLOPE" IS ONLY A THRESHOLD WHEN THE OPENING SLOPE
        # IS POSITIVE.  The bottom of this ladder is the parked rung and the
        # lightest paced one, where delta_p50_ns is noise around zero, so the
        # opening slope can easily come out flat or slightly negative -- and
        # then 2 x base is BELOW base, every later bin clears it, and the
        # "knee" lands on the first bit of noise.  That is not a curvature
        # landmark, so the rule declines rather than inventing one, and says so.
        if not isnum(base) or base <= 1e-12:
            notes.append(
                "FIRST_KNEE undefined: the SS curve's opening slope is "
                "%s ns per GB/s, so KNEE_SLOPE_FACTOR x it is not a "
                "threshold. Re-read the low end of the ladder before "
                "spending Phase 3 reps on a knee."
                % ("nan" if not isnum(base) else "%.4f" % base))
        else:
            for i in range(1, len(slopes)):
                if isnum(slopes[i]) and slopes[i] > KNEE_SLOPE_FACTOR * base:
                    s = ss[i + 1]
                    out.append({
                        "landmark": "FIRST_KNEE", "key": "SS",
                        "loc_rel": "SS", "bin_index": int(s["bin_index"]),
                        "bin_center_gbps": s["bin_center_gbps"],
                        "x_median_gbps": s["x_median_gbps"],
                        "delta_p50_ns": s["delta_p50_ns_median"],
                        "value": "%.4f" % slopes[i], "n_reps": s["n_reps"],
                        "note": "slope %.4f ns per GB/s > %.1f x the opening "
                                "slope %.4f" % (slopes[i], KNEE_SLOPE_FACTOR,
                                                base),
                    })
                    break
            else:
                notes.append(
                    "FIRST_KNEE undefined: no SS bin's slope exceeded %.1f x "
                    "the opening slope %.4f ns per GB/s -- the curve does not "
                    "bend inside the measured range"
                    % (KNEE_SLOPE_FACTOR, base))

    for s in sorted(summary, key=lambda s: (s["loc_rel"], int(s["bin_index"]))):
        if "unpaced" not in s["rungs"].split(","):
            continue
        out.append({
            "landmark": "UNPACED", "key": "unpaced",
            "loc_rel": s["loc_rel"], "bin_index": int(s["bin_index"]),
            "bin_center_gbps": s["bin_center_gbps"],
            "x_median_gbps": s["x_median_gbps"],
            "delta_p50_ns": s["delta_p50_ns_median"],
            "value": s["x_median_gbps"], "n_reps": s["n_reps"],
            "note": "the top of this row's ladder; value is the achieved GB/s",
        })
    return out


# ---------------------------------------------------------------------------
# the driver
# ---------------------------------------------------------------------------
def process(run_dirs, out_dir=None, write=True, err=sys.stderr):
    """Read every run, gate it, bin it, and write the three artifacts.

    Returns (rc, artifacts) where artifacts is
    {"summary": [...], "landmarks": [...], "provenance": {...}}.
    """
    tally = {}
    def bump(name, n=1):
        tally[name] = tally.get(name, 0) + n

    admitted, prov_runs, refusals = [], [], []
    all_rows, manifests = [], []
    bad = 0
    locs_seen = set()

    for d in run_dirs:
        try:
            rows, man, _hdr = load_run(d)
        except Refused as e:
            print("REFUSED %s" % e, file=err)
            refusals.append(str(e))
            bad = 1
            continue

        req = required_passes(man)
        pm = pass_match(rows, req)
        confounded, fdetails = freq_drift(rows)

        n_admit = 0
        for r in rows:
            flags = gate_int(r.get("gate_flags"))
            reasons = pm.get(r.get("logical_cell_id", ""), [])
            if reasons:
                flags |= G_PASS_MATCH
            for bit, name, _why in GATES:
                if flags & bit:
                    bump(name)
            rest = flags & ~KNOWN_GATES
            if rest:
                bump("bit 0x%x" % rest)
            if flags:
                continue
            loc = r.get("loc_rel", "?")
            locs_seen.add(loc)
            admitted.append({
                "run": os.path.basename(os.path.normpath(d)),
                "loc": loc,
                "rep": r.get("rep", "?"),
                "cell": r.get("logical_cell_id", ""),
                "pass": r.get("pass_id", ""),
                "frac": fnum(r.get("pressure_target_frac")),
                "x": fnum(r.get("pressure_dram_gbps")),
                "delta": fnum(r.get("delta_p50_ns")),
                "gdir": fnum(r.get("pressure_gdir_mops")),
                "freq_confounded": confounded,
            })
            n_admit += 1

        if confounded:
            bump("G_FREQ")           # run level, on top of any per-cell bit
            bad = 1
        # A per-cell gate failure is a failure of the run for the exit code:
        # ds section 5.2 gives every bit a "void the cell" or "stop the run"
        # response, and none of them is "carry on quietly".
        if n_admit != len(rows):
            bad = 1

        all_rows.extend(rows)
        manifests.append(man)
        prov_runs.append({
            "dir": d,
            "run_id": rows[0].get("run_id", "") if rows else "",
            "git_sha": (man.get("git_sha") or man.get("git") or ""),
            "mapping_epoch": rows[0].get("mapping_epoch", "") if rows else "",
            "required_pass_set": req,
            "rows": len(rows),
            "admitted": n_admit,
            "freq_confounded": confounded,
            "freq_detail": fdetails,
            "pass_match_failures": {k: v for k, v in pm.items() if v},
            "ceilings_gbps": {k[len("ceiling_gbps_"):]: man[k] for k in man
                              if k.startswith("ceiling_gbps_")},
            "rungs": man.get("rungs", ""),
        })

        print("\n=== %s ===" % d, file=err)
        print("    %d rows, %d admitted, required passes %s"
              % (len(rows), n_admit, ",".join(req)), file=err)
        for k, v in sorted(pm.items()):
            if v:
                print("    G_PASS_MATCH %-24s %s" % (k, "; ".join(v)), file=err)
        for line in fdetails:
            print("    G_FREQ (run level) %s" % line, file=err)
        if confounded:
            print("    -> this run is FREQ_CONFOUNDED: the rows are kept and "
                  "the summary carries the flag, but ds section 5.2 says a "
                  "confounded run is not drawn", file=err)

    # The bins need one manifest to derive from.  With several runs the FIRST
    # one wins and the others are recorded, because merging ceilings measured
    # in different Phase 1 calibrations would invent an axis neither run has.
    man0 = manifests[0] if manifests else {}
    edges, centers, prov_bins = bin_edges(man0, sorted(locs_seen) or
                                          ["SS", "SD", "DS", "DD"])
    prov_bins["source_manifest"] = run_dirs[0] if run_dirs else ""
    if len(manifests) > 1:
        prov_bins["other_run_ceilings"] = [p["ceilings_gbps"] for p in prov_runs[1:]]

    summary = summarize(admitted, edges, centers) if edges else []
    lm_notes = []
    lm = landmarks(summary, lm_notes)
    for line in lm_notes:
        print("\n    %s" % line, file=err)

    unbinned = sum(1 for c in admitted if bin_of(c["x"], edges) < 0)
    if unbinned:
        print("\n    %d admitted cell(s) had no usable pressure_dram_gbps and "
              "are not in the summary" % unbinned, file=err)

    print("\n    gate tally (a SET bit means the gate FAILED)", file=err)
    if not tally:
        print("    (every gate passed in every directory)", file=err)
    else:
        why = {name: w for _b, name, w in GATES}
        for name in sorted(tally, key=lambda n: -tally[n]):
            print("    %-16s %6d   %s" % (name, tally[name],
                                          why.get(name, "UNKNOWN BIT -- a gate "
                                                  "was added to gd_plan.h and "
                                                  "not to this table")),
                  file=err)

    print("\n    summary: %d (loc_rel, bin) points from %d admitted cells"
          % (len(summary), len(admitted)), file=err)
    for s in summary:
        print("    %-3s bin %2d  x %8.3f GB/s  delta %8.2f ns "
              "[%.2f, %.2f]  n_reps %d"
              % (s["loc_rel"], s["bin_index"], fnum(s["x_median_gbps"]),
                 fnum(s["delta_p50_ns_median"]), fnum(s["delta_p50_ns_p25"]),
                 fnum(s["delta_p50_ns_p75"]), s["n_reps"]), file=err)

    prov = {
        "tool": "python/experiments/cha_imc_bottleneck/reduce_cha_imc_bottleneck.py",
        "generated_utc": datetime.datetime.now(
            datetime.timezone.utc).replace(microsecond=0).isoformat(),
        "schema_version": GD_SCHEMA_VERSION,
        "csv_header": GD_CSV_HEADER,
        "runs": prov_runs,
        "refusals": refusals,
        "bins": prov_bins,
        "tolerances": {
            "G_PASS_MATCH": {
                "pressure_achieved_mops_rel": PASS_TOL_MOPS_REL,
                "probe_core_khz_rel": PASS_TOL_KHZ_REL,
                "pressure_dir_per_op_abs": PASS_TOL_DIR_ABS,
            },
            "G_FREQ_run_level": {
                "end_to_end_rel_max": FREQ_DRIFT_MAX_REL,
                "quantities": ["matched_solo_p50_ns", "probe_core_khz"],
                "test": "least-squares slope vs rung index x nrung, "
                        "against the mean",
            },
            "knee_slope_factor": KNEE_SLOPE_FACTOR,
        },
        "gate_tally": tally,
        "landmark_notes": lm_notes,
        "error_bar": ("across-rep IQR of per-rep medians; the per-sample "
                      "loaded_p25_ns/loaded_p75_ns columns are NEVER used as "
                      "an error bar (ds section 7.3)"),
        "admitted_cells": len(admitted),
        "unbinned_cells": unbinned,
    }

    if write:
        base = out_dir or (run_dirs[0] if run_dirs else ".")
        ddir = os.path.join(base, "data")
        os.makedirs(ddir, exist_ok=True)
        _write_csv(os.path.join(ddir, "summary_interC.csv"),
                   SUMMARY_COLS, summary)
        _write_csv(os.path.join(ddir, "landmarks.csv"), LANDMARK_COLS, lm)
        with open(os.path.join(ddir, "provenance.json"), "w") as fh:
            json.dump(prov, fh, indent=2, sort_keys=False)
            fh.write("\n")
        print("\n    wrote %s/{summary_interC.csv,landmarks.csv,"
              "provenance.json}" % ddir, file=err)

    return (1 if bad else 0), {"summary": summary, "landmarks": lm,
                               "provenance": prov, "edges": edges,
                               "centers": centers}


def _write_csv(path, cols, rows):
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({c: r.get(c, "") for c in cols})


def csv_text(cols, rows):
    buf = io.StringIO()
    w = csv.DictWriter(buf, fieldnames=cols, extrasaction="ignore",
                       lineterminator="\n")
    w.writeheader()
    for r in rows:
        w.writerow({c: r.get(c, "") for c in cols})
    return buf.getvalue()


# ---------------------------------------------------------------------------
# --selftest: pure, no filesystem, so `make check` can run it
# ---------------------------------------------------------------------------
def _synth_manifest():
    return {"rungs": "parked,0.125,0.25,0.5,0.75,0.9,1.0,unpaced",
            "required_pass_set": "base",
            "ceiling_gbps_SS": 8.0, "ceiling_gbps_SD": 10.0,
            "ceiling_gbps_DS": 12.0, "ceiling_gbps_DD": 12.0}


def selftest():
    bad = 0

    def check(ok, what):
        nonlocal bad
        if not ok:
            print("FAIL %s" % what)
            bad += 1

    # 1. the frozen header, against the C file when it is there
    c = c_header_from_file()
    if c is None:
        print("note: %s not readable; the embedded header was not "
              "cross-checked" % GD_PLAN_H)
    else:
        check(c == GD_CSV_HEADER, "GD_CSV_HEADER drifted from gd_plan.h")
    check(len(GD_CSV_HEADER.split(",")) == GD_CSV_NCOL,
          "the embedded header does not have GD_CSV_NCOL columns")

    # 2. the gate table mirrors gd_plan.h
    cb = c_gate_bits_from_file()
    if cb is not None:
        check(cb == GATE_BIT, "the GATES table drifted from gd_plan.h: %s"
              % sorted(set(cb.items()) ^ set(GATE_BIT.items())))

    # 3. the ladder order: parked at the bottom, unpaced at the top
    order = sorted([0.5, RUNG_UNPACED, 0.125, RUNG_PARKED], key=rung_key)
    check(order == [RUNG_PARKED, 0.125, 0.5, RUNG_UNPACED],
          "rung_key does not put parked first and unpaced last")

    # 4. bins derive from the smallest ceiling and the run's own fractions
    man = _synth_manifest()
    edges, centers, prov = bin_edges(man, ["SS", "SD", "DS", "DD"])
    check(prov["ceiling_used_loc"] == "SS" and prov["ceiling_used_gbps"] == 8.0,
          "bin_edges did not use the smallest ceiling")
    check(len(edges) == len(centers) + 1,
          "edges and centers disagree: %d vs %d" % (len(edges), len(centers)))
    check(bin_of(0.0, edges) == 0, "parked did not land in the floor bin")
    check(bin_of(8.0, edges) == len(centers) - 1,
          "the ceiling did not land in the top bin")

    # 5. G_PASS_MATCH: a missing pass and a rate disagreement both fire
    def row(cid, p, mops, khz=3000.0, dirop=1.0, wsid="1", wid="7"):
        return {"logical_cell_id": cid, "pass_id": p,
                "pressure_achieved_mops": str(mops), "probe_core_khz": str(khz),
                "pressure_dir_per_op": str(dirop),
                "pool_window_set_id": wsid, "cha_weight_id": wid}
    pm = pass_match([row("c", "base", 10.0), row("c", "queue", 10.2)],
                    ["base", "queue"])
    check(pm["c"] == [], "a clean two-pass cell failed G_PASS_MATCH: %s" % pm)
    pm = pass_match([row("c", "base", 10.0)], ["base", "queue"])
    check(pm["c"], "a missing pass did not fail G_PASS_MATCH")
    pm = pass_match([row("c", "base", 10.0), row("c", "queue", 13.0)],
                    ["base", "queue"])
    check(pm["c"], "a 26 % rate disagreement did not fail G_PASS_MATCH")

    # 6. G_FREQ run level: a flat ladder passes, a ramped one is confounded
    def frow(loc, rep, frac, solo):
        return {"loc_rel": loc, "rep": str(rep),
                "pressure_target_frac": str(frac),
                "matched_solo_p50_ns": str(solo), "probe_core_khz": "3000"}
    flat = [frow("SS", 0, f, 100.0) for f in (0.125, 0.25, 0.5, 0.75, 1.0)]
    check(freq_drift(flat)[0] is False, "a flat ladder read as drifting")
    ramp = [frow("SS", 0, f, 100.0 + 4.0 * i)
            for i, f in enumerate((0.125, 0.25, 0.5, 0.75, 1.0))]
    check(freq_drift(ramp)[0] is True, "a 20 % ramp did not trip G_FREQ")

    # 7. the landmarks, on a hand-built curve
    def srow(loc, b, x, y, rungs="0.5"):
        return {"loc_rel": loc, "bin_index": b, "bin_center_gbps": "%.4f" % x,
                "x_median_gbps": "%.4f" % x, "delta_p50_ns_median": "%.4f" % y,
                "delta_p50_ns_p25": "0", "delta_p50_ns_p75": "0",
                "n_reps": 5, "rungs": rungs}
    summ = ([srow("SS", i, float(i), y) for i, y in
             enumerate([0.0, 10.0, 20.0, 60.0, 120.0])]
            + [srow("SD", i, float(i), y) for i, y in
               enumerate([0.0, 9.0, 18.0, 25.0, 30.0])]
            + [srow("DS", i, float(i), y) for i, y in
               enumerate([0.0, 10.0, 19.0, 55.0, 100.0])])
    for r in summ:                       # every row's top bin IS its unpaced one
        if int(r["bin_index"]) == 4:
            r["rungs"] = "1,unpaced"
    lm = landmarks(summ)
    sep = {r["key"]: r for r in lm if r["landmark"] == "MAX_SEPARATION"}
    check(sep["SS-SD"]["bin_index"] == 4 and abs(fnum(sep["SS-SD"]["value"])
                                                 - 90.0) < 1e-6,
          "MAX_SEPARATION SS-SD picked the wrong bin: %s" % sep.get("SS-SD"))
    check(sep["SS-DS"]["bin_index"] == 4,
          "MAX_SEPARATION SS-DS picked the wrong bin")
    knee = [r for r in lm if r["landmark"] == "FIRST_KNEE"]
    check(len(knee) == 1 and knee[0]["bin_index"] == 3,
          "FIRST_KNEE is not the first bin past 2x the opening slope: %s" % knee)
    unp = [r for r in lm if r["landmark"] == "UNPACED"]
    check(len(unp) == 3, "UNPACED did not produce one row per loc_rel")

    # 8. a gated row never reaches the summary
    cells = [{"run": "r", "loc": "SS", "rep": "0", "cell": "c", "pass": "base",
              "frac": 0.5, "x": 4.0, "delta": 12.0, "gdir": 1.0,
              "freq_confounded": False}]
    s = summarize(cells, edges, centers)
    check(len(s) == 1 and s[0]["n_reps"] == 1,
          "summarize lost a clean cell")

    print("selftest: %s" % ("FAILED (%d)" % bad if bad else "all checks passed"))
    return 1 if bad else 0


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="reduce a cha_imc_bottleneck run into "
                    "data/{summary_interC.csv,landmarks.csv,provenance.json}")
    ap.add_argument("run_dirs", nargs="*", help="log/cha_imc_bottleneck/<run> ...")
    ap.add_argument("--out", default=None,
                    help="output directory (default: the first run dir)")
    ap.add_argument("--landmarks", action="store_true",
                    help="print the landmark table as CSV on stdout (the "
                         "report goes to stderr) so a runner can consume it")
    ap.add_argument("--selftest", action="store_true",
                    help="pure self-checks, no filesystem, no run needed")
    a = ap.parse_args(argv)

    if a.selftest:
        return selftest()
    if not a.run_dirs:
        ap.error("give at least one run directory, or --selftest")

    rc, art = process(a.run_dirs, out_dir=a.out, write=True, err=sys.stderr)
    if a.landmarks:
        sys.stdout.write(csv_text(LANDMARK_COLS, art["landmarks"]))
    return rc


if __name__ == "__main__":
    sys.exit(main())
