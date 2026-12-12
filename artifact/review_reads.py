"""Validate the operator's 24-cell read run without opening a device."""
import argparse
import csv
import json
import re
from pathlib import Path
import sys

from device import OPS, reduce_reads
from project_device import FIELDS

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))
from experiments.device_op_saturation import plan, run_device_op_saturation as driver


def public_counters(raw):
    """Keep only inputs to the read admission gates and rate calculation."""
    keys = """err bstat_ok bstat_ops_done bstat_p1_ar_fire bstat_p0_ar_fire
              bstat_p0 hugetlb node target_hdm d2h_bypass src_placed_frac src_placed
              imc_bracket imc_passes host_flush_post hw_s rep_wall_s""".split()
    notes = driver.notes_dict(raw)
    fields = {k: raw[k] for k in ("issued_ops", "completed_ops")}
    keep = {k: notes[k] for k in keys if k in notes}
    for value in [*fields.values(), *keep.values()]:
        if value not in ("engaged", "work", "per_pass", "ok", "skipped") and not re.fullmatch(
                r"[0-9]+(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?", value):
            raise ValueError("Unexpected raw field format")
    fields["notes"] = ";".join(f"{k}={v}" for k, v in keep.items())
    return fields


def write_csv(path, rows):
    with path.open("x", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def check_run(folder, export=None):
    manifest = json.loads((folder / "manifest.json").read_text())
    cells = [plan.complete_cell(c) for c in plan.cells("review")]
    if (manifest["phase"] != "review" or manifest["status"] != "complete"
            or manifest["cells"] != cells or manifest["reduction"] != {
                "cells": 24, "valid": 24, "groups_with_three_valid_reps": 8}):
        raise ValueError("Incomplete or different review campaign")
    restored = manifest["uncore_restore"]
    if (manifest["prefetch_restore_mismatches"] != {} or manifest["bmc_unchanged"] is not True
            or set(restored) != {"0", "32"} or not all(
                r["ok"] is True and r["expected"] == r["current"] for r in restored.values())):
        raise ValueError("Restoration or management log check failed")
    with (folder / "result.csv").open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    if len(rows) != len(cells):
        raise ValueError("Missing or extra measurement")
    sanitized = []
    for cell, row in zip(cells, rows):
        key = cell["case_id"]
        record = json.loads((folder / "raw" / (key + ".json")).read_text())
        if record["cell"] != cell or row["phase"] != "paths" or record["ready"] is not True:
            raise ValueError(f"Unexpected record {key}")
        with (folder / "raw" / (key + ".csv")).open(newline="") as stream:
            raw, = csv.DictReader(stream)
        reduced = driver.reduce_cell(cell, raw, record["rc"], record["ready"], "", "", "")
        if any(str(reduced[k]) != row[k] for k in FIELDS):
            raise ValueError(f"Raw measurement and ledger disagree for {key}")
        if export is not None:
            sanitized.append((cell, public_counters(raw)))
    report = summarize(rows)
    if export is not None:
        # Use fixed field lists. No raw paths, argv, private log text or BMC records.
        public = {k: manifest[k] for k in ("phase", "status", "cells", "reduction",
                                          "prefetch_restore_mismatches", "bmc_unchanged")}
        public["uncore_restore"] = {}
        for cpu, state in restored.items():
            if not re.fullmatch("[0-9a-fA-F]{1,16}", state["expected"]):
                raise ValueError("Unexpected uncore value")
            public["uncore_restore"][cpu] = {k: state[k] for k in ("expected", "current", "ok")}
        export.mkdir(mode=0o700, exist_ok=False)
        (export / "raw").mkdir()
        (export / "manifest.json").write_text(json.dumps(public, indent=2) + "\n")
        write_csv(export / "result.csv", [{k: r[k] for k in ["phase", *FIELDS]} for r in rows])
        for cell, raw in sanitized:
            stem = export / "raw" / cell["case_id"]
            Path(str(stem) + ".json").write_text(json.dumps(dict(cell=cell, rc=0, ready=True)) + "\n")
            write_csv(Path(str(stem) + ".csv"), [raw])
        if check_run(export) != report:
            raise ValueError("Handoff comparison failed")
    return report


def summarize(rows):
    points = reduce_reads(rows)
    results = {}
    for path, _, placement in points:
        rates = {label: points[path, op, placement]["gbs_median"]
                 for op, (_, label) in OPS.items()}
        results[f"{path}/{placement}"] = {
            **rates, "RdCurr_minus_RdShared": rates["RdCurr"] - rates["RdShared"]}
    return {"unit": "GB/s", "cells": len(rows), "comparisons": results}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="Completed review run directory")
    parser.add_argument("--export", type=Path, help="write a verified reviewer copy to a new directory")
    args = parser.parse_args()
    try:
        print(json.dumps(check_run(args.run, args.export), indent=2, allow_nan=False))
    except (OSError, KeyError, TypeError, ValueError) as error:
        sys.exit(f"Cannot accept this measurement. {error}")
