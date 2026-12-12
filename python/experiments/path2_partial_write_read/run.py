#!/usr/bin/env python3
"""Run the Path2 partial-write/read classification campaign.

The design doc freezes the measurement shape.  This runner only owns call
ordering, the rig lock and the campaign manifest; each binary owns its own
transaction and PMON gates.
"""
import argparse
import fcntl
import json
import os
from pathlib import Path
import random
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[3]
SPEC = "doc/specs/2026-09-12-path2-partial-write-read-ds.zh.md"
ARMS = ("NTWF", "NTW", "NCP", "NCPF", "NC", "NCF")
PASSES = ("imc_overview", "imc_detail", "m2m", "cha_tor", "cha_lookup")
UNAVAILABLE = {"imc_buffer": "WPQ_READ_HIT/WPQ_WRITE_HIT lack a calibrated positive control"}


def cells(seed):
    """The fixed 18 latency calls and 90 PMON replay calls, in actual order."""
    r = random.Random(seed)
    out = []
    for call in range(1, 4):
        order = list(ARMS)
        r.shuffle(order)
        out += [dict(kind="latency", call=call, arm=a) for a in order]
    for p in PASSES:
        for call in range(1, 4):
            order = list(ARMS)
            r.shuffle(order)
            out += [dict(kind="pmon", pass_name=p, call=call, arm=a) for a in order]
    return out


def command(cell, out, samples, pairs, ops, drain_us):
    d = out / cell["kind"] / (cell.get("pass_name") or "main") / cell["arm"] / f"call{cell['call']}"
    cmd = [str(ROOT / "bin/path2_partial_write_read_probe"), "--arm", cell["arm"],
           "--phase", cell["kind"], "--cpu", "36", "--node", "1",
           "--out-dir", str(d)]
    if cell["kind"] == "latency":
        cmd += ["--samples", str(samples)]
    else:
        cmd += ["--pass", cell["pass_name"], "--pairs", str(pairs),
                "--ops", str(ops), "--drain-us", str(drain_us)]
    return cmd, d


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=None)
    ap.add_argument("--seed", type=int, default=20260912)
    ap.add_argument("--samples", type=int, default=1024)
    ap.add_argument("--pairs", type=int, default=30)
    ap.add_argument("--ops", type=int, default=64)
    ap.add_argument("--drain-us", type=int, default=50)
    ap.add_argument("--phase", choices=("latency", "pmon"), default=None,
                    help="run one validated phase; omitted runs the whole registered campaign")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    if min(args.samples, args.pairs, args.ops) < 1 or args.ops > 64 or args.drain_us < 0:
        raise SystemExit("REFUSED: samples/pairs/ops must be positive, ops <= 64, drain >= 0")
    stamp = time.strftime("%Y%m%d_%H%M%S")
    out = Path(args.out or ROOT / "log/path2_partial_write_read" / stamp).resolve()
    plan = cells(args.seed)
    if args.phase:
        plan = [c for c in plan if c["kind"] == args.phase]
    manifest = {
        "schema_version": 1, "campaign": "path2_partial_write_read", "spec": SPEC,
        "seed": args.seed, "dry_run": args.dry_run, "samples": args.samples,
        "pairs": args.pairs, "ops": args.ops, "drain_us": args.drain_us,
        "unavailable_passes": UNAVAILABLE, "selected_phase": args.phase, "cells": [],
    }
    for cell in plan:
        cmd, d = command(cell, out, args.samples, args.pairs, args.ops, args.drain_us)
        manifest["cells"].append({**cell, "out_dir": str(d), "argv": cmd})
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    if args.dry_run:
        for c in manifest["cells"]:
            print(" ".join(c["argv"] + ["--dry-run"]))
        return 0
    if os.geteuid() != 0:
        raise SystemExit("REFUSED: hardware campaign must run as root (use sudo)")
    lock_path = ROOT / "log/gdir_bw_lat/.rig.lock"
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    with open(lock_path, "a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for cell in manifest["cells"]:
            d = Path(cell["out_dir"])
            d.mkdir(parents=True, exist_ok=True)
            (d / "command.json").write_text(json.dumps(cell, indent=2) + "\n")
            with open(d / "run.log", "w") as log:
                p = subprocess.run(cell["argv"], stdout=log, stderr=subprocess.STDOUT)
            if p.returncode:
                raise SystemExit(f"{cell['kind']} {cell['arm']} call {cell['call']} failed; see {d}/run.log")
    return 0


if __name__ == "__main__":
    sys.exit(main())
