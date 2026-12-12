"""Maintainer utility to project the captured device read campaign."""
import csv
import hashlib
import json
import sys
from pathlib import Path

from device import OPS, PATHS, RUN, WINDOWS, read_rows, reduce_reads

FIELDS = """case_id path op ports rung_mops rep placement window_bytes loops rounds
issued_ops completed_ops active_s achieved_mops gb_s rc gate valid""".split()


def project(source, target):
    manifest = json.loads((source / "manifest.json").read_text())
    if source.name != RUN or manifest["phase"] != "paths" or manifest["git_sha"] != "93249b654d8482d4b3e5e43fb96c7a7bba7174d1":
        raise ValueError("Unexpected device campaign or revision")
    rows = [r for r in read_rows(source / "result.csv")
            if r["phase"] == "paths" and r["path"] in PATHS and r["op"] in OPS
            and r["placement"] in WINDOWS and r["ports"] == "2" and r["rung_mops"] == "0"]
    reduce_reads(rows)
    target.mkdir(parents=True, exist_ok=True)
    with (target / "device_reads.csv").open("x", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=FIELDS, extrasaction="ignore", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
    provenance = {"campaign": RUN, "manifest_git_sha": manifest["git_sha"],
                  "selection": "P1/P3, rd_nc/rd_shared, shard/split, ports=2, rung_mops=0, all reps",
                  "projected_by": "artifact/project_device.py",
                  "source_sha256": {name: hashlib.sha256((source / name).read_bytes()).hexdigest()
                                    for name in ("result.csv", "manifest.json")}}
    with (target / "device_source.json").open("x") as f:
        print(json.dumps(provenance, indent=2), file=f)


if __name__ == "__main__":
    project(Path(sys.argv[1]), Path(sys.argv[2]))
