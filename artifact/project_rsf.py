"""Maintainer-only projection of Figure 11 primary passes."""
import csv
import hashlib
import json
import sys
from pathlib import Path

RUNS = {
    "fixed": ("sweepF_read_20260911_084347_r128", "bea617c3", 616),
    "formal": ("sweepBR_read_20260829_195738_br_formal", "0871d9b7", 360),
    "pilot": ("sweepBR_read_20260830_043753_br16", "d45521aa", 10),
    "cal": ("sweepBR_read_20260830_044126_br16cal", "d45521aa", 20),
    "mean": ("sweepBR_read_20260830_060517_br16mean", "e5ea9bc2", 54),
}
COMMON = """schema_version logical_cell_id pass_id phase mode rep path_id ws_display_mb
gate_mask uniform_perf_admitted""".split()
FIXED = """target_ops_s uniform_progress_mops raw_aggregate_mops uniform_rate_bin_cv
rate_bin_cv sample_p50_ns uniform_progress_line_gbps""".split()
CAL = "uniform_progress_mops pool_split slow_worker_count".split()
LOAD = """queue_arm queue_load_admitted unpaced target_fraction own_ceiling_mops
achieved_fraction achieved_line_gbps sample_p50_ns sample_p95_ns load_saturated""".split()


def fields(tag):
    if tag == "fixed":
        return COMMON + FIXED
    return COMMON + CAL + (LOAD if tag in ("formal", "mean") else [])


def project(source, target):
    target.mkdir(parents=True, exist_ok=True)
    provenance = {}
    for tag, (name, sha, count) in RUNS.items():
        run = source / name
        manifest = json.loads((run / "manifest.json").read_text())
        with (run / "result.csv").open(newline="") as f:
            rows = [r for r in csv.DictReader(f) if r["pass_id"] == "primary"]
        schema = 6 if tag == "fixed" else 4
        if (manifest["git_sha"] != sha or manifest["schema_version"] != schema
                or len(rows) != count or any(r["git_sha"] != sha or r["op"] != "read"
                or int(r["schema_version"]) != schema for r in rows)):
            raise ValueError(f"Unexpected capture for {name}")
        with (target / f"rsf_{tag}.csv").open("x", newline="") as f:
            writer = csv.DictWriter(f, fields(tag), lineterminator="\n")
            writer.writeheader()
            writer.writerows({k: r[k] for k in fields(tag)} for r in rows)
        provenance[tag] = dict(campaign=name, git_sha=sha, schema_version=schema,
                               primary_rows=count, source_sha256={
                                   p: hashlib.sha256((run / p).read_bytes()).hexdigest()
                                   for p in ("manifest.json", "result.csv")})
    with (target / "rsf_source.json").open("x") as f:
        print(json.dumps(provenance, indent=2), file=f)


if __name__ == "__main__":
    project(Path(sys.argv[1]), Path(sys.argv[2]))
