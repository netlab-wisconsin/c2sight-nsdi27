"""Plan a one-field Table 1 comparison from the CXL demand matrix."""
import argparse
import csv
import tempfile
import importlib.util
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DRIVER = Path("python/experiments/cxl_corner_pmon_refresh")
DEFAULT_PAIR = ("S1.S0_M.CXL_R-nc", "S1.S0_E.CXL_R-nc")
# Offline descriptions of the two ccr_state_build branches with flush_first=1.
# The main demand matrix uses the dram construction for M.
PLANS = {
    "M": ("remote_m dram", ["FLUSH", "REMOTE_STORE"]),
    "E": ("clean_e", ["FLUSH", "SOURCE_LOAD"]),
}


def _load(path):
    spec = importlib.util.spec_from_file_location(path.stem, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


matrix = _load(DRIVER / "matrix.py")
reducer = _load(DRIVER / "reduce.py")
projection = _load(Path("artifact/project_query.py"))
RAW = ROOT / "artifact/raw"


def _catalog():
    cells = matrix.demand_cells()
    coverage = matrix.coverage_rows()
    if len(cells) != 84 or len(coverage) != len(cells):
        raise ValueError("Expected 84 demand cells and 84 coverage rows")
    catalog = {}
    for cell, row in zip(cells, coverage):
        name = cell["corner"]
        if name in catalog or any(str(cell[k]) != row[k] for k in
                                  ("corner", "home", "holder", "state", "opcode", "path", "phase")):
            raise ValueError(f"Duplicate corner or inconsistent coverage for {name}")
        catalog[name] = (cell, row)
    return catalog


def _arm(catalog, name):
    if name not in catalog:
        raise ValueError(f"Unknown CXL demand corner {name!r}")
    cell, row = catalog[name]
    if cell["state"] not in PLANS or cell["home"] == cell["holder"]:
        raise ValueError(f"Expected an M or E holder on the socket opposite home for {name}")
    plan, steps = PLANS[cell["state"]]
    return {
        "cell_id": cell["cell_id"],
        "corner": name,
        "path": cell["path"],
        "phase": cell["phase"],
        "fields": {
            "home": cell["home"], "holder": cell["holder"], "state": cell["state"],
            "requester": "CXL", "operation": cell["opcode"],
        },
        "construction": plan,
        "steps": list(steps),
        "coverage_metadata": {
            "historical_source": row["historical_source"],
            "recent_coverage": row["recent_coverage"],
            "recent_sources": row["recent_sources"].split(";") if row["recent_sources"] else [],
            "missing_evidence": row["missing_evidence"].split(";"),
        },
    }


def replay(raw, catalog):
    """Validate the full projection before the reducer indexes triples by arm."""
    source = json.loads((raw / "query_source.json").read_text())
    historical = source["historical_summary"]
    if (source["fixed"] != projection.FIXED or source["pool_id"] != projection.POOL
            or set(historical) != set(projection.CELLS)):
        raise ValueError("Unexpected query capture metadata")
    remaining = {(cell, str(block), str(pair), arm)
                 for cell in projection.CELLS for block in range(5) for pair in range(30)
                 for arm in ("idle_before", "work", "idle_after")}
    fixed = dict(projection.FIXED, pool_id=projection.POOL)
    with tempfile.TemporaryDirectory() as directory:
        run = Path(directory)
        with (raw / "query_windows.csv").open(newline="") as stream, (run / "windows.csv").open("w", newline="") as out:
            reader = csv.DictReader(stream)
            if reader.fieldnames != projection.FIELDS:
                raise ValueError("Invalid query window columns")
            writer = csv.DictWriter(out, fieldnames=[*fixed, *projection.FIELDS])
            writer.writeheader()
            for row in reader:
                key = tuple(row[k] for k in ("cell_id", "block", "pair_id", "arm"))
                if key not in remaining:
                    raise ValueError(f"Duplicate or unexpected window {key}")
                remaining.remove(key)
                completed = "16" if row["arm"] == "work" else "0"
                if (None in row or row["gate_flags"] != "ok" or row["available"] != "1"
                        or row["io_ok"] != "1" or row["n_planned"] != "16"
                        or row["n_completed"] != completed or not row["raw_count"].isdigit()
                        or not row["window_ns"].isdigit() or int(row["window_ns"]) == 0):
                    raise ValueError(f"Invalid capture window {key}")
                writer.writerow(fixed | row)
        if remaining:
            raise ValueError(f"Missing {len(remaining)} query windows")
        rows, _ = reducer.reduce_run(run)
        groups, _ = reducer.load_windows(run / "windows.csv")
    names = {cell["cell_id"]: name for name, (cell, _) in catalog.items()}
    results = {}
    for row in rows:
        cell = row["cell_id"]
        row["corner"] = names[cell]
        old = historical[cell]
        for key in projection.SUMMARY:
            if key != "quotable" and str(row[key]) != old[key]:
                raise ValueError(f"Historical summary mismatch for {cell} {key}")
        blocks = groups[cell, "dir", "S1", "cha", "15", "dir_lookup_snp", "op"]
        row["unmatched_pairs"] = sum(not reducer.pair_net(pair)[3]
                                     for block in blocks.values() for pair in block.values())
        if not row["unmatched_pairs"] or "G_WINDOW_NULL" not in row["gate_flags"] or row["quotable"]:
            raise ValueError(f"Expected window rejection for {cell}")
        row["historical_quotable"] = int(old["quotable"])
        row["admission"] = "rejected"
        results[cell] = row
    if set(results) != set(projection.CELLS):
        raise ValueError("Incomplete reduced query capture")
    return results


def analyze(left=DEFAULT_PAIR[0], right=DEFAULT_PAIR[1]):
    """Return a deterministic offline plan. No collector or native binary runs."""
    catalog = _catalog()
    arms = [_arm(catalog, name) for name in (left, right)]
    a, b = (arm["fields"] for arm in arms)
    changes = [k for k in a if a[k] != b[k]]
    if len(changes) != 1:
        raise ValueError(f"Expected exactly one changed field, got {changes}")
    covered = all(arm["cell_id"] in projection.CELLS for arm in arms)
    if covered:
        results = replay(RAW, catalog)
        for arm in arms:
            arm["measurement"] = results[arm["cell_id"]]
    return {
        "status": "planned",
        "changed_field": changes[0],
        "fixed_fields": {k: v for k, v in a.items() if k != changes[0]},
        "matrix": arms,
        "measurement_status": "rejected" if covered else "missing_data",
        "reason": ("Window durations fail G_WINDOW_NULL. No admitted contrast."
                   if covered else "No paired PMON refresh windows are supplied for this query."),
        "sources": {
            "reducer": (DRIVER / "reduce.py").as_posix(),
            "windows": "artifact/raw/query_windows.csv",
            "provenance": "artifact/raw/query_source.json",
            "generator": (DRIVER / "matrix.py").as_posix(),
            "coverage": (DRIVER / "coverage.csv").as_posix(),
            "construction": "src/experiments/cxl_corner_pmon_refresh/ccr_state.c",
            "plan_reference": "src/coherence/line_state.c",
        },
    }


def check_c(report):
    """Compare the selected descriptions with the pure C planner's test output."""
    helper = ROOT / "bin/line_state_plan_test"
    if not helper.is_file():
        raise ValueError("Build the C planner check with make bin/line_state_plan_test")
    output = subprocess.check_output([helper], text=True, cwd=ROOT)
    lines = [line.split() for line in output.splitlines()]
    for arm in report["matrix"]:
        expected = arm["construction"].split() + arm["steps"]
        if lines.count(expected) != 1:
            raise ValueError(f"C plan mismatch for {arm['corner']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--pair", nargs=2, default=DEFAULT_PAIR, metavar=("LEFT", "RIGHT"),
                        help="Two remote-holder M/E demand corners differing in one field")
    parser.add_argument("--check-c", action="store_true", help="Compare with bin/line_state_plan_test")
    args = parser.parse_args()
    try:
        report = analyze(*args.pair)
        if args.check_c:
            check_c(report)
            report["c_plan_check"] = "passed"
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
