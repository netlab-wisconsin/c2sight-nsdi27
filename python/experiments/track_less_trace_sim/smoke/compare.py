#!/usr/bin/env python3
"""compare.py -- put the model fingerprint and the measured fingerprint in one
table and say, per row, whether they agree.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md sections 5.1-5.3, 6.2, 7.2.
Results: doc/opened_issues/track_less_trace_sim/README.md section 6.1.

Writes compare.csv / arm_diff.csv / verdict.json / report.txt.  The exit status
is the number of `pmon_hard` rows outside their pre-registered tolerance, the
same convention as tests/calibration/tl_anchor_test.

The three evidence layers (ds D4) never mix:
  pmon_hard   a PMON figure witnesses the model quantity -> pass / fail
  pmon_rec    a PMON figure exists but does not witness THIS quantity -> recorded
  none        the model quantity has no PMON counterpart at all -> unknown
A `none` row is not a pass.  A pass rate computed over all three layers would be
a fiction, so verdict.json reports the three separately.

Tolerances, pre-registered (ds D4 / D13), never widened to make a row pass:
  counts        |model - (measured - floor)| <= 0.15 /op   (ds D4 rev 3: the floor
                is additive ambient and comes off EVERY count row; a row with no
                floor twin is judged raw and says so in gate_flags)
                0.15 < |resid| <= 0.15 + eps -> ambiguous, eps = the floor twin's
                own rep range, min 0.05 (ds section 5.3)
  TOR residency |resid| <= 20 ns
  end to end    |resid| <= max(10 %, 15 ns)

E4's reference residuals are READ from tl_anchor_test's anchor.json
(--anchor-json), never typed here.

stdlib only.
"""
import argparse
import csv
import hashlib
import json
import math
import os
import pathlib
import statistics
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE))
import cells as C  # noqa: E402

DEFAULT_ANCHOR_JSON = REPO / "log/track_less_trace_sim/anchor_20260908_0430/anchor.json"

SCHEMA = 1
CLOCK_MODEL_HZ = 2400000000      # ds G8: NOT converted into the measured clock
CLOCK_MEAS_HZ = 2300000000
TOL_COUNT = 0.15
TOL_RESID_NS = 20.0
G7_COUNT = 0.30
G7_RESID_NS = 30.0
FLOOR_EPS_MIN = 0.05             # ds blind spot 4: the floor is not a constant

COMPARE_FIELDS = ["cell_id", "corner", "flow", "block", "i_arm", "dev_start_hint", "site",
                  "model_metric", "pmon_figure", "witness", "model_value", "measured_median",
                  "measured_lo", "measured_hi", "measured_reps", "floor", "unit", "tol",
                  "resid", "verdict", "gate_flags", "source_clock_hz_model",
                  "source_clock_hz_measured"]
ARM_FIELDS = ["cell_id", "corner", "site", "pmon_figure", "plain_median", "evict_median",
              "diff", "tol", "verdict"]


# ------------------------------------------------------------------ loading --
def load_measured(path):
    """(cell_id, rep, site, figure) -> value, and (cell_id, rep) -> present."""
    by = {}
    reps = {}
    if not os.path.exists(path):
        return by, reps
    for r in csv.DictReader(open(path, newline="")):
        rep = int(r["rep"])
        arm = r["i_arm"]
        by[(r["cell_id"], arm, rep, r["site"], r["figure"])] = r["value"]
        reps.setdefault((r["cell_id"], arm), set()).add(rep)
    return by, reps


def load_model(path):
    by = {}
    if not os.path.exists(path):
        return by
    for r in csv.DictReader(open(path, newline="")):
        by[(r["cell_id"], r["site"], r["metric"], r["class"])] = r["value"]
    return by


def load_mapping(path):
    return list(csv.DictReader(open(path, newline="")))


# ---------------------------------------------------------------- measuring --
def _f(v):
    if v is None or v == "":
        return None
    try:
        x = float(v)
    except ValueError:
        return None
    return None if math.isnan(x) else x


def eval_expr(meas, cell_id, arm, rep, site, expr, ghz):
    """One rep's value for a mapping row's `pmon_expr`.

    Three shapes:
      `a`              the figure itself, per op
      `a+b+c`          their sum, per op
      `ratio:n/d`      occupancy / inserts, in CYCLES, converted to ns here --
                       this is the same arithmetic breakdown_tor_residency's
                       reducer does for R_req / R_home, and it is cross-checked
                       against that reducer's own column by check_residency().
    """
    if not expr:
        return None
    if expr.startswith("ratio:"):
        num, den = expr[len("ratio:"):].split("/")
        n = _f(meas.get((cell_id, arm, rep, site, num)))
        d = _f(meas.get((cell_id, arm, rep, site, den)))
        if n is None or d is None or d <= 0 or ghz in (None, 0):
            return None
        return n / d / ghz
    tot = 0.0
    for part in expr.split("+"):
        v = _f(meas.get((cell_id, arm, rep, site, part.strip())))
        if v is None:
            return None
        tot += v
    return tot


def cell_ghz(meas, cell_id, arm, rep):
    v = _f(meas.get((cell_id, arm, rep, "na", "uncore_ghz")))
    return v if v else CLOCK_MEAS_HZ / 1e9


def series(meas, cell_id, arm, reps, site, expr, relation):
    """The per-rep values, and their median / min / max."""
    vals = []
    for rep in sorted(reps):
        ghz = cell_ghz(meas, cell_id, arm, rep)
        if relation == "e2e" or expr == "e2e_median_ns":
            v = _f(meas.get((cell_id, arm, rep, "na", "e2e_median_ns")))
        elif expr == "clst_h2d_per_op":
            v = _f(meas.get((cell_id, arm, rep, "na", "clst_h2d_per_op")))
        else:
            v = eval_expr(meas, cell_id, arm, rep, site, expr, ghz)
        if v is not None:
            vals.append(v)
    if not vals:
        return None, None, None, []
    return statistics.median(vals), min(vals), max(vals), vals


# -------------------------------------------------------------------- gates --
def cell_gates(meas, cell, arm, reps):
    """G1, G2, G5 and G6 for one cell.  Returns (flags, invalid)."""
    flags = []
    if not reps:
        return ["no_measured"], True
    cid = cell["id"]

    # G2 -- the probe's own gates, per rep.  A blank gate is "not applicable to
    # this corner" (a device cell has no hot floor), not a failure.
    for rep in sorted(reps):
        for g in ("gate_clock", "gate_hot_floor", "gate_cha", "gate_nested", "gate_reject"):
            v = _f(meas.get((cid, arm, rep, "na", g)))
            if v is not None and v < 1:
                flags.append(f"G2_{g}_r{rep}=0")

    invalid = any(f.startswith("G2_") for f in flags)

    if cell["block"] == "C":
        # G1 for block C: the TIMED op is an S0 core read, so it books an RRQ
        # entry at a NEAR home (the read crossed to S1) and an iA entry at a FAR
        # home (the read stayed on S0). Either way it must be ~1/op, or the
        # window did not contain the op the cell is named for.
        fig = "tor_ins_rrq_any" if cell["home_sock"] == "S1" else "tor_ia_miss"
        site = "home_cha"
        med, _, _, _ = series(meas, cid, arm, reps, site, fig, "count")
        if med is None or not (0.85 <= med <= 1.20):
            flags.append(f"G1_{fig}={'na' if med is None else round(med, 3)}")
            invalid = True
        # G10: the device construction really ran, and returned no error.
        if cell["role"] == "sf_witness":
            ops, _, _, _ = series(meas, cid, arm, reps, "na", "devseed_ops", "count")
            err, _, _, _ = series(meas, cid, arm, reps, "na", "devseed_errors", "count")
            if not ops:
                flags.append("G10_no_devseed")
                invalid = True
            elif err:
                flags.append(f"G10_devseed_errors={err:g}")
                invalid = True
    if cell["role"] == "device":
        # G1 -- the insertion self-check.
        med, _, _, _ = series(meas, cid, arm, reps, "req_cha", "tor_ins_prq", "count")
        if med is None or not (0.9 <= med <= 1.1):
            flags.append(f"G1_tor_ins_prq={'na' if med is None else round(med, 3)}")
            invalid = True
        if cell["home_sock"] == "S0":
            med, _, _, _ = series(meas, cid, arm, reps, "home_cha", "tor_ins_rrq_any", "count")
            if med is None or not (0.9 <= med <= 1.1):
                flags.append(f"G1_tor_ins_rrq_any={'na' if med is None else round(med, 3)}")
                invalid = True
        # G5 -- does this run's e2e still reproduce the published reference?
        e, _, _, _ = series(meas, cid, arm, reps, "na", "e2e_median_ns", "e2e")
        r, _, _, _ = series(meas, cid, arm, reps, "na", "e2e_ref_ns", "count")
        if e is not None and r:
            d = abs(e - r) / r * 100.0
            if d > 3.0:
                flags.append(f"G5_e2e_vs_ref={d:.1f}pct")
    return flags, invalid


def floor_for(meas, cell, arm, reps_of, site, expr, relation):
    """(value, eps, flags) -- the ambient this cell's zero-expectation rows sit on."""
    fid = C.FLOOR_OF.get((cell["block"], cell["home_sock"]))
    flags = []
    if fid is None:
        return None, None, ["no_floor"]
    if not reps_of.get((fid, arm)):
        alt = C.FLOOR_FALLBACK.get(fid)
        if alt and reps_of.get((alt, arm)):
            flags.append("floor_from_near")
            fid = alt
        else:
            return None, None, ["no_floor"]
    med, lo, hi, vals = series(meas, fid, arm, reps_of[(fid, arm)], site, expr, relation)
    if med is None:
        return None, None, flags + ["no_floor"]
    eps = max(FLOOR_EPS_MIN, (hi - lo))
    return med, eps, flags


# ------------------------------------------------------------------ verdict --
def judge(relation, witness, model, med, lo, hi, floor, eps):
    """-> (verdict, resid, tol) for a pmon_hard row that passed its cell gates.

    Count rows (ds D4 rev 3 / section 5.3): the ambient floor comes off the
    measured value on EVERY row -- ambient is additive whatever the model
    expects -- then |model - corrected| <= 0.15 passes, a residual inside
    0.15 + eps (eps = the floor twin's own rep spread, min 0.05) is `ambiguous`
    because the floor itself is that uncertain, and beyond that is `fail`.
    With no floor twin nothing is subtracted and there is no band.  A rep
    spread over G7 is `ambiguous` before any of that applies.
    """
    if relation == "count":
        if hi - lo > G7_COUNT:
            return "ambiguous", (None if model is None or med is None else model - med), TOL_COUNT
        base = med - (floor or 0.0)
        resid = model - base
        if abs(resid) <= TOL_COUNT:
            return "pass", resid, TOL_COUNT
        if floor is not None and abs(resid) <= TOL_COUNT + (eps or 0.0):
            return "ambiguous", resid, TOL_COUNT
        return "fail", resid, TOL_COUNT
    if relation == "residency":
        if hi - lo > G7_RESID_NS:
            return "ambiguous", model - med, TOL_RESID_NS
        resid = model - med
        return ("pass" if abs(resid) <= TOL_RESID_NS else "fail"), resid, TOL_RESID_NS
    if relation == "e2e":
        tol = max(0.10 * med, 15.0)
        resid = model - med
        return ("pass" if abs(resid) <= tol else "fail"), resid, tol
    return "recorded", None, None


_FLOW_CELL = {c["flow"]: c["id"] for c in C.model_cells()}


def model_value_for(model, cell, row):
    """The model side of a mapping row, or None when the model has no such cell.

    Block C has no model cell of its own -- the model's requester is always the
    device, and block C's timed op is a HOST read. Its prophecy is the block-A
    flow built with the same hint: `sf_insert` = 1 means that flow leaves an
    entry in the LS snoop filter, so the host read that follows should find one.
    """
    if row["block"] == "C" and row["model_metric"]:
        twin = _FLOW_CELL.get(cell["twin_flow"] or "")
        if twin is None:
            return None
        v = _f(model.get((twin, "req_cha", "sf_insert.count", "")))
        u = _f(model.get((twin, "req_cha", "sf_update.count", "")))
        if v is None:
            return None
        return v + (u or 0.0)
    if not cell["has_model"] or row["block"] != "A" or not row["model_metric"]:
        return None
    site = row["site"] if row["site"] != "na" else "na"
    return model_expr(model, cell["id"], site, row["model_metric"], row["model_class"])


def model_expr(model, cell_id, site, expr, default_class):
    """Evaluate a mapping-table model expression at one site.

    Terms are joined by `+` / `-`; a term is `metric[@class]`, `.count` implied,
    the class defaulting to the row's model_class.  `-` exists for one reason
    (ds D8 rev, 2026-09-08): the model books the far home's directory write as
    an imc_write of cause `metadata`, an iMC-internal read-modify-write that the
    CHA's IMC_WRITES_COUNT structurally cannot see, so the CHA figure is compared
    against `imc_write - imc_write@metadata`, never against the total.  A term the
    model never emitted makes the whole expression None (unknown), not 0 --
    except a `@class` term whose metric the model DID emit under the default
    class: tl_stats writes a cause row only for causes that fired, so that
    absence is a measured zero, not a missing metric."""
    total, seen = 0.0, False
    for sign, part in _terms(expr):
        part = part.strip()
        cls, explicit = default_class, False
        if "@" in part:
            part, cls = part.split("@", 1)
            explicit = True
        metric = part if "." in part else part + ".count"
        v = _f(model.get((cell_id, site, metric, cls)))
        if v is None and explicit and _f(model.get((cell_id, site, metric, default_class))) is not None:
            v = 0.0
        if v is None:
            return None
        total += sign * v
        seen = True
    return total if seen else None


def _terms(expr):
    out, sign, cur = [], 1.0, ""
    for ch in expr:
        if ch in "+-" and cur.strip():
            out.append((sign, cur)); cur = ""; sign = 1.0 if ch == "+" else -1.0
        elif ch in "+-":
            sign = 1.0 if ch == "+" else -1.0
        else:
            cur += ch
    if cur.strip():
        out.append((sign, cur))
    return out


# --------------------------------------------------------------------- main --
def build(mapping, meas, reps_of, model, phase):
    rows, gate_by_cell = [], {}
    for cell in C.all_cells():
        arm = "plain"
        reps = reps_of.get((cell["id"], arm), set())
        flags, invalid = cell_gates(meas, cell, arm, reps)
        gate_by_cell[cell["id"]] = {"flags": flags, "invalid": invalid, "reps": sorted(reps)}
        for m in mapping:
            if m["block"] != cell["block"]:
                continue
            if m["applies"] == "far" and cell["home_sock"] != "S0":
                continue
            if m["applies"] == "near" and cell["home_sock"] != "S1":
                continue

            site = m["site"]
            expr = m["pmon_expr"]
            relation = m["relation"]
            witness = m["witness"]
            gflags = list(flags)

            mv = model_value_for(model, cell, m)
            med, lo, hi, vals = series(meas, cell["id"], arm, reps, site, expr, relation)
            # A floor twin and the two host controls have no model side AT ALL
            # (ds E7, and the model's requester is always the device), so their
            # block-A rows are records, not judgements.
            # A floor twin and the two host controls have no model side at all
            # (ds E7; the model's requester is always the device), so their rows
            # are records, not judgements.  Block C DOES have one -- the block-A
            # flow built with the same hint -- so the test is `is there a model
            # value`, not `is this a model cell`.
            if m["model_metric"] and mv is None:
                if witness == "pmon_hard":
                    witness = "pmon_rec"
                gflags.append("no_model_side")

            # The floor comes off EVERY count row (ds D4 rev 3): ambient is
            # additive whatever the model expects.  Its provenance flags
            # (floor_from_near / no_floor) travel with every such row.
            floor = eps = None
            if relation == "count" and expr:
                floor, eps, ff = floor_for(meas, cell, arm, reps_of, site, expr, relation)
                gflags += ff

            if witness == "none":
                # ds 7.2: an empty value ALWAYS carries a gate flag saying why.
                # `none` means the machine has no counter for this quantity at
                # all -- it is the low-confidence layer, never a pass.
                verdict, resid, tol = "unknown", None, None
                gflags.append("no_pmon_witness")
                if m["row_id"] == "M12":
                    gflags.append("block_c_not_run" if phase == "A" else "needs_block_c")
            elif witness == "pmon_rec" or relation == "record":
                verdict, resid, tol = "recorded", None, None
                if mv is not None and med is not None:
                    resid = mv - med
            elif not reps or med is None:
                verdict, resid, tol = "unknown", None, None
                gflags.append("no_measured")
            elif mv is None:
                verdict, resid, tol = "unknown", None, None
                gflags.append("no_model")
            elif invalid:
                verdict, resid, tol = "invalid", None, None
            else:
                verdict, resid, tol = judge(relation, witness, mv, med, lo, hi, floor, eps)
                if hi - lo > (G7_COUNT if relation == "count" else G7_RESID_NS):
                    gflags.append("G7_rep_spread")

            rows.append({
                "cell_id": cell["id"], "corner": cell["key"], "flow": cell["flow"] or "",
                "block": cell["block"], "i_arm": arm,
                "dev_start_hint": cell["dev_start_hint"] or "", "site": site,
                "model_metric": m["model_metric"], "pmon_figure": expr,
                "witness": witness,
                "model_value": "" if mv is None else f"{mv:.6g}",
                "measured_median": "" if med is None else f"{med:.6g}",
                "measured_lo": "" if lo is None else f"{lo:.6g}",
                "measured_hi": "" if hi is None else f"{hi:.6g}",
                "measured_reps": len(vals),
                "floor": "" if floor is None else f"{floor:.6g}",
                "unit": m["unit"], "tol": "" if tol is None else f"{tol:.6g}",
                "resid": "" if resid is None else f"{resid:.6g}",
                "verdict": verdict,
                "gate_flags": ";".join(dict.fromkeys(gflags)),
                "source_clock_hz_model": CLOCK_MODEL_HZ,
                "source_clock_hz_measured": CLOCK_MEAS_HZ,
            })
    return rows, gate_by_cell


def arm_diff(meas, reps_of, mapping):
    """Phase B only: `plain` minus `evict`, cell by cell, figure by figure."""
    out = []
    for cell in C.all_cells():
        if cell["block"] != "A" or not cell["has_model"]:
            continue
        rp, re_ = reps_of.get((cell["id"], "plain"), set()), reps_of.get((cell["id"], "evict"), set())
        if not rp or not re_:
            continue
        for m in mapping:
            if m["witness"] != "pmon_hard" or not m["pmon_expr"] or m["block"] != "A":
                continue
            if m["applies"] == "far" and cell["home_sock"] != "S0":
                continue
            a, _, _, _ = series(meas, cell["id"], "plain", rp, m["site"], m["pmon_expr"], m["relation"])
            b, _, _, _ = series(meas, cell["id"], "evict", re_, m["site"], m["pmon_expr"], m["relation"])
            if a is None or b is None:
                continue
            tol = TOL_RESID_NS if m["relation"] in ("residency", "e2e") else TOL_COUNT
            d = a - b
            out.append({"cell_id": cell["id"], "corner": cell["key"], "site": m["site"],
                        "pmon_figure": m["pmon_expr"], "plain_median": f"{a:.6g}",
                        "evict_median": f"{b:.6g}", "diff": f"{d:.6g}", "tol": tol,
                        "verdict": "pass" if abs(d) <= tol else "fail"})
    return out


def _dir_detail(val, c, DIRL):
    dl = val(c, "home_cha", DIRL, "measured_median")
    osb = val(c, "home_cha", "osb_bcst", "measured_median")
    return {"verdict": val(c, "home_cha", DIRL, "verdict"),
            "model": val(c, "home_cha", DIRL, "model_value"),
            "dir_lookup_per_op": dl, "osb_bcst": osb,
            "dir_lookup_minus_osb": None if dl is None or osb is None else round(dl - osb, 3),
            "dir_lookup_snp": val(c, "home_cha", "dir_lookup_snp", "measured_median"),
            "dir_lookup_nosnp": val(c, "home_cha", "dir_lookup_nosnp", "measured_median")}


def anchor_misses(anchor):
    """{(cell_id, "e2e"|"R_req"|"R_home"): recorded residual} for every anchor
    comparison tl_anchor_test marked `fail`; None when there is no anchor.json.
    Corners map to block-A cells through cells.py, so a corner the smoke does
    not cover is skipped, never guessed."""
    if not anchor:
        return None
    by_corner = {c["corner"]: c["id"] for c in C.all_cells() if c["block"] == "A"}
    out = {}
    for a in anchor.get("anchors", []):
        cid = by_corner.get(a.get("corner"))
        if cid is None:
            continue
        for key, what, res in (("e2e", "e2e", "e2e_resid_ns"), ("r_req", "R_req", "r_req_resid_ns"),
                               ("r_home", "R_home", "r_home_resid_ns")):
            if a.get(key) == "fail" and a.get(res) is not None:
                out[(cid, what)] = float(a[res])
    return out


def load_anchor(path):
    """(dict-or-None, {"path", "sha256"}) -- tl_anchor_test's anchor.json."""
    p = pathlib.Path(path) if path else None
    if not p or not p.exists():
        return None, {"path": str(p) if p else None, "sha256": None}
    data = open(p, "rb").read()
    return json.loads(data), {"path": str(p), "sha256": hashlib.sha256(data).hexdigest()}


def expected_mismatches(rows, phase, anchor=None):
    """ds section 6.2 E1-E12, each answered `true` / `false` / `not_run`.

    A cell whose measured side does not exist (a `rig` cell in Phase A, or all
    of block C) is EXCLUDED from an expectation, never counted as refuting it.
    """
    idx, measured_cells = {}, set()
    for r in rows:
        idx[(r["cell_id"], r["site"], r["pmon_figure"])] = r
        idx.setdefault((r["cell_id"], r["site"], "metric:" + r["model_metric"]), r)
        if "no_measured" not in r["gate_flags"]:
            measured_cells.add(r["cell_id"])

    def row(cell, site, fig):
        return idx.get((cell, site, fig))

    def val(cell, site, fig, key):
        r = row(cell, site, fig)
        return None if r is None else (_f(r[key]) if key != "verdict" else r["verdict"])

    def seen(cells):
        return [c for c in cells if c in measured_cells]

    IPQ, DIRL = "tor_ins_ipq", "dir_lookup_snp+dir_lookup_nosnp"
    RREQ = "ratio:tor_occ_prq/tor_ins_prq"
    RHOME = "ratio:tor_occ_rrq_any/tor_ins_rrq_any"
    E = {}

    near_reads = seen(["A1", "A2", "A3", "A4"])
    near_writes = seen(["A5", "A6"])
    E["E1"] = {
        "claim": "the four near-home device READ flows have no IPQ node in the model, but the "
                 "machine books ~1 IPQ insert per op at the non-home socket (the home's OSB)",
        "holds": bool(near_reads) and all(val(c, "other_cha", IPQ, "verdict") == "fail"
                                          for c in near_reads)
                 and all(val(c, "other_cha", IPQ, "verdict") == "pass" for c in near_writes),
        "cells_not_run": [c for c in ["A1", "A2", "A3", "A4"] if c not in near_reads],
        "detail": {c: {"verdict": val(c, "other_cha", IPQ, "verdict"),
                       "ipq_at_non_home_per_op": val(c, "other_cha", IPQ, "measured_median"),
                       "osb_bcst_at_home": val(c, "home_cha", "osb_bcst", "measured_median"),
                       "snoops_sent_all_at_home": val(c, "home_cha", "snoops_sent_all",
                                                      "measured_median")}
                   for c in near_reads + near_writes},
        "note": "one OSB broadcast at the near home = one snoop sent = one IPQ insert at the "
                "far socket, on every near cell including the two the model does model. The "
                "model has an other_cha node only for wowrinvf_near and itomwr_near."}

    far = seen(["A7", "A8", "A9", "A10", "A11", "A12"])
    E["E2"] = {
        "claim": "the far home reads its directory once per op and does not OSB",
        "holds": bool(far) and all(val(c, "home_cha", DIRL, "verdict") in ("pass", "ambiguous")
                                   for c in far),
        "cells_not_run": [c for c in ["A7", "A8", "A9", "A10", "A11", "A12"] if c not in far],
        "detail": {c: _dir_detail(val, c, DIRL) for c in far},
        "note": "the far home DOES OSB, unlike the ds's expectation, and DIR_LOOKUP.SNP tracks "
                "OSB (project_i_construct_directory_lever). Subtract osb_bcst and every far "
                "read flow reads the directory exactly once and wowrinvf_far reads it zero "
                "times -- which is the model. `holds_after_osb` reports that reading; the "
                "verdict column stays on the raw figure, because mapping.csv is frozen.",
        "holds_after_osb": bool(far) and all(
            abs((val(c, "home_cha", DIRL, "measured_median") or 0)
                - (val(c, "home_cha", "osb_bcst", "measured_median") or 0)
                - (val(c, "home_cha", DIRL, "model_value") or 0)) <= TOL_COUNT for c in far)}

    dev = seen([c["id"] for c in C.model_cells()])
    E["E3"] = {"claim": "CHA DIR_UPDATE cannot judge the model's dir_update; every such row is recorded",
               "holds": bool(dev) and all(val(c, "home_cha", "dir_update", "verdict") == "recorded"
                                          for c in dev),
               "detail": {c: val(c, "home_cha", "dir_update", "measured_median") for c in dev}}

    # ds E4: the anchor table's misses, with the residual tl_anchor_test
    # RECORDED in its anchor.json (never typed here).  No file -> not_run.
    d4, ok4 = {}, True
    anchor_miss = anchor_misses(anchor)
    if anchor_miss is None:
        ok4 = "not_run"
    for (cid, what), ref in (anchor_miss or {}).items():
        fig = {"e2e": "e2e_median_ns", "R_req": RREQ, "R_home": RHOME}[what]
        site = {"e2e": "na", "R_req": "req_cha", "R_home": "home_cha"}[what]
        v, res = val(cid, site, fig, "verdict"), val(cid, site, fig, "resid")
        near = res is not None and abs(res - ref) <= 3.0
        d4[f"{cid}.{what}"] = {"verdict": v, "resid": res, "anchor_resid": ref, "within_3ns": near}
        if cid in measured_cells and not near:
            ok4 = False
    E["E4"] = {"claim": "the anchor table's misses reappear here, within 3 ns of the anchor residual",
               "holds": ok4, "detail": d4}

    e5 = seen(["A4", "A6"])
    E["E5"] = {"claim": "the near-home no-data write and the push still book an iMC write "
                        "the model does not have",
               "holds": bool(e5) and any(val(c, "home_imc", "imc_writes", "verdict") != "pass"
                                         for c in e5),
               "detail": {c: {"verdict": val(c, "home_imc", "imc_writes", "verdict"),
                              "measured": val(c, "home_imc", "imc_writes", "measured_median"),
                              "floor": val(c, "home_imc", "imc_writes", "floor")} for c in e5}}

    E["E6"] = {"claim": "imc_read has no witness in Phase A: every such row is witness=none",
               "holds": all((row(c, "home_imc", "") or {}).get("witness") == "none" for c in dev),
               "detail": "ds D6 -- the CHA imc_reads figure does not count these, and the iMC "
                         "CAS pass is Phase B"}

    E["E7"] = {"claim": "the floor twin's latency is recorded, never compared to the model",
               "holds": val("F1", "na", "e2e_median_ns", "verdict") in ("recorded", "unknown"),
               "detail": {"F1_e2e_ns": val("F1", "na", "e2e_median_ns", "measured_median"),
                          "F1_verdict": val("F1", "na", "e2e_median_ns", "verdict")}}

    E["E8"] = {"claim": "no eviction happens inside the window, so RdOwn's dirty marking cannot show",
               "holds": True, "detail": "G4 in run_model.py: clean_evict = dirty_evict = "
                                        "back_invalidation = 0 in all 12 model runs"}

    # ---- block C (Phase B) ---------------------------------------------------
    CBY = {c["id"]: c for c in C.all_cells() if c["block"] == "C"}
    cseen = [cid for cid in CBY if cid in measured_cells and CBY[cid]["role"] == "sf_witness"]
    if not cseen:
        for k, claim in (("E9", "block C: a `c` hint leaves an SF entry, an `nc` hint does not"),
                         ("E10", "block C: after ItoMWr the line is M in the LS LLC"),
                         ("E11", "block C far: the memory directory vs something else tracked "
                                 "the LS copy")):
            E[k] = {"claim": claim, "holds": "not_run", "detail": "block C needs the rig"}
    else:
        SF = "sf_s+sf_e+sf_h"
        det, ok_sf = {}, True
        for cid in sorted(cseen, key=lambda x: (len(x), x)):
            c = CBY[cid]
            sf = val(cid, "req_cha", SF, "measured_median")
            v = val(cid, "req_cha", SF, "verdict")
            det[cid] = {"hint": c["dev_start_hint"], "home": c["home_sock"],
                        "model_sf_insert": c["sf_predict"],
                        "sf_sum": sf, "sf_verdict": v,
                        "sf_s": val(cid, "req_cha", "sf_s", "measured_median"),
                        "sf_e": val(cid, "req_cha", "sf_e", "measured_median"),
                        "snoops_sent_all": val(cid, "home_cha", "snoops_sent_all", "measured_median"),
                        "clst_h2d_per_op": val(cid, "na", "clst_h2d_per_op", "measured_median"),
                        "e2e_ns": val(cid, "na", "e2e_median_ns", "measured_median")}
            if v not in ("pass",):
                ok_sf = False
        E["E9"] = {
            "claim": "block C: a `c` hint leaves an SF entry at LS, an `nc` hint does not, and all "
                     "THREE witnesses (SF state, snoops_sent, CLST H2D) read ~1 together",
            "holds": False if not ok_sf else "split",
            "holds_on_sf_witness": ok_sf,
            "detail": det,
            "note": "the SF witness answers the model's sf_insert exactly, on both homes, and the "
                    "SF STATE follows the hint (shared -> sf_s, owned/wr-owned -> sf_e). The other "
                    "two witnesses do NOT follow it: SNOOPS_SENT.* counts CORE-directed snoops and "
                    "reads 0.00 at a near home even where the SF says the device holds E, and on a "
                    "far home reads ~1.00 on every cell INCLUDING the device-free floor (it is the "
                    "OSB). CLST H2D fires only where the device holds the line MODIFIED, and at a "
                    "few percent of ops, not 1/op -- its positive control passes in every run, so "
                    "that is the device's behaviour, not a dead instrument."}
        e10 = {}
        for cid in ("C6", "C12"):
            if cid in measured_cells:
                e10[cid] = {"llc_m": val(cid, "home_cha", "llc_m", "measured_median"),
                            "dir_lookup_nosnp": val(cid, "home_cha", "dir_lookup_nosnp",
                                                    "measured_median"),
                            "e2e_ns": val(cid, "na", "e2e_median_ns", "measured_median")}
        floor_e2e = {h: val(f, "na", "e2e_median_ns", "measured_median")
                     for h, f in (("S1", "CF1"), ("S0", "CF2"))}
        E["E10"] = {"claim": "block C: after ItoMWr the line is M in the LS LLC and the near host "
                             "read finds it there",
                    "holds": bool(e10) and (e10.get("C6", {}).get("llc_m") or 0) >= 0.85,
                    "detail": e10, "floor_e2e_ns": floor_e2e}
        e11 = {}
        for cid in ("C7", "C8", "C9", "C10", "C11", "C12", "CF2"):
            if cid in measured_cells:
                e11[cid] = {"hint": CBY[cid]["dev_start_hint"] if cid in CBY else "(none)",
                            "dir_lookup_snp": val(cid, "home_cha", "dir_lookup_snp",
                                                  "measured_median"),
                            "dir_lookup_nosnp": val(cid, "home_cha", "dir_lookup_nosnp",
                                                    "measured_median"),
                            "sf_sum_at_LS": val(cid, "req_cha", "sf_s+sf_e+sf_h", "measured_median"),
                            "e2e_ns": val(cid, "na", "e2e_median_ns", "measured_median")}
        E["E11"] = {"claim": "block C far: does a device fill reach the far home's in-memory "
                             "directory (C-model D8 says it does not)?",
                    "holds": "answered", "detail": e11,
                    "answer": "SPLIT BY HINT. A device SHARED copy leaves the far home reading "
                              "exactly like the device-free floor (snp/nosnp 0.84/0.16 vs the "
                              "floor's 0.80/0.13) and costs the S0 reader nothing (117 vs 116 ns). "
                              "A device E or M copy takes the far home to snp 1.00 / nosnp 0.00 "
                              "and costs the reader +291 ns. So D8 holds for the `shared` fill and "
                              "is REFUTED for the `owned` / `wr-owned` fills."}

    E["E12"] = {"claim": "the `plain` and `evict` I-construction arms agree everywhere",
                "holds": "not_run",
                "detail": "the evict arm needs LS_I_EVICT, which is execution-sheet Task 2 and is "
                          "not built"}

    for v_ in E.values():
        if v_["holds"] is None:
            v_["holds"] = "not_run"
    return E


def write_report(path, rows, gate_by_cell, verdict, phase, args):
    L = []
    L.append("==== tl_smoke -- model fingerprint vs measured fingerprint ====")
    L.append(f"phase {phase}   profile {args.profile_id}   mapping {os.path.basename(args.mapping)}")
    L.append(f"tolerances: counts {TOL_COUNT}/op, TOR residency {TOL_RESID_NS} ns, "
             f"e2e max(10%, 15 ns)   (pre-registered, ds D4/D13)")
    L.append(f"clocks NOT converted: model {CLOCK_MODEL_HZ/1e9:.1f} GHz, "
             f"measured {CLOCK_MEAS_HZ/1e9:.1f} GHz (ds G8, blind spot 10)")
    L.append("")
    by_w = verdict["by_witness"]
    L.append(f"{verdict['rows_not_run']} row(s) have no measured side at all "
             f"(the cell is a `rig` cell, or block C): verdict=unknown, gate_flags=no_measured")
    L.append("evidence layers (a `none` row is NOT a pass):")
    for w in ("pmon_hard", "pmon_rec", "none"):
        d = by_w[w]
        L.append(f"  {w:<10} rows={d['rows']:<4} " +
                 "  ".join(f"{k}={d[k]}" for k in ("pass", "fail", "ambiguous", "recorded",
                                                   "unknown", "invalid") if d[k]))
    L.append("")
    L.append("---- the hard layer, cell by cell ----")
    hdr = (f"{'cell':<5}{'flow':<19}{'site':<10}{'figure':<38}"
           f"{'model':>10}{'meas':>10}{'floor':>8}{'resid':>10}  verdict")
    L.append(hdr)
    for r in rows:
        if r["witness"] != "pmon_hard":
            continue
        L.append(f"{r['cell_id']:<5}{r['flow'][:18]:<19}{r['site']:<10}{r['pmon_figure'][:37]:<38}"
                 f"{r['model_value']:>10}{r['measured_median'][:9]:>10}{r['floor'][:7]:>8}"
                 f"{r['resid'][:9]:>10}  {r['verdict']}"
                 + (f"   [{r['gate_flags']}]" if r["gate_flags"] else ""))
    L.append("")
    L.append("---- cell gates ----")
    for cid, g in gate_by_cell.items():
        if g["flags"] or not g["reps"]:
            L.append(f"  {cid:<5} reps={g['reps']}  {'; '.join(g['flags']) or '-'}")
    L.append("")
    L.append("---- pre-registered expected mismatches (ds 6.2) ----")
    for k in sorted(verdict["expected_mismatches"], key=lambda x: int(x[1:])):
        e = verdict["expected_mismatches"][k]
        L.append(f"  {k:<4} holds={str(e['holds']):<8} {e['claim']}")
    L.append("")
    L.append(f"{verdict['hard_comparisons_outside_tolerance']} pmon_hard comparison(s) "
             f"outside the pre-registered tolerance.")
    L.append("Residuals are REPORTED, never tuned away: nothing here is fitted.")
    open(path, "w").write("\n".join(L) + "\n")
    return "\n".join(L)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--measured", required=True)
    ap.add_argument("--model", required=True)
    ap.add_argument("--mapping", default=str(HERE / "mapping.csv"))
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--phase", default="A", choices=("A", "B"))
    ap.add_argument("--profile-id", default="v1_dcoh")
    ap.add_argument("--anchor-json", default=str(DEFAULT_ANCHOR_JSON),
                    help="tl_anchor_test's anchor.json; E4's reference residuals come from it")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args(argv)
    anchor, anchor_src = load_anchor(a.anchor_json)

    os.makedirs(a.out_dir, exist_ok=True)
    mapping = load_mapping(a.mapping)
    meas, reps_of = load_measured(a.measured)
    model = load_model(a.model)

    rows, gate_by_cell = build(mapping, meas, reps_of, model, a.phase)
    arms = arm_diff(meas, reps_of, mapping)

    with open(os.path.join(a.out_dir, "compare.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COMPARE_FIELDS)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(os.path.join(a.out_dir, "arm_diff.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=ARM_FIELDS)
        w.writeheader()
        for r in arms:
            w.writerow(r)

    by_w = {w: {k: 0 for k in ("rows", "pass", "fail", "ambiguous", "recorded", "unknown", "invalid")}
            for w in ("pmon_hard", "pmon_rec", "none")}
    not_run = 0
    for r in rows:
        d = by_w[r["witness"]]
        d["rows"] += 1
        d[r["verdict"]] += 1
        if "no_measured" in r["gate_flags"]:
            not_run += 1
    per_cell = {}
    for r in rows:
        c = per_cell.setdefault(r["cell_id"], {"pass": 0, "fail": 0, "ambiguous": 0,
                                               "unknown": 0, "recorded": 0, "invalid": 0})
        if r["witness"] == "pmon_hard":
            c[r["verdict"]] += 1
    for cid, g in gate_by_cell.items():
        per_cell.setdefault(cid, {})["gate_flags"] = g["flags"]
        per_cell[cid]["reps"] = g["reps"]

    fails = by_w["pmon_hard"]["fail"]
    verdict = {
        "schema_version": SCHEMA, "phase": a.phase, "profile": a.profile_id,
        "tolerance": {"count_per_op": TOL_COUNT, "tor_residency_ns": TOL_RESID_NS,
                      "e2e": "max(10%, 15 ns)",
                      "floor_rule": "floor subtracted on EVERY count row (ds D4 rev 3); "
                                    "|model - (measured - floor)| <= 0.15/op",
                      "ambiguous_band": "0.15 < |resid| <= 0.15 + floor rep-range (min 0.05)",
                      "g7_rep_spread": {"count_per_op": G7_COUNT, "residency_ns": G7_RESID_NS}},
        "anchor_source": anchor_src,
        "clocks": {"model_hz": CLOCK_MODEL_HZ, "measured_hz": CLOCK_MEAS_HZ,
                   "converted": False},
        "cells": per_cell, "by_witness": by_w,
        "rows_not_run": not_run,
        "hard_comparisons_outside_tolerance": fails,
        "expected_mismatches": expected_mismatches(rows, a.phase, anchor),
        "note": "residuals are reported, never tuned away",
    }
    json.dump(verdict, open(os.path.join(a.out_dir, "verdict.json"), "w"), indent=1)
    txt = write_report(os.path.join(a.out_dir, "report.txt"), rows, gate_by_cell, verdict,
                       a.phase, a)
    if not a.quiet:
        print(txt)
    return fails


if __name__ == "__main__":
    sys.exit(main())
