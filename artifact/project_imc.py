"""Maintainer utility. Project one original campaign without host identifiers."""
import csv
import hashlib
import json
import sys
from pathlib import Path

from differential import RUN

FIELDS = """figure probe_dir pressure_dir probe_path line_id rate_level rep pass_id
imc_rel logical_cell_id gate_mask cha_witness pressure_cha_planned pressure_cha_vector
pressure_dram_gbps solo_interp_ns loaded_latency_ns delta_latency_ns""".split()


def project(source, target):
    manifest = json.loads((source / "manifest.json").read_text())
    if source.name != RUN or manifest["git_sha"] != "5060b468":
        raise ValueError("Unexpected campaign or capture revision")
    with (source / "result.csv").open(newline="") as f:
        rows = [r for r in csv.DictReader(f) if r["pass_id"] == "ladder.base"]
    if len(rows) != 672 or any(r["run_id"] != RUN or r["experiment"] != "dram_rw_bwlat.p24.v4"
                              or int(r["rw_schema_version"]) < 5 for r in rows):
        raise ValueError("Unexpected experiment identity or base pass count")
    target.mkdir(parents=True, exist_ok=True)
    with (target / "imc_base.csv").open("x", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=FIELDS, extrasaction="ignore", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
    provenance = {"campaign": RUN, "manifest_git_sha": manifest["git_sha"],
                  "selection": "pass_id == ladder.base, columns listed in project_imc.py",
                  "source_sha256": {name: hashlib.sha256((source / name).read_bytes()).hexdigest()
                                    for name in ("result.csv", "manifest.json")}}
    with (target / "imc_source.json").open("x") as f:
        print(json.dumps(provenance, indent=2), file=f)


if __name__ == "__main__":
    project(Path(sys.argv[1]), Path(sys.argv[2]))
