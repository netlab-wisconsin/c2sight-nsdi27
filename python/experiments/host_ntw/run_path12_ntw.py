#!/usr/bin/env python3
"""Plan and run the paired Path1/Path2 host NTW campaign.

Dry-run writes the complete 75-cell manifest and prints the exact argv. It
never starts an experiment process, which makes it the reviewable hand-off for
the exclusive hardware reservation.
"""
import argparse
import json
import os
import random
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
BIN = os.path.join(REPO, "bin")
MIB = 1024 * 1024
ISSUERS = list(range(48, 64))
HOLDERS = list(range(32, 48))
CONDUCTOR = 31
SCHEMA_VERSION = 1


def make_cells(reps=3):
    """Return the fixed matrix. Its 75 entries already include repetitions."""
    cells = []
    def add(phase, path, threads, window, fence=4096, profile="main"):
        for rep in range(1, reps + 1):
            cells.append(dict(case_id=f"PATH12.{phase}.{path}.n{threads}.f{fence}.r{rep}",
                phase=phase, path=path, threads=threads, window_bytes=window,
                fence_interval_bytes=fence, profile=profile, rep=rep))
    for path in ("P1_M", "P2_I"):
        for rep in range(1, reps + 1):
            cells.append(dict(case_id=f"PATH12.lat.{path}.r{rep}", phase="lat",
                path=path, threads=1, window_bytes=64 * 1024,
                fence_interval_bytes=None, profile="lat", rep=rep))
    for n in (1, 2, 4, 8, 16):
        for path in ("P1_M", "P2_I"): add("bw_matched", path, n, 16 * MIB)
    for n in (1, 2, 4, 8, 16, 24, 32): add("bw_p2_socket", "P2_I", n, 512 * MIB)
    for n in (1, 16): add("bw_residency", "P1_M", n, 16 * 256 * 1024, profile="residency")
    for fence in (64 * 1024, 16 * MIB):
        for path in ("P1_M", "P2_I"): add("bw_fence", path, 16, 16 * MIB, fence, "fence")
    assert len(cells) == 75, len(cells)
    return cells


def argv_for(cell, out):
    d = os.path.join(out, cell["phase"], cell["case_id"], f"rep{cell['rep']}")
    if cell["phase"] == "lat":
        return [os.path.join(BIN, "host_ntw_probe"), "--path", cell["path"],
                "--probe-cpu", "48", "--holder-cpu", "32", "--home-node", "1",
                "--samples", "10240", "--reps", "1", "--out-dir", d]
    setup = ("host_dirty_split:16:" + ",".join(map(str, HOLDERS))
             if cell["path"] == "P1_M" else "none")
    return [os.path.join(BIN, "bw_run"), "--actor", "host", "--dir", "wr", "--nt",
            "--setup", setup, "--repeat-with-setup", "50", "--repeat-warmup-ms", "1000",
            "--ws-bytes", str(cell["window_bytes"]), "--window-bytes", str(cell["window_bytes"]),
            "--cpus", ",".join(map(str, ISSUERS[:cell["threads"]])),
            "--threads", str(cell["threads"]), "--conductor-cpu", str(CONDUCTOR),
            "--nt-fence-bytes", str(cell["fence_interval_bytes"]), "--case", cell["case_id"],
            "--csv", os.path.join(d, "bw.csv")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=None)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--seed", type=int, default=20260912)
    args = ap.parse_args()
    if args.reps != 3:
        raise SystemExit("REFUSED: the registered matrix requires exactly 3 reps")
    out = os.path.abspath(args.out or os.path.join(REPO, "log", "path12_host_ntw",
                                                    time.strftime("%Y%m%d_%H%M%S")))
    cells = make_cells(args.reps)
    random.Random(args.seed).shuffle(cells)
    manifest = dict(schema_version=SCHEMA_VERSION, campaign="path12_host_ntw",
        spec="doc/specs/2026-09-12-path12-host-ntw-bw-lat-ds.zh.md", seed=args.seed,
        dry_run=args.dry_run, cells=[dict(c, argv=argv_for(c, out)) for c in cells])
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2)
    if args.dry_run:
        for c in manifest["cells"]:
            print(" ".join(c["argv"] + ["--dry-run"]))
        return 0
    for c in manifest["cells"]:
        d = os.path.dirname(c["argv"][-1])
        os.makedirs(d, exist_ok=True)
        with open(os.path.join(d, "command.json"), "w") as f: json.dump(c, f, indent=2)
        with open(os.path.join(d, "run.log"), "w") as log:
            p = subprocess.run(c["argv"], stdout=log, stderr=subprocess.STDOUT)
        if p.returncode:
            raise SystemExit(f"{c['case_id']} failed with {p.returncode}; see {d}/run.log")
    return 0


if __name__ == "__main__":
    sys.exit(main())
