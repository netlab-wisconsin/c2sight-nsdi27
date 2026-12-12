#!/usr/bin/env python3
"""extract_path24_rw - the ONE formal dram_rw_bwlat run -> path2/data, path4/data.

File:        doc/writing/plots/mod_imc/extract_path24_rw.py
Author:      Peichen Guo <pguo36@wisc.edu>
Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md (the authority)
Results doc: doc/opened_issues/dram_rw_bwlat/README.md

THE ONLY SCRIPT IN THIS FIGURE GROUP THAT READS log/.  The four plot scripts
read the frozen CSVs this writes and never open a run directory.

WHAT IT FREEZES.  One run -- log/dram_rw_bwlat/formal_20260901_041803 -- becomes
four files, one per (figure, traffic_dir) panel:

    path2/data/read_points.csv    IntraC-same IntraC-diff InterD-same InterD-diff
    path2/data/write_points.csv   (DRAM homed on socket 1)
    path4/data/read_points.csv    InterC-same InterC-diff InterCD-same InterCD-diff
    path4/data/write_points.csv   (DRAM homed on socket 0)

Each file is EXACTLY 4 line_ids x 7 rungs = 28 rows (ds section 7.3).  The rungs
are the parked rung plus the six common fractions 0.10 .. 0.95; the formal
ladder has NO unpaced rung, and a ladder cell that claimed one is a refusal, not
a row.

WHAT IT REFUSES.  Between 2026-08-31 and 2026-09-01 a DIFFERENT design ran under
this experiment's name: five lines per figure, HDM rows (LH-HDM / RH-HDM / D-HB)
on a soft x, device-generated pressure, a "mixed" iMC-placement arm.  That design
is WITHDRAWN (ds section 11).  Its runs stay on disk; not one of their numbers
may reach a caption or a results paragraph.  Two guards stand between them and
the figures:

  1. IDENTITY.  Every input row must carry `experiment` == "dram_rw_bwlat.p24.v3"
     and `rw_schema_version` >= 4.  The withdrawn design wrote NEITHER column, so
     it is refused on the absence of an identity it cannot forge, not on a
     version comparison it might win.
  2. VOCABULARY.  The withdrawn design's seven words are searched for in the
     input and in every file this script writes, and their absence is recorded in
     path24_provenance.json as a POSITIVE assertion -- a checked claim, not a
     silence.

ADMISSION.  A rep is admitted when its final gate mask is clean, where "final"
is the C probe's mask OR'd with the two join gates only a reducer can judge
(G_CHA_MATCH, G_PASS_MATCH).  This script does not re-derive them: it imports
`apply_reducer_gates` from the run's own reducer so the figure and
`analysis/gates.csv` can never disagree.  A RUNG is admitted when at least two
reps are (ds: a rung needs >= 2 admitted reps).  A rung below that is still
WRITTEN -- with `admitted=0` and a `reject_reason` naming the gates -- because a
rejected rung and a missing measurement are different facts and a silent gap
would read as the second.  A rung no rep passed gets EMPTY bandwidth and latency
fields, never 0: a counter that never opened must not look like a measured zero.

THE PARKED RUNG SITS AT x = 0 BY CONSTRUCTION.  It issues no pressure op, so its
measured net CAS is an ambient residual, not a delivered bandwidth.  The residual
is < 0.01 GB/s on all sixteen parked rungs of this run and the maximum is
recorded in the provenance file, so the zeroing stays auditable.

Usage:
    python3 doc/writing/plots/mod_imc/extract_path24_rw.py
    python3 .../extract_path24_rw.py --runs-root /some/other/log/dram_rw_bwlat
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import importlib.util
import json
import os
import statistics as st
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
# HERE is doc/writing/plots/mod_imc -> four levels up is the repo root.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(HERE))))

# THE ONE RUN.  361 cells, 332/336 ladder cells admitted, 24/24 calib, run gates
# 0x0000.  There is no second run and no merge: the withdrawn design's forty
# runs are the reason this constant is a constant and not a flag.
RUN_ID = "formal_20260901_041803"

EXPERIMENT_ID = "dram_rw_bwlat.p24.v3"
RW_SCHEMA_MIN = 4
DS_PATH = "doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md"
RESULTS_DOC = "doc/opened_issues/dram_rw_bwlat/README.md"
REDUCER = "python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py"

# The four panels, and the four line_ids each one is allowed to carry, in legend
# order (host path first, same before diff).  Mirrors rw_line_id() in rw_plan.c
# and FIG_LINES in the reducer -- if those two ever disagree with this table the
# extractor stops rather than draws.
FIG_LINES = {
    ("path2", "read"):  ["IntraC-same", "IntraC-diff", "InterD-same", "InterD-diff"],
    ("path2", "write"): ["IntraC-same", "IntraC-diff", "InterD-same", "InterD-diff"],
    ("path4", "read"):  ["InterC-same", "InterC-diff", "InterCD-same", "InterCD-diff"],
    ("path4", "write"): ["InterC-same", "InterC-diff", "InterCD-same", "InterCD-diff"],
}
# The formal ladder, in x order.  parked first, then the six common fractions.
RUNGS = ["parked", "0.10", "0.25", "0.50", "0.70", "0.85", "0.95"]
MIN_ADMITTED_REPS = 2

# The withdrawn design's vocabulary.  Every one of these words is searched for,
# and its absence asserted, in the input and in all four frozen CSVs.
# `LS-HDM` / `RS-HDM` are the 2026-09-05 socket-rename spellings of `LH-HDM` /
# `RH-HDM`.  Both spellings stay on the list: a guard that covers the old name
# and the new one cannot be defeated by a re-label.
WITHDRAWN_TOKENS = ["LH-HDM", "RH-HDM", "LS-HDM", "RS-HDM", "D-HB", "d_hdm_hb",
                    "mixed", "soft_ops", "imc_placement"]

OUT_COLS = [
    "figure", "traffic_dir", "probe_path", "imc_rel", "line_id", "paper_label",
    "rung_kind", "rate_level", "n_reps", "n_admitted", "admitted",
    "bw_med_gbps", "bw_lo_gbps", "bw_hi_gbps",
    "dlat_med_ns", "dlat_lo_ns", "dlat_hi_ns",
    "opposite_med_gbps", "solo_med_ns", "loaded_med_ns",
    "x_witness", "cha_witness", "reject_reason", "source_run", "source_cell_ids",
]
# The columns that must be EMPTY, never 0, when no rep was admitted.
STAT_COLS = ["bw_med_gbps", "bw_lo_gbps", "bw_hi_gbps",
             "dlat_med_ns", "dlat_lo_ns", "dlat_hi_ns",
             "opposite_med_gbps", "solo_med_ns", "loaded_med_ns"]


def die(msg):
    sys.exit("extract_path24_rw: " + msg)


def load_reducer():
    """Import the run's own reducer for its two join gates.

    Not a copy: G_CHA_MATCH and G_PASS_MATCH decide which reps the figure draws,
    and a second implementation of them here would be a second answer."""
    path = os.path.join(REPO, REDUCER)
    if not os.path.exists(path):
        die("cannot find the reducer at %s -- the join gates live there and "
            "this script will not re-derive them" % REDUCER)
    spec = importlib.util.spec_from_file_location("reduce_dram_rw_bwlat", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    for name in ("apply_reducer_gates", "gate_names", "fnum",
                 "phase_of", "pass_of"):
        if not hasattr(mod, name):
            die("%s has no %s() -- the reducer changed shape" % (REDUCER, name))
    return mod


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def refuse_identity(path, why):
    die(
        "REFUSED %s\n"
        "  %s\n"
        "  This extractor reads ONLY `experiment` == %r with "
        "`rw_schema_version` >= %d.\n"
        "  A file carrying NEITHER identity column is from the WITHDRAWN "
        "2026-08-31 design: five lines per figure, HDM rows (LH-HDM / RH-HDM / "
        "D-HB) on a soft x, device-generated pressure, a \"mixed\" "
        "iMC-placement arm.\n"
        "  That design is withdrawn (%s section 11). Its runs stay on disk "
        "with their provenance marked and none of their numbers may enter a "
        "new figure, caption or results paragraph."
        % (path, why, EXPERIMENT_ID, RW_SCHEMA_MIN, DS_PATH)
    )


def check_identity(path, rows):
    """Every row, not just the header row -- a merged file would pass a
    head-only check while carrying withdrawn cells in its tail."""
    if not rows:
        refuse_identity(path, "the file has no rows")
    if "experiment" not in rows[0]:
        refuse_identity(path, "no `experiment` column")
    if "rw_schema_version" not in rows[0]:
        refuse_identity(path, "no `rw_schema_version` column")
    exps = sorted({(r.get("experiment") or "") for r in rows})
    if exps != [EXPERIMENT_ID]:
        refuse_identity(path, "experiment is %s, not %r"
                        % (", ".join(repr(e) for e in exps), EXPERIMENT_ID))
    vers = sorted({(r.get("rw_schema_version") or "").strip() for r in rows})
    for v in vers:
        try:
            n = int(v)
        except ValueError:
            refuse_identity(path, "rw_schema_version is %r, not an integer" % v)
        if n < RW_SCHEMA_MIN:
            refuse_identity(path, "rw_schema_version %d < %d" % (n, RW_SCHEMA_MIN))
    return EXPERIMENT_ID, int(vers[0])


def scan_tokens(path):
    """Which withdrawn words the file's raw text contains. Case-insensitive:
    the point is to catch the vocabulary, not one spelling of it."""
    blob = open(path, "r", errors="replace").read().lower()
    return sorted(t for t in WITHDRAWN_TOKENS if t.lower() in blob)


def rung_kind(level):
    if level == "parked":
        return "parked"
    if level == "unpaced":
        die("a ladder cell carries rate_level=unpaced. The formal ladder is "
            "parked + six fractions (ds section 3.1); an unpaced ladder rung "
            "is a run from a different plan.")
    if level not in RUNGS:
        die("unknown ladder rate_level %r -- expected one of %s"
            % (level, ", ".join(RUNGS)))
    return "common"


def med_lo_hi(vals):
    """median, min, max over the values that are not NaN. Returns (None,)*3 when
    nothing is left -- the caller writes EMPTY fields, never 0."""
    keep = [v for v in vals if v == v]
    if not keep:
        return None, None, None
    keep.sort()
    return round(st.median(keep), 4), round(keep[0], 4), round(keep[-1], 4)


def reduce_panel(cells, red, figure, direction, run_id):
    """The ladder cells of ONE panel -> 28 rows, in legend then x order."""
    want_lines = FIG_LINES[(figure, direction)]

    groups = {}
    for c in cells:
        groups.setdefault((c["line_id"], c["rate_level"]), []).append(c)

    saw_lines = sorted({c["line_id"] for c in cells})
    if saw_lines != sorted(want_lines):
        die("%s_%s carries line_ids %s; this figure's four lines are %s "
            "(ds section 3.1 -- the legend allows exactly these names)"
            % (figure, direction, saw_lines, sorted(want_lines)))

    out = []
    for line_id in want_lines:
        for level in RUNGS:
            reps = groups.get((line_id, level))
            if not reps:
                die("%s_%s %s has no cell at rung %s -- a panel must be a full "
                    "4 x 7 grid" % (figure, direction, line_id, level))
            ok = [c for c in reps if c["_final_mask"] == 0]
            # Statistics come from the ADMITTED reps only. A rung nobody passed
            # reports no number at all rather than a number nobody vouches for.
            bw = [0.0 if level == "parked" else red.fnum(c["pressure_dram_gbps"])
                  for c in ok]
            dl = [red.fnum(c["delta_latency_ns"]) for c in ok]
            opp = [red.fnum(c.get("opposite_gbps", "")) for c in ok]
            solo = [red.fnum(c["solo_interp_ns"]) for c in ok]
            load = [red.fnum(c["loaded_latency_ns"]) for c in ok]

            bw_m, bw_l, bw_h = med_lo_hi(bw)
            dl_m, dl_l, dl_h = med_lo_hi(dl)
            opp_m = med_lo_hi(opp)[0]
            solo_m = med_lo_hi(solo)[0]
            load_m = med_lo_hi(load)[0]

            failed = sorted({red.gate_names(c["_final_mask"])
                             for c in reps if c["_final_mask"]} - {""})
            reason = ""
            if len(ok) < MIN_ADMITTED_REPS:
                reason = ("n_admitted=%d < %d" % (len(ok), MIN_ADMITTED_REPS))
                if failed:
                    reason += "; failed reps: " + ",".join(failed)

            wit = sorted({c.get("x_witness", "") for c in reps})
            cwit = sorted({c.get("cha_witness", "") for c in reps})
            if len(wit) != 1 or len(cwit) != 1:
                die("%s_%s %s %s: the reps disagree on their witness "
                    "(x_witness=%s cha_witness=%s)"
                    % (figure, direction, line_id, level, wit, cwit))

            paths = {c["probe_path"] for c in reps}
            rels = {c["imc_rel"] for c in reps}
            if len(paths) != 1 or len(rels) != 1:
                die("%s_%s %s %s: the reps disagree on path/rel (%s / %s)"
                    % (figure, direction, line_id, level, paths, rels))

            row = {
                "figure": figure,
                "traffic_dir": direction,
                "probe_path": paths.pop(),
                "imc_rel": rels.pop(),
                "line_id": line_id,
                # The paper label IS the line_id: one vocabulary for prose,
                # code, CSV columns and figure legend (CLAUDE.md, ds section 2).
                "paper_label": line_id,
                "rung_kind": rung_kind(level),
                "rate_level": level,
                "n_reps": len(reps),
                "n_admitted": len(ok),
                "admitted": 1 if len(ok) >= MIN_ADMITTED_REPS else 0,
                "bw_med_gbps": bw_m, "bw_lo_gbps": bw_l, "bw_hi_gbps": bw_h,
                "dlat_med_ns": dl_m, "dlat_lo_ns": dl_l, "dlat_hi_ns": dl_h,
                "opposite_med_gbps": opp_m,
                "solo_med_ns": solo_m,
                "loaded_med_ns": load_m,
                "x_witness": wit[0],
                "cha_witness": cwit[0],
                "reject_reason": reason,
                "source_run": run_id,
                "source_cell_ids": " ".join(sorted(c["logical_cell_id"]
                                                   for c in reps)),
            }
            for k in STAT_COLS:
                if row[k] is None:
                    row[k] = ""       # EMPTY, never 0
            out.append(row)
    return out


def git_sha():
    try:
        return subprocess.check_output(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            text=True).strip()
    except Exception:
        return "unknown"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--runs-root",
                    default=os.path.join(REPO, "log", "dram_rw_bwlat"),
                    help="parent of %s (the run id itself is not a flag)" % RUN_ID)
    a = ap.parse_args()

    red = load_reducer()
    run_dir = os.path.join(a.runs_root, RUN_ID)
    csv_path = os.path.join(run_dir, "result.csv")
    man_path = os.path.join(run_dir, "manifest.json")
    if not os.path.exists(csv_path):
        die("missing %s" % csv_path)
    if not os.path.exists(man_path):
        die("missing %s -- the provenance record needs its sha256" % man_path)

    with open(csv_path, newline="") as f:
        rows = list(csv.DictReader(f))
    exp_id, ver = check_identity(csv_path, rows)

    in_tokens = scan_tokens(csv_path)
    if in_tokens:
        die("REFUSED %s: it carries the withdrawn design's vocabulary %s "
            "(%s section 11)" % (csv_path, ", ".join(in_tokens), DS_PATH))

    # The final mask = the C probe's gates OR the reducer's two join gates.
    extra = red.apply_reducer_gates(rows)
    for r in rows:
        r["_final_mask"] = int(r["gate_mask"], 16) | extra[id(r)]

    ladder = [r for r in rows
              if red.phase_of(r["pass_id"]) == "ladder"
              and red.pass_of(r["pass_id"]) == "base"]
    if not ladder:
        die("%s has no ladder.base cell" % csv_path)

    manifest = json.load(open(man_path))
    # The residual the zeroing hides. Reported twice: over the ADMITTED parked
    # reps (the ones that actually reach a figure) and over all of them, because
    # the largest residual in this run belongs to the rep G_IDLE threw out.
    def _resid(cells):
        vals = [abs(red.fnum(c["pressure_dram_gbps"])) for c in cells]
        vals = [v for v in vals if v == v]   # v == v drops an empty field's NaN
        return round(max(vals), 6) if vals else None
    parked = [r for r in ladder if r["rate_level"] == "parked"]

    prov = {
        "extractor": "doc/writing/plots/mod_imc/extract_path24_rw.py",
        "extractor_git_sha": git_sha(),
        "design_spec": DS_PATH,
        "results_doc": RESULTS_DOC,
        "reducer": REDUCER,
        "frozen_schema_version": 1,
        "source": {
            "run_id": RUN_ID,
            "run_dir": os.path.relpath(run_dir, REPO),
            "label": manifest.get("label", ""),
            "result_csv": os.path.relpath(csv_path, REPO),
            "result_csv_sha256": sha256(csv_path),
            "manifest_json": os.path.relpath(man_path, REPO),
            "manifest_json_sha256": sha256(man_path),
            "experiment": exp_id,
            "rw_schema_version": ver,
            "db_schema_version": manifest.get("db_schema_version"),
            "mapping_epoch": manifest.get("mapping_epoch"),
            "addr_map_sha": manifest.get("addr_map_sha"),
            "imc_model_id": manifest.get("imc_model_id"),
            "boot_id": manifest.get("boot_id"),
            "git_sha": manifest.get("git_sha"),
            "kernel_id": manifest.get("kernel_id"),
            "cpu_model": manifest.get("cpu_model"),
            "snc_mode": manifest.get("snc_mode"),
            "msr_1a4_before_run": manifest.get("msr_1a4_before_run"),
            "cells_total": len(rows),
            "ladder_base_cells": len(ladder),
            "ladder_base_admitted": sum(1 for r in ladder
                                        if r["_final_mask"] == 0),
        },
        "rungs": RUNGS,
        "min_admitted_reps": MIN_ADMITTED_REPS,
        "parked_rung_x_is_zero_by_construction": {
            "reason": ("a parked cell issues no pressure op, so its net CAS is "
                       "an ambient residual and not a delivered bandwidth"),
            "max_abs_residual_gbps_admitted": _resid(
                [r for r in parked if r["_final_mask"] == 0]),
            "max_abs_residual_gbps_all_reps": _resid(parked),
            "note": ("the all-reps figure includes the reps the gates rejected; "
                     "a large ambient residual on a parked cell is what G_IDLE "
                     "exists to catch, so it is expected to be the larger of "
                     "the two"),
        },
        "figures": {},
        "withdrawn_design_absent": {},
    }

    frozen = []
    for (figure, direction), want in sorted(FIG_LINES.items()):
        cells = [r for r in ladder if r["figure"] == figure
                 and r["traffic_dir"] == direction]
        if not cells:
            die("no ladder.base cell for %s_%s" % (figure, direction))
        recs = reduce_panel(cells, red, figure, direction, RUN_ID)
        if len(recs) != len(want) * len(RUNGS):
            die("%s_%s produced %d rows, not %d x %d = %d (ds section 7.3)"
                % (figure, direction, len(recs), len(want), len(RUNGS),
                   len(want) * len(RUNGS)))

        outdir = os.path.join(HERE, figure, "data")
        os.makedirs(outdir, exist_ok=True)
        out = os.path.join(outdir, "%s_points.csv" % direction)
        with open(out, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=OUT_COLS)
            w.writeheader()
            for r in recs:
                w.writerow({k: r[k] for k in OUT_COLS})
        frozen.append(out)

        n_ok = sum(r["admitted"] for r in recs)
        prov["figures"]["%s_%s" % (figure, direction)] = {
            "file": os.path.relpath(out, REPO),
            "sha256": sha256(out),
            "line_ids": want,
            "n_lines": len(want),
            "n_rungs": len(RUNGS),
            "rows": len(recs),
            "rows_admitted": n_ok,
            "x_witness": sorted({r["x_witness"] for r in recs}),
            "cha_witness": sorted({r["cha_witness"] for r in recs}),
            "source_cells": len(cells),
            "source_cells_admitted": sum(1 for c in cells
                                         if c["_final_mask"] == 0),
        }
        print("%-6s %-5s  %2d rows (%d admitted), 4 lines x 7 rungs -> %s"
              % (figure, direction, len(recs), n_ok, os.path.relpath(out, REPO)))

    # THE POSITIVE ASSERTION (ds section 7.3). Not "we did not write those
    # words" -- "we looked for each of them, in the input and in all four
    # frozen files, and here is the result".
    per_token = {}
    for t in WITHDRAWN_TOKENS:
        hits = [os.path.relpath(p, REPO) for p in frozen if t in scan_tokens(p)]
        per_token[t] = {"in_source_result_csv": t in in_tokens,
                        "in_frozen_csvs": hits, "present": bool(hits) or t in in_tokens}
    if any(v["present"] for v in per_token.values()):
        die("a withdrawn word reached a frozen CSV: %s"
            % sorted(t for t, v in per_token.items() if v["present"]))
    prov["withdrawn_design_absent"] = {
        "withdrawn_design": ("2026-08-31 five-line design: HDM rows LH-HDM / "
                             "RH-HDM / D-HB on a soft x, device-generated "
                             "pressure, same-path pressure, a \"mixed\" "
                             "iMC-placement arm"),
        "authority": DS_PATH + " section 11",
        "checked_tokens": WITHDRAWN_TOKENS,
        "checked_files": ([os.path.relpath(csv_path, REPO)]
                          + [os.path.relpath(p, REPO) for p in frozen]),
        "any_present": False,
        "per_token": per_token,
        "checked_by": ("scan_tokens() reads each file's raw text "
                       "case-insensitively; the extractor exits non-zero on a "
                       "hit, so this record can only be written when every "
                       "token is absent"),
        "identity_guard": ("every input row carries experiment == %r and "
                           "rw_schema_version >= %d; the withdrawn design wrote "
                           "neither column" % (EXPERIMENT_ID, RW_SCHEMA_MIN)),
    }

    # THE FIGURE-GROUP ROOT, NOT data/. doc/writing/plots/mod_imc/data/ is the
    # 2026-08-28 campaign's frozen directory and tests/unit/
    # test_dram_bwlat_frozen_data.py pins its sha256s.
    out = os.path.join(HERE, "path24_provenance.json")
    with open(out, "w") as f:
        json.dump(prov, f, indent=2)
        f.write("\n")
    print("provenance -> %s" % os.path.relpath(out, REPO))
    return 0


if __name__ == "__main__":
    sys.exit(main())
