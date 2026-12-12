#!/usr/bin/env python3
"""run_llc -- llc_breakdown_counters: run the two parent campaigns with the
LLC passes armed, then reduce.

Design: doc/specs/2026-09-11-llc-breakdown-counters-ds.zh.md (s4 blocks H/D,
s5.2 gates, s8 outputs).  Tables: llc_passes.py.  Reducer: reduce_llc.py.

  python3 run_llc.py --dry-run                       # both children's plans, no rig
  sudo python3 run_llc.py --run-id <id>              # H then D, then reduce
  sudo python3 run_llc.py --run-id <id> --blocks D   # one block

A THIN WRAPPER, ON PURPOSE (ds s3: "not one cell added or removed").
  H = python/experiments/breakdown_tor_residency/run_v1.py, unchanged except
      --out-dir (and --pmon-idle matched on every cell, as the published
      v2_matched run did; ds s5.2 G-L4).  The new host-DRAM passes run
      because cacheline_state_latency runs every pass it has.
  D = python/experiments/hdm_host_bias_breakdown_refresh/run_refresh.py,
      phases A/B/C, with the LLC pass names appended to its own full list.
Each child takes the box-wide rig flock itself and restores what it read, so
this wrapper takes no lock of its own (a held lock would make the child
refuse).  Between the two blocks the rig is free for a few seconds.

G-L0 IS CHECKED HERE: every slot in llc_passes.py must be `alive`, with the
same encoding, in the smoke's verdict.csv, or nothing runs.
"""
import argparse
import datetime
import hashlib
import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import csv

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
RUN_V1 = REPO / "python/experiments/breakdown_tor_residency/run_v1.py"
RUN_REFRESH = REPO / "python/experiments/hdm_host_bias_breakdown_refresh/run_refresh.py"
LOGROOT = REPO / "log" / "llc_breakdown_counters"


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


LP = _load(HERE / "llc_passes.py", "llc_passes")


def utcnow():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(
        timespec="seconds")


def sha256(p):
    try:
        return hashlib.sha256(open(p, "rb").read()).hexdigest()
    except OSError:
        return None


def passes_full():
    """run_refresh.py's own full pass list -- imported, not retyped."""
    m = _load(RUN_REFRESH, "run_refresh_for_llc")
    return m.PASSES_FULL


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--blocks", default="H,D")
    ap.add_argument("--phases", default="A,B,C")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--smoke", default=str(REPO / LP.SMOKE_RUN))
    ap.add_argument("--no-reduce", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    blocks = [b.strip().upper() for b in a.blocks.split(",") if b.strip()]
    for b in blocks:
        if b not in ("H", "D"):
            ap.error("unknown block %s" % b)

    verdict = pathlib.Path(a.smoke) / "verdict.csv"
    if not verdict.exists():
        raise SystemExit("G-L0: no smoke verdict at %s" % verdict)
    probs = LP.validate(list(csv.DictReader(open(verdict, newline=""))))
    if not LP.H_PASSES and not LP.D_PASSES:
        probs.append("llc_passes.py has no pass at all")
    if probs:
        raise SystemExit("G-L0 REFUSED:\n  " + "\n  ".join(probs))

    run_id = a.run_id or datetime.datetime.now(
        datetime.timezone.utc).strftime("%Y%m%d_%H%M")
    run_dir = LOGROOT / run_id
    d_passes = passes_full() + "," + ",".join(p for p, _ in LP.D_PASSES)
    cmds = {}
    if "H" in blocks:
        cmds["H"] = [sys.executable, str(RUN_V1), "--out-dir", str(run_dir),
                     "--run-id", "H", "--pmon-idle", "matched",
                     "--reps", str(a.reps)]
    if "D" in blocks:
        cmds["D"] = [sys.executable, str(RUN_REFRESH), "--out-dir",
                     str(run_dir), "--run-id", "D", "--phases", a.phases,
                     "--passes", d_passes]
    if a.dry_run:
        for b, c in cmds.items():
            print("## %s: %s" % (b, " ".join(c)), flush=True)
            rc = subprocess.run(c + ["--dry-run"]).returncode
            if rc:
                return rc
        return 0
    if os.geteuid() != 0:
        raise SystemExit("needs root: sudo python3 %s" % " ".join(sys.argv))
    run_dir.mkdir(parents=True, exist_ok=True)
    man = dict(run_id=run_id, argv=sys.argv, start_utc=utcnow(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                                      capture_output=True, text=True)
               .stdout.strip(),
               smoke_run=str(a.smoke), smoke_verdict_sha256=sha256(verdict),
               llc_passes=dict(
                   H=[dict(enum=e, name=p, slots=[list(s) for s in sl])
                      for e, p, sl in LP.H_PASSES],
                   D=[dict(name=p, slots=[list(s) for s in sl])
                      for p, sl in LP.D_PASSES]),
               commands={b: c for b, c in cmds.items()}, rc={})

    def save():
        (run_dir / "manifest.json").write_text(json.dumps(man, indent=1) + "\n")
    save()
    rc = 0
    for b in blocks:
        print("[%s] %s" % (b, " ".join(cmds[b])), flush=True)
        rc = subprocess.run(cmds[b], cwd=REPO).returncode
        man["rc"][b] = rc
        man.setdefault("end_utc_by_block", {})[b] = utcnow()
        save()
        if rc:
            print("[%s] rc=%d -- stopping before the next block" % (b, rc),
                  flush=True)
            break
    man["end_utc"] = utcnow()
    save()
    if not a.no_reduce:
        red = _load(HERE / "reduce_llc.py", "reduce_llc")
        s = red.reduce(run_dir)
        man["reduce"] = dict(rows=s["rows"], run_void=s["run_void"],
                             missing=len(s["missing"]))
        save()
        print(json.dumps(man["reduce"], indent=1))
    return rc


if __name__ == "__main__":
    sys.exit(main())
