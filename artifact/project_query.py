"""Extract the four Phase C CHA cells from the research log, read-only."""
import argparse
import csv
import hashlib
import json
from pathlib import Path

CELLS = ("D019", "D020", "D025", "D026")
FIXED = dict(schema_version="1", pass_id="dir", socket="S1", pmu="cha", box="15",
             event="dir_lookup_snp", segment="op", construction_id="m=dram;i=plain;s=two_core;v1")
FIELDS = "cell_id block pair_id arm raw_count window_ns n_planned n_completed available io_ok gate_flags".split()
POOL = "LS_cha15_box0"
SUMMARY = "corner n_blocks n_pairs n_completed work_per_op idle_per_op net_mean ci95_lo ci95_hi epsilon status gate_flags quotable".split()


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def project(src, dest):
    prefixes = tuple(f"1,{cell},".encode() for cell in CELLS)
    rows, pools, references = [], set(), {}
    with (src / "windows.csv").open("rb") as stream:
        keys = next(stream).decode().strip().split(",")
        for line in stream:
            if not line.startswith(prefixes) or b",S1,cha,15,dir_lookup_snp," not in line:
                continue
            row = dict(zip(keys, next(csv.reader([line.decode()])), strict=True))
            if row["pass_id"] != "dir" or row["segment"] != "op":
                continue
            if any(row[k] != v for k, v in FIXED.items()):
                raise ValueError("Unexpected construction")
            pools.add(row["pool_id"])
            rows.append({k: row[k] for k in FIELDS})
    if len(pools) != 1 or not next(iter(pools)).startswith(POOL + "_") or len(rows) != 1800:
        raise ValueError("Expected one pool and 1800 windows")
    with (src / "summary.csv").open(newline="") as stream:
        for row in csv.DictReader(stream):
            cell = row["cell_id"]
            if cell in CELLS and (row["metric"], row["socket"], row["box"], row["segment"],
                                  row["raw_source"]) == ("cha.dir_lookup_snp", "S1", "15", "op", "windows.csv:dir"):
                if cell in references or row["pool_id"] not in pools or row["construction_id"] != FIXED["construction_id"]:
                    raise ValueError("Inconsistent historical summary")
                references[cell] = {k: row[k] for k in SUMMARY}
    if set(references) != set(CELLS):
        raise ValueError("Missing historical summary")
    source = dict(campaign="cxl_corner_pmon_refresh/C_20260908/phaseC",
                  manifest_git_sha=json.loads((src / "manifest.json").read_text())["git_sha"],
                  projected_by="artifact/project_query.py", fixed=FIXED, pool_id=POOL,
                  source_sha256={f: sha(src / f) for f in ("manifest.json", "windows.csv", "summary.csv")},
                  historical_summary=references)
    dest.mkdir(parents=True, exist_ok=True)
    with (dest / "query_windows.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=FIELDS, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
    (dest / "query_source.json").write_text(json.dumps(source, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    project(args.source, args.destination)
