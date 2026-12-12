#!/usr/bin/env python3
"""Reduce an `rsf_ws_bwlat` run: gates, pass join, lowrate selection, evidence.

Design spec:    doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md sections 4.3, 5.4, 7, 10.3
Execution plan: doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md Task 8
Results owner:  doc/opened_issues/rsf_ws_bwlat/README.md

FOUR OUTPUTS, all under the run's own `analysis/`:

  gates.csv               one row per CSV row, with the two ADMISSION VERDICTS
                          kept apart. `perf_admitted` tolerates a blind or
                          absent counter; `counter_admitted` does not. ds
                          section 5.4 forbids collapsing them into one boolean,
                          because a latency point whose uncore witness drowned
                          in ambient is still a latency point.
  lowrate_selection.{csv,json}
                          the ds section 4.3 selection, its per-candidate
                          verdict, EVERY rejection reason, and the exact ops/s.
                          Sweep A reads the json; a human reads the csv.
  summary.md              the H1-H8/H0 evidence table, computed rather than
                          eyeballed (ds section 10.3).

AND FOUR MORE WHEN THE RUN CARRIES `B-relative` ROWS
(doc/specs/2026-08-29-rsf-ws-bwlat-queue-load-update-ds.zh.md):

  own_ceilings.csv        each queue row's own ceiling, the admitted
                          calibration count behind it and the IQR/median that
                          let it through.
  relative_queue.csv      one row per (queue row, rung), saturated and
                          split cells INCLUDED and flagged.
  relative_queue_summary.md
                          the ceilings, the per-row knee and H4-relative.
  fig_relative_queue.{png,pdf}
                          the two-panel figure: throughput plateau, then tail
                          inflation, both against `target_fraction`.

A BR run does NOT write `lowrate_selection.*`. That file belongs to the
`B-common` arm, and a BR directory that grew one would be consumed by a later
`--phase AC` as though a common ladder had chosen the rate.

AND WHEN THE RUN CARRIES `fixed` ROWS -- schema 6, the 2026-09-11 fixed-rate
rerun (doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md):

  fixed_rate_table.csv    one row per (path, ws): offered, achieved, the
                          achieved/offered spread, n_ok and n_saturated
                          (spec section 5.3).
  gates.csv               gains fixed_admitted / fixed_saturated /
                          ceiling_ref_mops. result.csv leaves them EMPTY:
                          `saturated` needs the SAME run's balanced_unpaced
                          ceiling, which the probe does not have at cell time.
  summary.md              gains E6-E9 and E0 (spec section 6).

AN F0 RUN -- the same-boot ceiling -- writes own_ceilings.csv from its
`balanced_unpaced` cells; `run_rsf_ws_bwlat.py --phase F` reads it for the
admission of the fixed rate. Neither an F nor an F0 run writes
`lowrate_selection.*`.

THE SELECTION IS MECHANICAL AND IT MAY FAIL. If not even the lowest non-zero
target is queue-free, this writes `selected_ops_s: null` with the reason and
exits non-zero. It does NOT fall back to the lowest point: ds section 4.3 is
explicit that renaming the lowest target `lowrate` is forbidden, because the
whole claim of sweep A is that its rate is one where queueing is absent.

`s0_hdm` IS THE ONLY TREATMENT. Every H test below is a DIFFERENCE between it
and the three controls in the same working-set band; a change that all four
paths share is not evidence for the RSF, it is evidence about the machine.
"""

import argparse
import csv
import json
import math
import os
import statistics
import sys

# The prior band, COPIED from doc/closed_issues/hdm_remote_socket_cache_cap.md.
# It is preregistered, not measured here: cite the closed issue for it, never
# this experiment (ds section 1).
PRIOR_BAND_MB = (16, 24)

TREATMENT = "s0_hdm"
CONTROLS = ("s0_s0dram", "s0_s1dram", "s1_hdm")

DISPLAY = {
    "s0_s0dram": "RS->RS DRAM",
    "s0_s1dram": "RS->LS DRAM",
    "s0_hdm":    "RS->HDM",
    "s1_hdm":    "LS->HDM",
}

# Mirrors RSWB_G_* in src/experiments/rsf_ws_bwlat/rswb_plan.h. A SET BIT MEANS
# THE GATE FAILED.
GATES = [
    (0x00001, "G_TOPOLOGY"), (0x00002, "G_PAGE"),   (0x00004, "G_DISJOINT"),
    (0x00008, "G_SHARD"),    (0x00010, "G_COVERAGE"), (0x00020, "G_PREFETCH"),
    (0x00040, "G_FREQ"),     (0x00080, "G_RESET"),  (0x00100, "G_STEADY"),
    (0x00200, "G_RATE"),     (0x00400, "G_SAMPLE"), (0x00800, "G_PMON"),
    (0x01000, "G_PASS_MATCH"), (0x02000, "G_AMBIENT"), (0x04000, "G_RECOVERY"),
    (0x08000, "G_POOL_SPLIT"), (0x10000, "G_QUEUE_RATE"),
]
# The two gates a PERFORMANCE point may carry and still be published.
COUNTER_ONLY = 0x00800 | 0x02000
# ds rev 2 section 5.4. A split pool is a MEASURED RESULT, not contamination:
# `perf_admitted` tolerates it (the raw aggregate rate is real), the uniform
# verdict never does, and the split diagnostic is defined by it.
G_POOL_SPLIT = 0x08000
# The static and execution gates. `split_admitted` fails on these and nothing
# else -- a cell that missed its rate band still distributed its work somehow,
# and that distribution is the datum the diagnostic reads.
SPLIT_FATAL = 0x00001 | 0x00002 | 0x00004 | 0x00008 | 0x00010 | 0x00020 | \
              0x00040 | 0x00080 | 0x04000
# Mirrors rswb_mode_progress_bounded(). Everything except the free-running
# diagnostic: a pacer holds every worker to one token rate, the epoch-lead
# credit holds the fastest to the slowest, and `unpaced` holds nothing.
BOUNDED_MODES = ("lowrate", "queue", "pilot", "balanced_unpaced", "fixed")
# The mode whose bandwidth is PUBLISHED (ds rev 2 section 4.4).
BW_MODE = "balanced_unpaced"
# The mode kept only to show the split.
DIAG_MODE = "unpaced"

# The 2026-09-11 fixed-rate rerun (doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md).
FIXED_MODE = "fixed"
FIXED_SAT_CEIL_FRAC = 0.90      # spec 5.2: raw aggregate vs the same-run ceiling
FIXED_SAT_CV_MAX = 0.10         # spec 5.2: the uniform bin CV a saturated cell may carry
G_RATE_BIT = 0x00200            # the same bit the GATES table names "G_RATE"
F0_PHASE = "F0"                 # manifest `phase` of the same-boot ceiling run
FIXED_BAND = (0.95, 1.05)       # spec E6: achieved / offered

# The 2026-08-29 queue-load patch's own gate and verdict, mirroring
# RSWB_G_QUEUE_RATE and RSWB_QUEUE_LOAD_FATAL in rswb_plan.h.
G_QUEUE_RATE = 0x10000
QUEUE_LOAD_FATAL = (0x00001 | 0x00002 | 0x00004 | 0x00008 | 0x00010 |
                    0x00020 | 0x00040 | 0x00080 | 0x00100 | 0x00400 |
                    0x01000 | 0x04000 | G_QUEUE_RATE)

# THE SCHEMAS THIS REDUCER READS. 6 is the 2026-09-11 fixed-rate rerun
# (`mode = fixed` plus three tail columns); 4 is the queue-load patch
# (`B-relative`); 3 is the rev-2 campaign that produced the runs already on
# disk, and it stays readable so an old run can still be re-reduced. There is
# no result.csv schema 5 (rswb_plan.h says why). A run whose rows carry more
# than one is REFUSED: the patch's section 6 forbids taking one median across
# two schemas, and a CSV holding both is a concatenation nobody meant to make.
SCHEMA_VERSIONS = (3, 4, 6)
SCHEMA_VERSION = 6
LINE_BYTES = 64

# `queue_arm` (patch section 6), frozen.
ARM_COMMON = "common"
ARM_RELATIVE = "relative"
ARM_NA = "na"
# The phase string the per-row ceiling calibration cells carry.
BR_CAL_PHASE = "BRcal"
# Patch section 3.1's two calibration thresholds and section 2's 0.95.
CAL_MIN_N = 3
CAL_IQR_REL_MAX = 0.05
SAT_FRACTION = 0.95
# Patch section 5: the latency knee.
KNEE_P95_REL = 1.10


# ---- the CSV -------------------------------------------------------------

def _num(v):
    """An EMPTY field is None, never 0. ds section 7 forbids writing an
    unmeasured value as a measured zero, so the reducer must not undo that on
    the way back in."""
    if v is None or v == "":
        return None
    try:
        f = float(v)
    except ValueError:
        return None
    return None if math.isnan(f) else f


NUMERIC_PREFIXES = ("ws_", "max_", "target_", "achieved_", "rate_", "measure_",
                    "warm_", "sample_", "s0_", "s1_", "queue_", "core_",
                    "ambient_", "clockticks_", "work_", "idle_", "completed_",
                    "partial_", "cell_", "order_", "batch_", "uncore_", "msr_",
                    "reference_", "ramp_", "l2_", "reset_", "active_",
                    "samples_", "worker_",
                    # ds rev 2 section 7's tail
                    "raw_", "uniform_", "fast_", "slow_", "epoch_", "lead_",
                    "pool_", "sampling", "shard_rotate",
                    # schema 4, the 2026-08-29 queue-load patch. `target_`,
                    # `achieved_`, `sample_` and `s0_` above already cover
                    # target_fraction, achieved_fraction, sample_worker_index
                    # and s0_tor_ipq_per_s.
                    "own_", "load_",
                    # schema 6, the 2026-09-11 fixed-rate rerun
                    "fixed_", "ceiling_")
# NOTE: "uniform_" above already covers `uniform_rate_bin_cv`, the CV G_RATE
# judges (ds rev 2 section 4.4).
# NOTE: `queue_arm` is a STRING and "queue_" is a numeric prefix, so it is
# named here and skipped. Without this it would come back as None and every
# arm test below would silently match nothing.
NON_NUMERIC = ("queue_arm",)


def load(run_dir):
    path = os.path.join(run_dir, "result.csv")
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    for r in rows:
        for k, v in list(r.items()):
            if k in NON_NUMERIC:
                continue
            if k.startswith(NUMERIC_PREFIXES) or k in (
                    "rep", "worker_count", "shard_count", "target_node",
                    "requester_socket", "sample_worker_cpu", "unpaced",
                    "perf_admitted", "counter_admitted",
                    "uniform_perf_admitted", "split_admitted", "pool_split",
                    "sampling", "shard_rotate"):
                r[k] = _num(v)
        r["gate_mask"] = int(r["gate_mask"], 0) if r.get("gate_mask") else 0
        r["counter_blind"] = (int(r["counter_blind"], 0)
                              if r.get("counter_blind") else 0)
    # ONE SCHEMA PER FILE, AND IT MUST BE ONE THIS READER MIRRORS.
    # A MIXTURE IS REFUSED OUTRIGHT (patch section 6): schema 3 rows carry a
    # B-common target and schema 4 rows carry a fraction of their own row's
    # ceiling, so a median taken across the two averages two different x axes
    # and no column downstream would show that it had happened.
    seen = sorted({int(r["schema_version"]) for r in rows})
    if len(seen) > 1:
        raise SystemExit(
            f"REFUSED: {path} mixes schema versions {seen}. Patch section 6 "
            f"forbids taking one median across two schemas -- reduce the "
            f"runs separately.")
    if seen and seen[0] not in SCHEMA_VERSIONS:
        raise SystemExit(f"REFUSED: {path} is schema {seen[0]}, this reducer "
                         f"mirrors {SCHEMA_VERSIONS}. Switch on "
                         f"schema_version rather than assuming.")

    # THE C AND THE PYTHON MUST NOT DRIFT. Both compute the uniform verdict --
    # the probe into a column, this reducer from the gate mask and the mode --
    # and the whole point of rev 2 is that this one verdict decides what the
    # figure shows. A mismatch means one of the two definitions moved, which
    # is exactly the failure that would put wrong points on the panel.
    bad = [r["logical_cell_id"] for r in rows
           if r.get("uniform_perf_admitted") is not None
           and int(r["uniform_perf_admitted"]) != int(uniform_admitted(r))]
    if bad:
        raise SystemExit(
            f"REFUSED: {len(bad)} row(s) disagree with the probe on "
            f"uniform_perf_admitted, first {bad[0]!r}. rswb_uniform_admitted() "
            f"in rswb_plan.c and uniform_admitted() here have drifted.")
    # The same cross-check for the relative arm's verdict. It decides what the
    # relative figure shows, so a drift between rswb_queue_load_admitted() and
    # queue_load_admitted() here would put the wrong points on the panel with
    # nothing in the CSV to show it had happened.
    bad = [r["logical_cell_id"] for r in rows
           if is_relative(r) and r.get("queue_load_admitted") is not None
           and int(r["queue_load_admitted"])
               != int(queue_load_admitted(r["gate_mask"]))]
    if bad:
        raise SystemExit(
            f"REFUSED: {len(bad)} row(s) disagree with the probe on "
            f"queue_load_admitted, first {bad[0]!r}. "
            f"rswb_queue_load_admitted() in rswb_plan.c and "
            f"queue_load_admitted() here have drifted.")
    return rows


def gate_names(mask):
    return "|".join(n for b, n in GATES if mask & b)


def perf_admitted(mask):
    """A blind or absent COUNTER never invalidates a core-local latency or
    bandwidth point (ds section 5.4).

    G_POOL_SPLIT joins the tolerated set in rev 2: a split cell's raw
    aggregate rate and its latency samples ARE measurements -- of an
    opportunistic aggregate. What they are not is a uniform sweep of the
    working set, and that is what uniform_admitted() is for.
    """
    return (mask & ~(COUNTER_ONLY | G_POOL_SPLIT)) == 0


def uniform_admitted(row):
    """THE BANDWIDTH AND LATENCY PANELS' ONLY SOURCE (ds rev 2 section 5.4).

    perf-clean, the pool did not split, and the cell's progress was bounded by
    a pacer or by the epoch-lead credit. The last condition is why this takes
    a ROW and not a mask: in a free-running pool `sum(ops)/t` is a real
    work-conserving rate over a working set that was never uniformly swept, so
    no gate mask can make it a uniform measurement.

    RECOMPUTED here rather than read from the column, and then cross-checked
    against it in load_checked(), so the C and the Python cannot drift apart
    silently.
    """
    if row.get("mode") not in BOUNDED_MODES:
        return False
    return (row["gate_mask"] & ~COUNTER_ONLY) == 0


def split_admitted(mask):
    """May this cell's pool DISTRIBUTION be read? Static/execution gates only."""
    return (mask & SPLIT_FATAL) == 0


def counter_admitted(mask):
    return mask == 0


# ---- the B-relative arm (2026-08-29 queue-load patch) --------------------

def is_relative(row):
    """Is this row on the per-row normalized ladder?

    The reducer switches on `queue_arm` and never on `phase` or on the target
    value: `phase` is free text and two rows of one campaign can share a
    target by arithmetic coincidence, but the arm is what decides whether the
    x axis is an absolute rate or a fraction of this row's own ceiling.
    """
    return (row.get("queue_arm") or ARM_NA) == ARM_RELATIVE


def queue_load_admitted(mask):
    """THE RELATIVE FIGURE'S ONLY SOURCE (patch section 4).

    Mirrors rswb_queue_load_admitted(). It tolerates G_PMON, G_AMBIENT and
    G_POOL_SPLIT for the reasons the patch gives -- a blind counter does not
    cost a core latency point, and a pool split is a measured result the
    figure marks rather than a cell it drops -- and it is fatal on
    G_QUEUE_RATE, which is where a saturated rung would have been thrown away
    under the old G_RATE.
    """
    return (mask & QUEUE_LOAD_FATAL) == 0


def _pctile_sorted(sorted_v, q):
    """L0's percentile, mirroring `rank_of()` in src/platform/plat_stats.c.

    round(q * (n - 1)) on the sorted sample. It is NOT the interpolating
    `statistics.quantiles(method="inclusive")` used by `_iqr` for the frozen
    B-common lowrate selection: this one exists so the ceiling this reducer
    computes is BIT-FOR-BIT the one rswb_ceiling_calibrate() computed in the
    probe. A ceiling that differed between the two would make every
    `target_fraction` in result.csv unverifiable after the fact.
    """
    n = len(sorted_v)
    if n == 0:
        return None
    q = min(max(q, 0.0), 1.0)
    return sorted_v[int(q * (n - 1) + 0.5)]


def ceiling_calibrate(vals, min_n=CAL_MIN_N, iqr_frac_max=CAL_IQR_REL_MAX):
    """Patch section 3.1, mirroring rswb_ceiling_calibrate().

    Returns a dict with n / median / q1 / q3 / iqr / iqr_over_median / ok /
    reason. @vals must already be filtered to the UNIFORM-ADMITTED calibration
    cells -- filtering is the caller's job here exactly as it is in the probe.
    """
    v = sorted(x for x in vals if x is not None and math.isfinite(x) and x > 0)
    out = {"n": len(v), "median": None, "q1": None, "q3": None, "iqr": None,
           "iqr_over_median": None, "ok": 0, "reason": ""}
    if len(v) < min_n:
        out["reason"] = (f"only {len(v)} admitted calibration cells, needs "
                         f"{min_n}")
        return out
    med = _pctile_sorted(v, 0.50)
    q1, q3 = _pctile_sorted(v, 0.25), _pctile_sorted(v, 0.75)
    out.update(median=med, q1=q1, q3=q3, iqr=q3 - q1)
    if not med or med <= 0:
        out["reason"] = "calibration median is not a positive rate"
        return out
    out["iqr_over_median"] = (q3 - q1) / med
    if out["iqr_over_median"] > iqr_frac_max:
        out["reason"] = (f"IQR/median {out['iqr_over_median']:.4f} above "
                         f"{iqr_frac_max}")
        return out
    out["ok"] = 1
    return out


def own_ceilings(rows):
    """{(path_id, ws_mb): calibration dict} from a BR run's `BRcal` cells.

    The calibration cell is a `balanced_unpaced` cell with sampling off, so
    the value it contributes is `uniform_progress_mops` -- the rate at which
    the WHOLE working set was swept -- and only when the cell is
    uniform_perf_admitted. A run reduced here that has no BRcal cells returns
    {}, which the callers read as "this is not a BR run", never as "the
    ceilings were zero".
    """
    acc = {}
    for r in rows:
        if r.get("phase") != BR_CAL_PHASE:
            continue
        key = (r["path_id"], int(r["ws_display_mb"]))
        acc.setdefault(key, []).append(
            r["uniform_progress_mops"] if uniform_admitted(r) else None)
    return {k: ceiling_calibrate(v) for k, v in sorted(acc.items())}


def relative_rows(rows, path=None, ws=None):
    """The `B-relative` ladder cells of the primary pass, admitted.

    `load_saturated` and `pool_split` cells are KEPT: the patch's section 4
    makes the first a datum and the second a marker, and dropping either is
    exactly the old behaviour the patch replaces.
    """
    out = []
    for r in rows:
        if not is_relative(r) or r.get("pass_id") != "primary":
            continue
        if path is not None and r["path_id"] != path:
            continue
        if ws is not None and int(r["ws_display_mb"]) != ws:
            continue
        if not queue_load_admitted(r["gate_mask"]):
            continue
        out.append(r)
    return out


def _rung_key(r):
    """The ladder rung a relative row sits on: its `target_fraction`, or the
    string "U" for the unpaced endpoint. Rounded, because the fraction is a
    float that travelled through the CSV."""
    if r.get("unpaced"):
        return "U"
    tf = r.get("target_fraction")
    return None if tf is None else round(tf, 4)


def relative_curve(rows, path, ws, key):
    """{rung: [values]} for one queue row, across repetitions."""
    acc = {}
    for r in relative_rows(rows, path, ws):
        k, v = _rung_key(r), r.get(key)
        if k is None or v is None:
            continue
        acc.setdefault(k, []).append(v)
    return acc


def _paced_rungs(acc):
    """The numeric rungs of @acc, ascending. The unpaced endpoint is not one:
    it has no `target_fraction` and therefore no place on that axis."""
    return sorted(k for k in acc if k != "U")


# The queue-residency witnesses, and which matched pass carries each. A
# residency is occupancy/inserts -- the probe already divided and wrote the
# ns column -- and `s0_tor_ipq_per_s` is deliberately NOT in this table: it is
# an arrival consequence, not a residency (patch sections 2 and 7).
RESIDENCY = (("s0_ipq_tor_ns", "q_ipq_tor", 0x01),
             ("s0_ipq_rxc_ns", "q_ipq_rxc", 0x01),
             ("s1_rrq_tor_ns", "q_rrq",     0x08))


def relative_witness(rows, path, ws, key, pass_id, blind_bit):
    """{rung: [values]} for a counter-fed witness of one queue row.

    Three filters the latency curve does not need. The witness lives on a
    MATCHED PASS, not on `primary`; a cell whose own counter went blind may
    not be read for that counter (patch section 4: "queue residency is
    explained only where the corresponding counter bit is not blind"); and
    the row must still clear the queue-load verdict.
    """
    acc = {}
    for r in rows:
        if not is_relative(r) or r.get("pass_id") != pass_id:
            continue
        if r["path_id"] != path or int(r["ws_display_mb"]) != ws:
            continue
        if not queue_load_admitted(r["gate_mask"]):
            continue
        if r["counter_blind"] & blind_bit:
            continue
        k, v = _rung_key(r), r.get(key)
        if k is None or v is None:
            continue
        acc.setdefault(k, []).append(v)
    return acc


def knee(acc, rel=KNEE_P95_REL):
    """Patch section 5's knee: the lowest `target_fraction` from which the row
    is inflated over its OWN floor, confirmed by a second point.

    The floor is this row's lowest admitted non-zero rung -- its own, never
    another row's, which is the whole reason the relative arm exists.
    Confirmation is either the NEXT paced rung or the unpaced endpoint: a
    single rung above 1.10x is one noisy repetition group, and calling that a
    knee is how a curve gets a feature the machine does not have.

    Returns (knee_fraction | None, floor | None, rise | None).
    """
    rungs = _paced_rungs(acc)
    if not rungs:
        return (None, None, None)
    floor = _med(acc[rungs[0]])
    if not floor:
        return (None, None, None)
    tops = [_med(acc[k]) for k in acc if _med(acc[k]) is not None]
    rise = (max(tops) / floor) if tops else None
    hot = {k: (_med(acc[k]) or 0) > rel * floor for k in acc}
    for i in range(len(rungs) - 1):
        if hot[rungs[i]] and hot[rungs[i + 1]]:
            return (rungs[i], floor, rise)
    if hot.get("U"):
        for k in rungs:
            if hot[k]:
                return (k, floor, rise)
    return (None, floor, rise)


# ---- pass join (G_PASS_MATCH) --------------------------------------------

def join_passes(rows, rel=0.05):
    """Group by logical_cell_id and check each replay against its `primary`.

    Returns {cell_id: {"primary": row, "passes": {...}, "mismatch": [...]}}.
    A cell whose primary pass is missing is reported rather than silently
    joined to whatever pass happened to sort first.
    """
    cells = {}
    for r in rows:
        cells.setdefault(r["logical_cell_id"], {})[r["pass_id"]] = r
    out = {}
    for cid, byp in cells.items():
        prim = byp.get("primary")
        mism = []
        if prim is None:
            out[cid] = {"primary": None, "passes": byp,
                        "mismatch": ["no primary pass"]}
            continue
        for pid, r in byp.items():
            if pid == "primary":
                continue
            for key in ("achieved_mops", "measure_epochs"):
                a, b = prim.get(key), r.get(key)
                if a is None or b is None:
                    mism.append(f"{pid}:{key} missing")
                elif a > 0 and abs(a - b) / a > rel:
                    mism.append(f"{pid}:{key} {b:.4g} vs {a:.4g}")
        out[cid] = {"primary": prim, "passes": byp, "mismatch": mism}
    return out


# ---- ds section 4.3: the lowrate selection --------------------------------

def _iqr(vals):
    v = sorted(x for x in vals if x is not None)
    if len(v) < 2:
        return (None, None)
    q1 = statistics.quantiles(v, n=4, method="inclusive")[0]
    q3 = statistics.quantiles(v, n=4, method="inclusive")[2]
    return (q1, q3)


def _med(vals):
    v = [x for x in vals if x is not None]
    return statistics.median(v) if v else None


def select_lowrate(rows, anchors=(12, 20, 28)):
    """ds section 4.3, verbatim and mechanical.

    Judged ONLY on the three `s0_hdm` anchors. For each anchor the LOWEST
    admitted non-zero target is that working set's own latency FLOOR. A
    candidate absolute target is `queue_free` when, at ALL THREE anchors:

      1. sample_p50_ns <= 1.05 * floor_p50_ns
      2. sample_p95_ns <= 1.10 * floor_p95_ns
      3. every IPQ/RRQ residency that passed its denominator/ambient gate is
         <= 1.10 * the floor's, or its absolute change lies inside the
         cross-rep IQR
      4. the reject/retry rate has not left the floor's cross-rep IQR
      5. G_RATE, G_STEADY and G_PASS_MATCH all pass

    selected = the HIGHEST queue-free common target. Returns
    (selected_ops_s | None, [per-candidate verdict rows], reason).
    """
    paced = [r for r in rows
             if r["path_id"] == TREATMENT and not r["unpaced"]
             and r["mode"] == "queue" and r["target_ops_s"] is not None
             # B-COMMON ONLY. A relative row's target is a fraction of ITS OWN
             # row's ceiling, so grouping the six rows by target value -- which
             # is what the rule below does -- would compare rungs that are not
             # the same offered load at all.
             and not is_relative(r)]

    # Group by (anchor ws, target). The target is one ABSOLUTE ladder shared by
    # all six rows, so rounding it to a key is safe -- but round rather than
    # compare floats.
    def tkey(r):
        return round(r["target_ops_s"], 3)

    targets = sorted({tkey(r) for r in paced})
    have = {int(r["ws_display_mb"]) for r in paced}
    anchors = tuple(a for a in anchors if a in have)
    if not anchors or not targets:
        return None, [], "no paced s0_hdm queue cells to judge"

    def cells(ws, t):
        return [r for r in paced
                if int(r["ws_display_mb"]) == ws and tkey(r) == t]

    # The floor is the LOWEST target at each anchor.
    floor_t = targets[0]
    floors = {}
    for ws in anchors:
        c = cells(ws, floor_t)
        if not c:
            return None, [], f"anchor {ws} MB has no cell at the lowest target"
        floors[ws] = {
            "p50": _med([r["sample_p50_ns"] for r in c]),
            "p95": _med([r["sample_p95_ns"] for r in c]),
            "ipq_ns": _med([r["s0_ipq_tor_ns"] for r in c]),
            "rrq_ns": _med([r["s1_rrq_tor_ns"] for r in c]),
            "rej": _med([r["queue_reject_any"] for r in c]),
            "rej_iqr": _iqr([r["queue_reject_any"] for r in c]),
            "ipq_iqr": _iqr([r["s0_ipq_tor_ns"] for r in c]),
            "rrq_iqr": _iqr([r["s1_rrq_tor_ns"] for r in c]),
        }

    verdicts = []
    for t in targets:
        ok, why = True, []
        for ws in anchors:
            c = cells(ws, t)
            if not c:
                ok = False; why.append(f"{ws}MB: no cell"); continue
            f = floors[ws]

            # 5. the three gates first -- an inadmissible cell cannot be
            #    evidence that a rate is queue-free.
            bad = [r for r in c
                   if r["gate_mask"] & (0x00200 | 0x00100 | 0x01000)]
            if bad:
                ok = False
                why.append(f"{ws}MB: {len(bad)}/{len(c)} cells fail "
                           f"G_RATE/G_STEADY/G_PASS_MATCH")

            # 1 and 2: the latency floor.
            p50, p95 = _med([r["sample_p50_ns"] for r in c]), \
                       _med([r["sample_p95_ns"] for r in c])
            if f["p50"] and p50 and p50 > 1.05 * f["p50"]:
                ok = False
                why.append(f"{ws}MB: p50 {p50:.1f} > 1.05*{f['p50']:.1f}")
            if f["p95"] and p95 and p95 > 1.10 * f["p95"]:
                ok = False
                why.append(f"{ws}MB: p95 {p95:.1f} > 1.10*{f['p95']:.1f}")

            # 3: residency, only where the counter is not blind.
            for key, fk, ik in (("s0_ipq_tor_ns", "ipq_ns", "ipq_iqr"),
                                ("s1_rrq_tor_ns", "rrq_ns", "rrq_iqr")):
                live = [r for r in c
                        if r[key] is not None and not (r["counter_blind"])]
                if not live or f[fk] is None:
                    continue    # counter_blind: not judged, not failed
                v = _med([r[key] for r in live])
                lo, hi = f[ik]
                inside = (lo is not None and hi is not None
                          and lo <= v <= hi)
                if v > 1.10 * f[fk] and not inside:
                    ok = False
                    why.append(f"{ws}MB: {key} {v:.1f} > 1.10*{f[fk]:.1f}")

            # 4: reject/retry must not leave the floor's cross-rep IQR.
            rej = _med([r["queue_reject_any"] for r in c])
            lo, hi = f["rej_iqr"]
            if rej is not None and lo is not None and hi is not None:
                if rej > hi:
                    ok = False
                    why.append(f"{ws}MB: rejects {rej:.3g} above the floor IQR "
                               f"[{lo:.3g},{hi:.3g}]")

        verdicts.append({"target_ops_s": t, "queue_free": int(ok),
                         "reason": "; ".join(why) or "ok"})

    free = [v["target_ops_s"] for v in verdicts if v["queue_free"]]
    if not free:
        return (None, verdicts,
                "not even the lowest non-zero target is queue-free -- refine "
                "the B ladder downward and re-run B. ds 4.3 forbids renaming "
                "the lowest target `lowrate`.")
    return max(free), verdicts, "ok"


# ---- the H1-H8/H0 evidence table -----------------------------------------

def _band(ws):
    return PRIOR_BAND_MB[0] <= ws <= PRIOR_BAND_MB[1]


def _curve(rows, path, mode, key, admit=uniform_admitted):
    """{ws_mb: median over reps} for the ADMITTED cells of one path/mode.

    The default verdict is the UNIFORM one (ds rev 2 section 5.4): a main-line
    curve may only be built from cells whose progress was bounded and whose
    pool did not split. Pass `admit=lambda r: perf_admitted(r["gate_mask"])`
    for a diagnostic curve that deliberately wants the split cells too.
    """
    out = {}
    for r in rows:
        if r["path_id"] != path or r["mode"] != mode:
            continue
        # THE BR CEILING CALIBRATION IS NOT A SWEEP-C POINT. Its cells are
        # `balanced_unpaced` too, and they sit at exactly 12 / 20 / 28 MB --
        # one below the prior band and two above it -- so without this line a
        # BR run would answer H2 from six calibration cells and report a
        # bandwidth "drop across the band" that no A/C ladder measured.
        if r.get("phase") == BR_CAL_PHASE:
            continue
        if not admit(r):
            continue
        if r.get(key) is None:
            continue
        out.setdefault(int(r["ws_display_mb"]), []).append(r[key])
    return {k: statistics.median(v) for k, v in sorted(out.items())}


def split_curve(rows, path, key):
    """{ws_mb: median} over the SPLIT-admitted `unpaced` diagnostic cells.

    This is the other half of ds rev 2's answer to the three gaps: the cells
    the uniform curve must not use are still published -- as a distribution,
    under their own verdict and their own column names.
    """
    out = {}
    for r in rows:
        if r["path_id"] != path or r["mode"] != DIAG_MODE:
            continue
        if r.get("phase") == BR_CAL_PHASE:
            continue
        if not split_admitted(r["gate_mask"]):
            continue
        if r.get(key) is None:
            continue
        out.setdefault(int(r["ws_display_mb"]), []).append(r[key])
    return {k: statistics.median(v) for k, v in sorted(out.items())}


def _rise(curve):
    """Relative rise across the prior band: (max inside) / (median below).

    None when either side is missing -- a hypothesis with no data is UNTESTED,
    which is a different verdict from refuted.
    """
    below = [v for k, v in curve.items() if k < PRIOR_BAND_MB[0]]
    inband = [v for k, v in curve.items() if _band(k)]
    above = [v for k, v in curve.items() if k > PRIOR_BAND_MB[1]]
    if not below or not (inband or above):
        return None
    base = statistics.median(below)
    top = max(inband + above)
    return (top / base) if base else None


# The three s0_hdm anchors and the three 28 MB controls, in RSWB_QROW order.
QROWS = ((TREATMENT, 12), (TREATMENT, 20), (TREATMENT, 28),
         ("s0_s0dram", 28), ("s0_s1dram", 28), ("s1_hdm", 28))


def h4_relative(rows):
    """Patch section 5's H4-relative. Returns (verdict, evidence).

    Three things must line up, and the third is the one that keeps the wording
    honest:

      1. `s0_hdm@28MB` has a p95 knee, and it is EARLIER (a lower
         `target_fraction`) or STEEPER (a larger rise over its own floor) than
         `s0_hdm@12MB`'s;
      2. `20 MB` sits between the two;
      3. at least one NON-BLIND queue-residency witness on 28 MB shows the
         same knee, and the three 28 MB controls do not.

    p50 is computed and reported beside p95, but a flat p50 alone never
    refutes: the patch says so explicitly, because the tail is where a queue
    shows up first and the median can stay flat through it.
    """
    lat = {}
    for path, ws in QROWS:
        acc = relative_curve(rows, path, ws, "sample_p95_ns")
        p50 = relative_curve(rows, path, ws, "sample_p50_ns")
        k, floor, rise = knee(acc)
        lat[(path, ws)] = {
            "knee": k, "floor": floor, "rise": rise,
            "rungs": len(_paced_rungs(acc)),
            "p50_rise": knee(p50)[2],
        }

    t12, t20, t28 = (lat[(TREATMENT, w)] for w in (12, 20, 28))
    if not t12["rungs"] or not t28["rungs"]:
        return ("UNTESTED",
                "no queue-load-admitted relative cells on s0_hdm@12MB and "
                "@28MB -- H4-relative compares those two specifically")

    # The witness. Reported per row so a blind counter reads as "not asked",
    # never as "no queueing" (patch section 4).
    wit28, witctl = [], []
    for key, pid, bit in RESIDENCY:
        acc = relative_witness(rows, TREATMENT, 28, key, pid, bit)
        k, floor, rise = knee(acc)
        if _paced_rungs(acc):
            wit28.append((key, k, rise))
        for path, ws in QROWS[3:]:
            ac = relative_witness(rows, path, ws, key, pid, bit)
            kk, _, rr = knee(ac)
            if _paced_rungs(ac):
                witctl.append((path, key, kk, rr))
    live = [w for w in wit28 if w[1] is not None]

    def _f(x, fmt="%.2f"):
        return (fmt % x) if x is not None else "n/a"

    ev = ("p95 knee/rise: 12MB=%s/%s, 20MB=%s/%s, 28MB=%s/%s; "
          "p50 rise 12/20/28 = %s/%s/%s; "
          "residency witnesses on 28MB: %s; controls with the same "
          "residency knee: %d"
          % (_f(t12["knee"]), _f(t12["rise"]),
             _f(t20["knee"]), _f(t20["rise"]),
             _f(t28["knee"]), _f(t28["rise"]),
             _f(t12["p50_rise"]), _f(t20["p50_rise"]), _f(t28["p50_rise"]),
             (", ".join(f"{k}@{_f(kf)}" for k, kf, _ in wit28) or "none "
              "non-blind"),
             sum(1 for c in witctl if c[2] is not None)))

    if t28["knee"] is None:
        return ("NOT SUPPORTED", ev + " -- 28 MB has no confirmed p95 knee")
    if not wit28:
        return ("UNTESTED", ev + " -- every queue-residency counter on 28 MB "
                                 "was blind, so the queue half of H4-relative "
                                 "could not be asked")
    # THE CONTROLS ARE HALF THE HYPOTHESIS. A run in which no 28 MB control
    # was measured cannot say the shape is treatment-only, and "no control
    # showed the same knee" is trivially true when no control was asked. That
    # is UNTESTED, never SUPPORTED.
    nctl = sum(1 for q in QROWS[3:] if lat[q]["rungs"])
    if not nctl:
        return ("UNTESTED", ev + " -- no admitted cells on any 28 MB control, "
                                 "so a treatment-only shape cannot be claimed")

    earlier = (t12["knee"] is None) or (t28["knee"] < t12["knee"])
    steeper = (t28["rise"] or 0) > (t12["rise"] or 0)
    ctl_knees = [c for c in witctl if c[2] is not None]
    ctl_lat = [lat[q]["knee"] for q in QROWS[3:] if lat[q]["knee"] is not None]
    between = (t20["knee"] is None or t28["knee"] is None
               or t12["knee"] is None
               or t28["knee"] <= t20["knee"] <= t12["knee"])
    ok = ((earlier or steeper) and bool(live) and between
          and not ctl_knees and not ctl_lat)
    return ("SUPPORTED" if ok else "NOT SUPPORTED",
            ev + "; %d/3 controls measured, %d with a p95 knee"
                 % (nctl, len(ctl_lat)))


def evidence(rows, joined):
    """Compute each preregistered hypothesis's verdict. Never eyeballed."""
    H = []

    def add(tag, text, verdict, ev):
        H.append({"h": tag, "expected": text, "verdict": verdict, "evidence": ev})

    lat_t = _curve(rows, TREATMENT, "lowrate", "sample_p50_ns")
    lat_c = {p: _curve(rows, p, "lowrate", "sample_p50_ns") for p in CONTROLS}
    rt, rc = _rise(lat_t), {p: _rise(c) for p, c in lat_c.items()}
    if rt is None:
        add("H1", "only s0_hdm rises near the prior band in A/read",
            "UNTESTED", "no admitted lowrate cells below and inside the band")
    else:
        others = [v for v in rc.values() if v is not None]
        ok = others and rt > 1.10 and all(rt > 1.5 * v for v in others)
        add("H1", "only s0_hdm rises near the prior band in A/read",
            "SUPPORTED" if ok else "NOT SUPPORTED",
            f"rise {TREATMENT}={rt:.2f}x, " +
            ", ".join(f"{p}={('%.2f' % v) if v else 'n/a'}x"
                      for p, v in rc.items()))

    # ds rev 2 section 4.4: the PUBLISHED bandwidth is the uniform progress of
    # a CREDIT-BOUNDED window. There is deliberately NO fallback to the
    # free-running `unpaced` diagnostic -- a run without `balanced_unpaced`
    # cells cannot answer H2, and UNTESTED is the honest verdict. Falling back
    # would answer the published question from the mode the revision exists to
    # demote, which is the same mistake as filling the figure's gaps from the
    # rejected rows.
    bw_t = _curve(rows, TREATMENT, BW_MODE, "uniform_progress_line_gbps")
    bw_c = {p: _curve(rows, p, BW_MODE, "uniform_progress_line_gbps")
            for p in CONTROLS}

    def _drop(curve):
        below = [v for k, v in curve.items() if k < PRIOR_BAND_MB[0]]
        after = [v for k, v in curve.items() if k >= PRIOR_BAND_MB[0]]
        if not below or not after:
            return None
        base = statistics.median(below)
        return (min(after) / base) if base else None

    dt, dc = _drop(bw_t), {p: _drop(c) for p, c in bw_c.items()}
    if dt is None:
        add("H2", "s0_hdm's unpaced bandwidth falls or stalls in the same band",
            "UNTESTED", "no admitted unpaced cells on both sides of the band")
    else:
        others = [v for v in dc.values() if v is not None]
        ok = others and dt < 0.90 and all(dt < v - 0.05 for v in others)
        add("H2", "s0_hdm's unpaced bandwidth falls or stalls in the same band",
            "SUPPORTED" if ok else "NOT SUPPORTED",
            f"min/below {TREATMENT}={dt:.2f}, " +
            ", ".join(f"{p}={('%.2f' % v) if v else 'n/a'}"
                      for p, v in dc.items()))

    def _perop(path, num):
        out = {}
        for r in rows:
            if r["path_id"] != path or r["mode"] != "lowrate":
                continue
            if r.get("phase") == BR_CAL_PHASE:
                continue
            if not perf_admitted(r["gate_mask"]) or r["counter_blind"]:
                continue
            if r.get(num) is None or not r.get("completed_ops"):
                continue
            out.setdefault(int(r["ws_display_mb"]), []).append(
                r[num] / r["completed_ops"])
        return {k: statistics.median(v) for k, v in sorted(out.items())}

    ipq = _rise(_perop(TREATMENT, "s0_tor_ipq"))
    snp = _rise(_perop(TREATMENT, "s1_snoops_sent"))
    sfe = _rise(_perop(TREATMENT, "s0_sf_evict"))
    if ipq is None or snp is None:
        add("H3", "IPQ/op and S1 snoops/op rise together; local SF_EVICTION "
                  "shows no same-shaped crossing", "UNTESTED",
            "the back-invalidation witness was blind or absent")
    else:
        ok = ipq > 1.2 and snp > 1.2 and (sfe is None or sfe < 1.2)
        add("H3", "IPQ/op and S1 snoops/op rise together; local SF_EVICTION "
                  "shows no same-shaped crossing",
            "SUPPORTED" if ok else "NOT SUPPORTED",
            f"IPQ/op {ipq:.2f}x, S1 snoops/op {snp:.2f}x, "
            f"SF_EVICTION/op {('%.2f' % sfe) if sfe else 'n/a'}x")

    # H4 HAS TWO FORMS AND THE RUN DECIDES WHICH. A `B-relative` run replaces
    # the parent spec's H4 with H4-relative (patch section 5); a B-common run
    # has no per-row ceiling to normalize against and keeps the old test,
    # which on the common ladder answers NOT DECIDABLE by construction.
    rel_run = any(is_relative(r) for r in rows)
    qcells = [] if rel_run else [
        r for r in rows if r["mode"] == "queue"
        and r["path_id"] == TREATMENT and perf_admitted(r["gate_mask"])]
    if rel_run:
        v, ev = h4_relative(rows)
        add("H4", "at each row's OWN ceiling, 28 MB's p95 and a non-blind "
                  "queue-residency witness inflate earlier or steeper than "
                  "12 MB; 20 MB between; the three 28 MB controls do not",
            v, ev)
    elif not qcells:
        add("H4", "28 MB inflates earlier and steeper than 12 MB; 20 MB between",
            "UNTESTED", "no admitted sweep-B cells")
    else:
        # HOW FAR WAS EACH ANCHOR ACTUALLY LOADED? ds section 4.2 puts all six
        # queue rows on ONE ABSOLUTE ops/s ladder derived from the MINIMUM
        # ceiling, which is what makes the rows comparable -- and which also
        # means a row with a high ceiling is barely loaded at all. Measured
        # 2026-08-29: the ladder drives s0_hdm@28MB to 87% of its own ceiling,
        # @20MB to 70%, and @12MB to 2.2%. "12 MB does not inflate" is then
        # true BY CONSTRUCTION, not by physics, and reporting that as evidence
        # against H4 would be reporting the ladder's design as a result.
        drive, knees, rises = {}, {}, {}
        for ws in (12, 20, 28):
            at = [r for r in qcells if int(r["ws_display_mb"]) == ws]
            cap = _med([r["achieved_line_gbps"] for r in at if r["unpaced"]])
            pts = sorted((r["achieved_line_gbps"], r["sample_p50_ns"])
                         for r in at if not r["unpaced"]
                         and r["achieved_line_gbps"] and r["sample_p50_ns"])
            if not pts or not cap:
                continue
            drive[ws] = pts[-1][0] / cap
            base = pts[0][1]
            rises[ws] = max(y for _, y in pts) / base if base else None
            knees[ws] = next((x for x, y in pts if y > 1.25 * base), None)

        # Only anchors driven to a real fraction of their OWN ceiling can
        # answer the question at all -- and H4 compares 28 MB against 12 MB
        # SPECIFICALLY, so it is those two that must both be loaded. Counting
        # any two loaded anchors would let a loaded 20 MB stand in for the
        # 12 MB the hypothesis is actually about.
        loaded = {ws for ws, f in drive.items() if f >= 0.50}
        decidable = (12 in loaded and 28 in loaded)
        ev = ("driven to " +
              ", ".join(f"{ws} MB={100 * drive[ws]:.0f}% of own ceiling "
                        f"(rise {rises[ws]:.2f}x"
                        + (f", knee {knees[ws]:.1f} GB/s)" if knees.get(ws)
                           else ", no 1.25x knee)")
                        for ws in sorted(drive)))
        if not decidable:
            add("H4", "28 MB inflates earlier and steeper than 12 MB; "
                      "20 MB between",
                "NOT DECIDABLE",
                ev + " -- the common absolute ladder never loads the low "
                     "anchors, so this comparison is answered by the ladder's "
                     "construction rather than by the machine")
        else:
            ok = (12 in rises and rises.get(28, 0) > rises[12]
                  and (knees.get(28) is not None)
                  and (knees.get(12) is None or knees[28] < knees[12]))
            add("H4", "28 MB inflates earlier and steeper than 12 MB; "
                      "20 MB between",
                "SUPPORTED" if ok else "NOT SUPPORTED", ev)

    for tag, path, text in (("H5", "s0_s1dram", "s0_s1dram has no knee in the "
                                                "same band"),
                            ("H6", "s1_hdm", "s1_hdm has no knee in the same "
                                             "band")):
        v = rc.get(path)
        if v is None:
            add(tag, text, "UNTESTED", "no admitted cells")
        else:
            add(tag, text, "SUPPORTED" if v < 1.10 else "NOT SUPPORTED",
                f"rise {v:.2f}x across the band")

    wrows = [r for r in rows if r["op"] == "write"]
    add("H7", "write's penalty is not smaller than read's, with WBQ activity",
        "UNTESTED" if not wrows else "SEE summary",
        f"{len(wrows)} write rows in this run")

    seq = [r for r in rows if r["pattern"] == "sequential"]
    add("H8", "the sequential control is sharper or slightly shifted",
        "UNTESTED" if not seq else "SEE summary",
        f"{len(seq)} sequential rows in this run")

    h1 = next(x for x in H if x["h"] == "H1")
    h2 = next(x for x in H if x["h"] == "H2")
    add("H0", "no treatment-only crossing, or counters and performance are "
              "not co-located",
        "SUPPORTED" if (h1["verdict"] == "NOT SUPPORTED"
                        and h2["verdict"] == "NOT SUPPORTED") else "n/a",
        "H0 holds exactly when H1 and H2 both fail")
    return H


# ---- the fixed-rate rerun (spec 2026-09-11 fixed-rate-ws-rerun) ----------

def _group(rows, mode, key):
    """{(path_id, ws_mb): [values]} over the primary cells of one mode.

    A cell that is not uniform-admitted contributes None -- a slot, not a
    value -- so ceiling_calibrate() counts only what it may use, exactly as
    own_ceilings() does for a BR run.
    """
    acc = {}
    for r in rows:
        if r["mode"] != mode or r.get("pass_id") != "primary":
            continue
        if r.get("phase") == BR_CAL_PHASE:
            continue
        acc.setdefault((r["path_id"], int(r["ws_display_mb"])), []).append(
            r.get(key) if uniform_admitted(r) else None)
    return acc


def bw_ceilings(rows):
    """{(path, ws): calibration dict} from this run's `balanced_unpaced` cells.

    The same statistic as a BR row's own ceiling -- the median uniform
    progress rate, refused when IQR/median > 0.05 -- taken over sweep-C cells.
    An F0 run writes it to own_ceilings.csv; an F run uses it as the SAME-BOOT
    ceiling that decides `saturated`.
    """
    return {k: ceiling_calibrate(v) for k, v in
            sorted(_group(rows, BW_MODE, "uniform_progress_mops").items())}


def fixed_classify(rows):
    """Fill fixed_admitted / fixed_saturated / ceiling_ref_mops on the
    `fixed` rows, spec 2026-09-11 section 5.2:

      every fatal gate passes                    -> admitted, not saturated
      G_RATE is the ONLY fatal gate, the raw aggregate is >= 0.90 x the same
      run's balanced_unpaced ceiling at the same (path, ws), and the bin CV
      is <= 0.10                                  -> admitted AND saturated
      otherwise                                   -> rejected (G_RATE stands)

    The ceiling is EMPTY when that (path, ws)'s balanced cells do not hold
    still (IQR/median > 0.05; spec blind spot 13, 16 MB being the known
    case). Then `saturated` cannot be decided and G_RATE's verdict stands.
    Mutates and returns @rows.
    """
    ceil = {k: (c["median"] if c["ok"] else None)
            for k, c in bw_ceilings(rows).items()}
    for r in rows:
        if r["mode"] != FIXED_MODE:
            continue
        c = ceil.get((r["path_id"], int(r["ws_display_mb"])))
        r["ceiling_ref_mops"] = c
        if uniform_admitted(r):
            r["fixed_admitted"], r["fixed_saturated"] = 1, 0
            continue
        only_rate = (r["gate_mask"] & ~COUNTER_ONLY) == G_RATE_BIT
        cv = r.get("uniform_rate_bin_cv")
        if cv is None:
            cv = r.get("rate_bin_cv")        # the C gate's own fallback
        raw = r.get("raw_aggregate_mops")
        sat = (only_rate and c is not None and raw is not None
               and raw >= FIXED_SAT_CEIL_FRAC * c
               and cv is not None and cv <= FIXED_SAT_CV_MAX)
        r["fixed_admitted"], r["fixed_saturated"] = (1, 1) if sat else (0, 0)
    return rows


def fixed_curve(rows, path, key):
    """({ws_mb: median over fixed_admitted cells}, [saturated rungs]).

    A rung is saturated when MOST of its `fixed` cells are; the figure draws
    it with a hollow marker instead of dropping it.
    """
    curve = _curve(rows, path, FIXED_MODE, key,
                   admit=lambda r: r.get("fixed_admitted") == 1)
    by = {}
    for r in rows:
        if (r["path_id"] == path and r["mode"] == FIXED_MODE
                and r.get("pass_id") == "primary"):
            by.setdefault(int(r["ws_display_mb"]), []).append(
                r.get("fixed_saturated") == 1)
    return curve, sorted(ws for ws, v in by.items() if sum(v) > len(v) / 2.0)


def _delivery(r):
    """Delivered over offered: uniform-progress line GB/s against the target
    in the same 64 B line-equivalent unit (spec E6). None when either side
    is missing."""
    t, u = r.get("target_ops_s"), r.get("uniform_progress_line_gbps")
    if not t or u is None:
        return None
    return u / (t * LINE_BYTES / 1e9)


def _knee_ws(curve, up=True, rel=0.10):
    """The first working set whose value leaves the below-band median by more
    than @rel -- upward for a latency, downward for a bandwidth -- confirmed
    by the next rung. None when no such pair exists."""
    below = [v for k, v in curve.items() if k < PRIOR_BAND_MB[0]]
    if not below:
        return None
    base = statistics.median(below)
    ks = sorted(curve)
    hot = {k: (curve[k] > (1 + rel) * base) if up
           else (curve[k] < (1 - rel) * base) for k in ks}
    for a, b in zip(ks, ks[1:]):
        if hot[a] and hot[b]:
            return a
    return None


def fixed_evidence(rows):
    """E6-E9 and E0 of spec 2026-09-11 section 6, computed, never eyeballed.

    Every F run gets all five rows. E6 and E7 are the R_A (main-figure)
    reading and E8 is the R_B reading; each is computed on whatever run it is
    given, and the results document quotes the one that matches the run.
    """
    H = []

    def add(tag, text, verdict, ev):
        H.append({"h": tag, "expected": text, "verdict": verdict,
                  "evidence": ev})

    fx = [r for r in rows
          if r["mode"] == FIXED_MODE and r.get("pass_id") == "primary"]
    if not fx:
        return H

    def _f(x, fmt="%.2f"):
        return (fmt % x) if x is not None else "n/a"

    # E6: the offered load was delivered everywhere.
    per = {}
    for r in fx:
        d = _delivery(r)
        if d is not None:
            per.setdefault((r["path_id"], int(r["ws_display_mb"])), []).append(d)
    nsat = sum(1 for r in fx if r.get("fixed_saturated") == 1)
    ntot = sum(len(v) for v in per.values())
    inb = sum(1 for v in per.values() for d in v
              if FIXED_BAND[0] <= d <= FIXED_BAND[1])
    med = {k: statistics.median(v) for k, v in per.items()}
    off = sorted(k for k, m in med.items()
                 if not FIXED_BAND[0] <= m <= FIXED_BAND[1])
    text6 = ("every path delivers the offered load at every working set "
             "(median achieved/offered in [0.95, 1.05]) and no rung is "
             "saturated -- the R_A reading")
    if not med:
        add("E6", text6, "UNTESTED",
            "no fixed cell carried both a target and a uniform-progress rate")
    else:
        add("E6", text6, "SUPPORTED" if (not off and nsat == 0)
            else "NOT SUPPORTED",
            f"{inb}/{ntot} cells in band; (path, ws) medians outside the "
            f"band: {off[:6] or 'none'}; {nsat} saturated cells")

    # E7: at the fixed offered load only the treatment's latency rises.
    rise = {p: _rise(fixed_curve(rows, p, "sample_p50_ns")[0])
            for p in (TREATMENT,) + CONTROLS}
    rt = rise[TREATMENT]
    rc = {p: rise[p] for p in CONTROLS}
    others = [v for v in rc.values() if v is not None]
    ctl_txt = ", ".join(f"{p}={_f(v)}x" for p, v in rc.items())
    text7 = ("only RS->HDM's sampled p50 leaves its rail across the prior "
             "band at the fixed offered load; every control stays below "
             "1.10x")
    if rt is None or not others:
        add("E7", text7, "UNTESTED",
            f"rise {TREATMENT}={_f(rt)}x, {ctl_txt} -- a side has no "
            f"fixed_admitted cells below and inside the band")
    else:
        add("E7", text7, "SUPPORTED" if (rt > 1.10 and
                                         all(v < 1.10 for v in others))
            else "NOT SUPPORTED", f"rise {TREATMENT}={rt:.2f}x, {ctl_txt}")

    # E8: at R_B the treatment saturates past the band, the controls do not.
    sat = {p: fixed_curve(rows, p, "sample_p50_ns")[1]
           for p in (TREATMENT,) + CONTROLS}
    ts = sat[TREATMENT]
    ctl_sat = {p: sat[p] for p in CONTROLS if sat[p]}
    ok8 = (bool(ts) and min(ts) >= PRIOR_BAND_MB[0] and not ctl_sat
           and len(others) == len(CONTROLS)
           and all(v < 1.10 for v in others))
    add("E8", "RS->HDM saturates (fixed_saturated) only at or past the prior "
              "band while every control delivers the offered load with a "
              "p50 rise below 1.10x -- the R_B reading",
        "SUPPORTED" if ok8 else "NOT SUPPORTED",
        f"{TREATMENT} saturated rungs {ts or 'none'}; controls with "
        f"saturated rungs {ctl_sat or 'none'}; control p50 rises {ctl_txt}")

    # E9: the back-invalidation witness rises with the latency.
    def _bi(path):
        out = {}
        for r in fx:
            if r["path_id"] != path or r.get("fixed_admitted") != 1:
                continue
            if r["counter_blind"] or r.get("s0_tor_ipq") is None:
                continue
            if not r.get("completed_ops"):
                continue
            out.setdefault(int(r["ws_display_mb"]), []).append(
                r["s0_tor_ipq"] / r["completed_ops"])
        return {k: statistics.median(v) for k, v in sorted(out.items())}

    bt = _rise(_bi(TREATMENT))
    bc = {p: _rise(_bi(p)) for p in CONTROLS}
    bo = [v for v in bc.values() if v is not None]
    bc_txt = ", ".join(f"{p}={_f(v)}x" for p, v in bc.items())
    text9 = ("RS->HDM's S0 IPQ inserts/op (bi_per_op) rise across the band "
             "with its latency; no control's does (> 1.2x vs < 1.2x)")
    if bt is None or not bo:
        add("E9", text9, "UNTESTED",
            f"rise {TREATMENT}={_f(bt)}x, {bc_txt} -- the witness was blind "
            f"or absent on a side")
    else:
        add("E9", text9, "SUPPORTED" if (bt > 1.2 and all(v < 1.2 for v in bo))
            else "NOT SUPPORTED", f"rise {TREATMENT}={bt:.2f}x, {bc_txt}")

    # E0: the fixed-rate knee and the unpaced bandwidth knee disagree.
    lat_t = fixed_curve(rows, TREATMENT, "sample_p50_ns")[0]
    bw_t = _curve(rows, TREATMENT, BW_MODE, "uniform_progress_line_gbps")
    kl, kb = _knee_ws(lat_t, up=True), _knee_ws(bw_t, up=False)
    text0 = ("RS->HDM's fixed-rate p50 knee and its balanced_unpaced "
             "bandwidth knee sit in DIFFERENT bands (more than one rung "
             "apart) -- the allowed 'no' result")
    if kl is None or kb is None:
        add("E0", text0, "UNTESTED",
            f"fixed p50 knee {kl} MB, balanced_unpaced bandwidth knee {kb} MB")
    else:
        ladder = sorted(set(lat_t) | set(bw_t))
        apart = abs(ladder.index(kl) - ladder.index(kb)) > 1
        add("E0", text0, "SUPPORTED" if apart else "NOT SUPPORTED",
            f"fixed p50 knee {kl} MB, balanced_unpaced bandwidth knee {kb} MB")
    return H


def is_f0_run(run_dir, rows):
    """Is this the fixed-rate rerun's F0 run -- the same-boot ceiling (spec
    section 4.2)? Its manifest says `phase: F0` (the runner merges it in).
    Without a manifest a run qualifies when every row is `balanced_unpaced`
    at a single working set."""
    try:
        with open(os.path.join(run_dir, "manifest.json")) as f:
            if json.load(f).get("phase") == F0_PHASE:
                return True
    except (OSError, ValueError):
        pass
    return (bool(rows) and all(r["mode"] == BW_MODE for r in rows)
            and len({int(r["ws_display_mb"]) for r in rows}) == 1)


def write_fixed_rate_table(run_dir, rows):
    """analysis/fixed_rate_table.csv -- spec 2026-09-11 section 5.3.

    One row per (path, ws) over the `fixed` primary cells. It is the
    evidence behind a caption's "the offered load was fixed at R": the
    achieved/offered spread, and how many cells were saturated rather than
    delivered.
    """
    out = os.path.join(run_dir, "analysis", "fixed_rate_table.csv")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    by = {}
    for r in rows:
        if r["mode"] == FIXED_MODE and r.get("pass_id") == "primary":
            by.setdefault((r["path_id"], int(r["ws_display_mb"])), []).append(r)
    order = {p: i for i, p in enumerate(DISPLAY)}
    with open(out, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "offered_mops",
                    "offered_line_gbps", "achieved_line_gbps_med",
                    "ratio_min", "ratio_max", "n_cells", "n_ok",
                    "n_saturated", "n_fixed_admitted", "ceiling_ref_mops",
                    "sample_p50_ns_med"])
        for key in sorted(by, key=lambda k: (order.get(k[0], 9), k[1])):
            v = by[key]
            t = _med([r.get("target_ops_s") for r in v])
            d = [x for x in (_delivery(r) for r in v) if x is not None]
            c = v[0].get("ceiling_ref_mops")
            w.writerow([
                key[0], key[1],
                "" if t is None else t / 1e6,
                "" if t is None else t * LINE_BYTES / 1e9,
                _med([r.get("uniform_progress_line_gbps") for r in v]),
                min(d) if d else "", max(d) if d else "", len(v),
                sum(1 for r in v if uniform_admitted(r)),
                sum(1 for r in v if r.get("fixed_saturated") == 1),
                sum(1 for r in v if r.get("fixed_admitted") == 1),
                "" if c is None else c,
                _med([r.get("sample_p50_ns") for r in v
                      if r.get("fixed_admitted") == 1]),
            ])
    return out


# ---- output --------------------------------------------------------------

def write_gates(run_dir, rows, joined):
    out = os.path.join(run_dir, "analysis", "gates.csv")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["logical_cell_id", "pass_id", "path_id", "ws_display_mb",
                    "mode", "rep", "gate_mask", "gates_failed",
                    "perf_admitted", "uniform_perf_admitted", "split_admitted",
                    "counter_admitted", "counter_blind", "pool_split",
                    "worker_balance_no_sampler", "pass_match",
                    # schema 4: the relative arm's own verdict and datum
                    "queue_arm", "queue_load_admitted", "load_saturated",
                    # schema 6: the fixed-rate verdict, decided here
                    "fixed_admitted", "fixed_saturated", "ceiling_ref_mops"])
        for r in rows:
            j = joined.get(r["logical_cell_id"], {})
            w.writerow([r["logical_cell_id"], r["pass_id"], r["path_id"],
                        r["ws_display_mb"], r["mode"], r["rep"],
                        hex(r["gate_mask"]), gate_names(r["gate_mask"]),
                        int(perf_admitted(r["gate_mask"])),
                        int(uniform_admitted(r)),
                        int(split_admitted(r["gate_mask"])),
                        int(counter_admitted(r["gate_mask"])),
                        hex(r["counter_blind"]),
                        "" if r.get("pool_split") is None
                           else int(r["pool_split"]),
                        r.get("worker_balance_no_sampler"),
                        "|".join(j.get("mismatch", [])) or "ok",
                        r.get("queue_arm") or ARM_NA,
                        int(queue_load_admitted(r["gate_mask"]))
                        if is_relative(r) else 0,
                        "" if r.get("load_saturated") is None
                           else int(r["load_saturated"]),
                        "" if r.get("fixed_admitted") is None
                           else int(r["fixed_admitted"]),
                        "" if r.get("fixed_saturated") is None
                           else int(r["fixed_saturated"]),
                        "" if r.get("ceiling_ref_mops") is None
                           else r["ceiling_ref_mops"]])
    return out


def write_own_ceilings(run_dir, cals):
    """analysis/own_ceilings.csv -- patch section 6.

    One row per queue row: how many calibration cells were admitted, the
    median that became `own_ceiling_mops`, the IQR/median that let it through,
    and the refusal reason when it did not. A ceiling with no admission count
    beside it is a constant, not a calibration.
    """
    out = os.path.join(run_dir, "analysis", "own_ceilings.csv")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "n_admitted",
                    "own_ceiling_mops", "q1", "q3", "iqr", "iqr_over_median",
                    "ok", "reason"])
        for (path, ws), c in cals.items():
            w.writerow([path, ws, c["n"], c["median"], c["q1"], c["q3"],
                        c["iqr"], c["iqr_over_median"], c["ok"], c["reason"]])
    return out


def write_relative_queue(run_dir, rows):
    """analysis/relative_queue.csv -- the relative figure's data, patch 6.

    ONE ROW PER (queue row, rung), across repetitions. `load_saturated` and
    `pool_split` cells are IN it, with their own columns, because the patch
    makes the first a datum and the second a marker rather than a reason to
    drop a point.
    """
    out = os.path.join(run_dir, "analysis", "relative_queue.csv")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "rung", "target_fraction",
                    "own_ceiling_mops", "n_cells", "n_saturated",
                    "n_pool_split",
                    "achieved_fraction_med", "achieved_fraction_q1",
                    "achieved_fraction_q3",
                    "sample_p50_ns_med", "sample_p95_ns_med",
                    "sample_p95_ns_q1", "sample_p95_ns_q3",
                    "p95_over_floor",
                    "s0_ipq_tor_ns_med", "s1_rrq_tor_ns_med",
                    "s0_tor_ipq_per_s_med"])
        for path, ws in QROWS:
            cells = relative_rows(rows, path, ws)
            if not cells:
                continue
            byr = {}
            for r in cells:
                k = _rung_key(r)
                if k is not None:
                    byr.setdefault(k, []).append(r)
            p95 = {k: _med([r.get("sample_p95_ns") for r in v])
                   for k, v in byr.items()}
            paced = sorted(k for k in byr if k != "U")
            floor = p95.get(paced[0]) if paced else None
            res = {key: relative_witness(rows, path, ws, key, pid, bit)
                   for key, pid, bit in RESIDENCY}
            for k in paced + (["U"] if "U" in byr else []):
                v = byr[k]
                q1, q3 = _iqr([r.get("achieved_fraction") for r in v])
                l1, l3 = _iqr([r.get("sample_p95_ns") for r in v])
                w.writerow([
                    path, ws, "unpaced" if k == "U" else k,
                    "" if k == "U" else k,
                    _med([r.get("own_ceiling_mops") for r in v]),
                    len(v), sum(1 for r in v if r.get("load_saturated")),
                    sum(1 for r in v if r.get("pool_split")),
                    _med([r.get("achieved_fraction") for r in v]), q1, q3,
                    _med([r.get("sample_p50_ns") for r in v]), p95.get(k), l1, l3,
                    (p95[k] / floor) if (floor and p95.get(k)) else "",
                    _med(res["s0_ipq_tor_ns"].get(k, [])),
                    _med(res["s1_rrq_tor_ns"].get(k, [])),
                    _med([r.get("s0_tor_ipq_per_s") for r in v]),
                ])
    return out


def _f2(x, fmt="%.2f"):
    """A number for a table cell, or a dash. NEVER a 0 for a missing value."""
    return "-" if x is None else (fmt % x)


def write_relative_summary(run_dir, rows, cals, h4):
    """analysis/relative_queue_summary.md -- patch section 6."""
    out = os.path.join(run_dir, "analysis", "relative_queue_summary.md")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    rel = [r for r in rows if is_relative(r)]
    adm = [r for r in rel if queue_load_admitted(r["gate_mask"])]
    sat = [r for r in rel if r.get("load_saturated")]
    pct = (100.0 * len(adm) / len(rel)) if rel else 0.0
    with open(out, "w") as f:
        f.write("# rsf_ws_bwlat B-relative -- %s\n\n"
                % os.path.basename(run_dir))
        f.write("Methodology authority: "
                "`doc/specs/2026-08-29-rsf-ws-bwlat-queue-load-update-ds.zh.md`"
                " (a patch to `2026-08-28-rsf-ws-bwlat-ds.zh.md`).\n\n"
                "Every rung here is a fraction of **its own row's** ceiling. "
                "These numbers may not share an axis with a `B-common` run's: "
                "that arm bins all six rows against the MINIMUM ceiling, and "
                "the two x axes mean different things.\n\n")
        f.write("- relative rows: %d\n"
                "- queue_load_admitted: %d (%.1f%%)\n"
                "- load_saturated: %d  <- a RESULT, drawn with a hollow "
                "marker, never dropped\n"
                % (len(rel), len(adm), pct, len(sat)))
        f.write("\n## Own ceilings (patch 3.1)\n\n"
                "| row | n admitted | own_ceiling_mops | IQR/median | ok |\n"
                "|---|---|---|---|---|\n")
        for (path, ws), c in cals.items():
            f.write("| %s @%d MB | %d | %s | %s | %s |\n"
                    % (DISPLAY.get(path, path), ws, c["n"],
                       _f2(c["median"]), _f2(c["iqr_over_median"], "%.4f"),
                       "yes" if c["ok"] else "NO: " + c["reason"]))
        f.write("\n## Load and tail, per row (patch 5)\n\n"
                "| row | rungs | p95 knee (fraction) | p95 rise | p50 rise | "
                "saturated cells |\n|---|---|---|---|---|---|\n")
        for path, ws in QROWS:
            acc = relative_curve(rows, path, ws, "sample_p95_ns")
            p50 = relative_curve(rows, path, ws, "sample_p50_ns")
            k, _, rise = knee(acc)
            nsat = sum(1 for r in relative_rows(rows, path, ws)
                       if r.get("load_saturated"))
            f.write("| %s @%d MB | %d | %s | %sx | %sx | %d |\n"
                    % (DISPLAY.get(path, path), ws, len(_paced_rungs(acc)),
                       "none" if k is None else "%.2f" % k,
                       _f2(rise), _f2(knee(p50)[2]), nsat))
        f.write("\n## H4-relative\n\n**%s** -- %s\n\n" % (h4[0], h4[1]))
        f.write("`RSF queueing` may be written only when the parent spec's H3 "
                "**and** this H4-relative both hold, the matched controls do "
                "not, and the queue counter quoted is not blind. Otherwise the "
                "strongest wording permitted is \"above-capacity performance "
                "degradation\" or \"tail-latency inflation\".\n\n"
                "A single rung's `IPQ inserts/op` rise is a CONSEQUENCE, not a "
                "queue residency: only occupancy/inserts may be called a "
                "residency, and `s0_tor_ipq_per_s` may never be relabelled an "
                "RSF request rate.\n")
    return out


def write_selection(run_dir, sel, verdicts, reason, source):
    d = os.path.join(run_dir, "analysis")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "lowrate_selection.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["target_ops_s", "queue_free", "reason"])
        for v in verdicts:
            w.writerow([repr(v["target_ops_s"]), v["queue_free"], v["reason"]])
    with open(os.path.join(d, "lowrate_selection.json"), "w") as f:
        json.dump({"selected_ops_s": sel, "reason": reason, "source": source,
                   "rule": "ds 2026-08-28-rsf-ws-bwlat section 4.3",
                   "candidates": verdicts}, f, indent=2)


def write_summary(run_dir, rows, H, sel, reason):
    out = os.path.join(run_dir, "analysis", "summary.md")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    n = len(rows)
    pa = sum(1 for r in rows if perf_admitted(r["gate_mask"]))
    ua = sum(1 for r in rows if uniform_admitted(r))
    sa = sum(1 for r in rows if split_admitted(r["gate_mask"]))
    sp = sum(1 for r in rows if r.get("pool_split"))
    with open(out, "w") as f:
        f.write(f"# rsf_ws_bwlat -- {os.path.basename(run_dir)}\n\n")
        f.write("Methodology authority: "
                "`doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md`. "
                "The `16--24 MB` band below is a **preregistered prior copied "
                "from `doc/closed_issues/hdm_remote_socket_cache_cap.md`** -- "
                "cite that issue for it, never this run.\n\n")
        f.write(f"- rows: {n}\n- perf_admitted: {pa} ({100*pa/n:.1f}%)\n"
                f"- uniform_perf_admitted: {ua} ({100*ua/n:.1f}%)"
                f"  <- the ONLY source for the main-line panels\n"
                f"- split_admitted: {sa} ({100*sa/n:.1f}%)\n"
                f"- pool_split observed: {sp} ({100*sp/n:.1f}%)\n"
                f"- counter_admitted: "
                f"{sum(1 for r in rows if counter_admitted(r['gate_mask']))}\n")
        f.write(f"- selected lowrate: "
                f"{('%.6g ops/s' % sel) if sel else 'NONE -- ' + reason}\n\n")
        if any(is_relative(r) for r in rows):
            f.write("This run carries `B-relative` rows. Its queue evidence "
                    "is in `relative_queue_summary.md`; H4 above is "
                    "H4-relative.\n\n")
        f.write("## Gate census\n\n| gate | failed rows |\n|---|---|\n")
        for b, nm in GATES:
            f.write(f"| {nm} | {sum(1 for r in rows if r['gate_mask'] & b)} |\n")
        f.write("\n## Preregistered hypotheses\n\n"
                "| # | expected shape | verdict | evidence |\n|---|---|---|---|\n")
        for h in H:
            f.write(f"| {h['h']} | {h['expected']} | **{h['verdict']}** | "
                    f"{h['evidence']} |\n")
        f.write("\n## Pool split, per working set "
                "(ds rev 2 section 4.4, the `unpaced` diagnostic)\n\n"
                "A split cell is NOT contamination and NOT a gap: it is a "
                "measurement of how the pool distributed. `fast/slow` is the "
                "count of workers above/below half the SERVICE rate "
                "(ops / busy_ns) of the FASTEST worker in the same window -- "
                "the reference is the maximum and not the median because "
                "where the split is worst the median is itself in the slow "
                "group.\n\n"
                "| ws MB | rows | pool_split | fast | slow | "
                "worker_balance_no_sampler |\n|---|---|---|---|---|---|\n")
        for ws in sorted({int(r["ws_display_mb"]) for r in rows
                          if r["path_id"] == TREATMENT
                          and r["mode"] == DIAG_MODE
                          and split_admitted(r["gate_mask"])}):
            g = [r for r in rows if r["path_id"] == TREATMENT
                 and r["mode"] == DIAG_MODE and split_admitted(r["gate_mask"])
                 and int(r["ws_display_mb"]) == ws]
            bal = [r["worker_balance_no_sampler"] for r in g
                   if r.get("worker_balance_no_sampler") is not None]
            fa = [r["fast_worker_count"] for r in g
                  if r.get("fast_worker_count") is not None]
            sl = [r["slow_worker_count"] for r in g
                  if r.get("slow_worker_count") is not None]
            f.write(f"| {ws} | {len(g)} | "
                    f"{sum(1 for r in g if r.get('pool_split'))} | "
                    f"{('%.1f' % statistics.median(fa)) if fa else '-'} | "
                    f"{('%.1f' % statistics.median(sl)) if sl else '-'} | "
                    f"{('%.2f' % statistics.median(bal)) if bal else '-'} |\n")

        f.write("\n`RSF queueing` may be written only when H3 **and** H4 both "
                "hold, the matched controls do not, and the queue counters "
                "are not blind. With only a latency or bandwidth change and no "
                "queue witness, the strongest wording permitted is "
                "\"above-capacity performance degradation\".\n")
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run", required=True, help="the run directory")
    a = ap.parse_args()

    rows = load(a.run)
    if not rows:
        print("REFUSED: result.csv has no rows", file=sys.stderr)
        return 1

    joined = join_passes(rows)
    # Spec 2026-09-11 section 5.2: `saturated` needs the whole run's
    # balanced_unpaced cells, so it is decided here and never in the probe.
    fixed_run = any(r["mode"] == FIXED_MODE for r in rows)
    if fixed_run:
        fixed_classify(rows)
    f0_run = is_f0_run(a.run, rows)
    g = write_gates(a.run, rows, joined)

    # A `B-relative` RUN MUST NOT SELECT A LOWRATE. Patch section 6: the
    # `B-common` arm owns `lowrate_selection.*` and BR may neither re-select
    # nor overwrite it. A BR directory that grew one would be consumed by a
    # later `--phase AC` as if a common ladder had chosen it. The same holds
    # for the fixed-rate rerun's F and F0 runs.
    rel_run = any(is_relative(r) for r in rows)
    sel, verdicts, reason = (None, [], "B-relative run: the lowrate is "
                             "B-common's to select (patch 6)")
    if fixed_run or f0_run:
        reason = ("fixed-rate rerun (spec 2026-09-11): the lowrate is "
                  "B-common's to select")
    elif not rel_run:
        sel, verdicts, reason = select_lowrate(rows)
        write_selection(a.run, sel, verdicts, reason, os.path.basename(a.run))

    H = evidence(rows, joined)
    if fixed_run:
        H += fixed_evidence(rows)
    s = write_summary(a.run, rows, H, sel, reason)

    rel_out = []
    if rel_run:
        cals = own_ceilings(rows)
        rel_out.append(write_own_ceilings(a.run, cals))
        rel_out.append(write_relative_queue(a.run, rows))
        h4 = next((x["verdict"], x["evidence"]) for x in H if x["h"] == "H4")
        rel_out.append(write_relative_summary(a.run, rows, cals, h4))
        try:
            import plot_relative_queue
            rel_out += plot_relative_queue.draw(a.run, rows)
        except Exception as e:                       # noqa: BLE001
            # A missing matplotlib must not cost the run its CSVs. The
            # numbers are the artifact; the figure is a view of them.
            print(f"[reduce] relative figure SKIPPED: {e}", file=sys.stderr)
    if fixed_run:
        rel_out.append(write_fixed_rate_table(a.run, rows))
    if f0_run:
        # The F run's admission reads this file (run_rsf_ws_bwlat.py).
        rel_out.append(write_own_ceilings(a.run, bw_ceilings(rows)))

    print(f"[reduce] {len(rows)} rows -> {g}")
    for x in rel_out:
        print(f"[reduce] {x}")
    if not (rel_run or fixed_run or f0_run):
        print(f"[reduce] lowrate: "
              f"{('%.6g ops/s' % sel) if sel else 'NONE (' + reason + ')'}")
    print(f"[reduce] {s}")
    for h in H:
        print(f"  {h['h']:>3}  {h['verdict']:<14} {h['evidence']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
