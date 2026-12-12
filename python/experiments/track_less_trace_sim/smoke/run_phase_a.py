#!/usr/bin/env python3
"""run_phase_a.py -- the whole offline half of tl_smoke, in one command.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md sections 4.2 (Phase A), 7.1, 7.3.

    python3 run_phase_a.py --measured-run log/breakdown_tor_residency/v2_matched_20260903

Phase A touches NO hardware: no rig, no MSR, no root (ds section 9).  It reads a
breakdown_tor_residency run that is already on disk, runs `bin/tl_sim` twelve
times, and writes the ds section 7.1 directory under log/track_less_trace_sim/.

The exit status is compare.py's: the number of `pmon_hard` rows outside the
pre-registered tolerance.  A non-zero exit is the POINT of the test, not a
crash -- every residual is reported and none is tuned away.

stdlib only.
"""
import argparse
import datetime
import hashlib
import json
import os
import pathlib
import socket
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE))
import cells as C            # noqa: E402
import compare as CMP        # noqa: E402
import reduce_measured as RM  # noqa: E402
import run_model as MDL      # noqa: E402

DEFAULT_MEASURED = "log/breakdown_tor_residency/v2_matched_20260903"


def sha256(path):
    try:
        return hashlib.sha256(open(path, "rb").read()).hexdigest()
    except OSError:
        return None


def git_sha():
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                              capture_output=True, text=True).stdout.strip()
    except OSError:
        return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--measured-run", default=DEFAULT_MEASURED)
    ap.add_argument("--out-dir", default="log/track_less_trace_sim")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--bin", default="bin/tl_sim")
    ap.add_argument("--profile", default=MDL.PROFILE)
    ap.add_argument("--anchor-json", default=str(CMP.DEFAULT_ANCHOR_JSON),
                    help="tl_anchor_test's anchor.json (ds E4 reads its residuals from here)")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args(argv)

    os.chdir(REPO)
    run_id = a.run_id or ("smoke_" + datetime.datetime.now().strftime("%Y%m%d_%H%M"))
    run = os.path.join(a.out_dir, run_id)
    os.makedirs(os.path.join(run, "measured"), exist_ok=True)
    os.makedirs(os.path.join(run, "model"), exist_ok=True)
    start = datetime.datetime.now()

    fm = os.path.join(run, "fingerprint_measured.csv")
    found, missing, n_meas = RM.reduce_run(a.measured_run, fm)
    src = {"schema_version": 1, "run_dir": os.path.abspath(a.measured_run),
           "cells_found": found, "cells_missing": missing, "i_arm": "plain",
           "note": "Phase A reads this run; it is never written to or copied (ds section 9.11)"}
    man_p = os.path.join(a.measured_run, "manifest.json")
    if os.path.exists(man_p):
        m = json.load(open(man_p))
        src.update(run_id=m.get("run_id"), git_sha=m.get("git_sha"), args=m.get("args"),
                   manifest_sha256=sha256(man_p))
    json.dump(src, open(os.path.join(run, "measured/source.json"), "w"), indent=1)

    fmod = os.path.join(run, "fingerprint_model.csv")
    rc = MDL.main(["--out-dir", os.path.join(run, "model"), "-o", fmod,
                   "--bin", a.bin, "--profile", a.profile])
    if rc:
        return rc

    flows_json = os.path.join(run, "model", "A2_rdshared_near", "raw", "flows.json")
    manifest = {
        "run_id": run_id, "phase": "A",
        "argv": [sys.argv[0]] + (argv if argv is not None else sys.argv[1:]),
        "git_sha": git_sha(), "hostname": socket.gethostname(),
        "design_spec": "doc/specs/2026-09-08-tl-smoke-ds.zh.md",
        "profile_id": os.path.basename(a.profile),
        "profile_build_sha256": sha256(os.path.join(a.profile, "BUILD.txt")),
        "profile_kv_sha256": sha256(os.path.join(a.profile, "host_profile.kv")),
        "profile_modules_sha256": sha256(os.path.join(a.profile, "modules.csv")),
        "flows_json_sha256": sha256(flows_json),
        "mapping_csv_sha256": sha256(str(HERE / "mapping.csv")),
        "cells_py_sha256": sha256(str(HERE / "cells.py")),
        "model": {"rate_access_per_s": MDL.RATE, "cache_bytes": MDL.CACHE_BYTES,
                  "window": MDL.WINDOW, "uncore_clock_hz": CMP.CLOCK_MODEL_HZ},
        "measured_source": src,
        "cells": [{k: c[k] for k in ("id", "block", "key", "corner_axes", "dev_hint",
                                     "dev_start_hint", "flow", "policy", "trace", "nc_push",
                                     "home_sock", "home", "src", "role", "sf_predict")}
                  for c in C.all_cells()],
        "anchor_json": {"path": a.anchor_json, "sha256": sha256(a.anchor_json)},
        "judge_rule": "ds D4 rev 3 (2026-09-08): floor subtracted on EVERY count row; "
                      "ambiguous band = 0.15 + floor rep-range (min 0.05)",
        "dangerous_actions": "none: Phase A reads disk only (ds section 9)",
        "start": start.isoformat(),
    }

    fails = CMP.main(["--measured", fm, "--model", fmod, "--out-dir", run,
                      "--phase", "A", "--profile-id", manifest["profile_id"],
                      "--anchor-json", a.anchor_json]
                     + (["--quiet"] if a.quiet else []))

    end = datetime.datetime.now()
    manifest["end"] = end.isoformat()
    manifest["seconds"] = round((end - start).total_seconds(), 3)
    manifest["hard_comparisons_outside_tolerance"] = fails
    json.dump(manifest, open(os.path.join(run, "manifest.json"), "w"), indent=1)
    print(f"\n[done] {run}   {n_meas} measured rows, {len(found)}/{len(C.all_cells())} cells on disk, "
          f"{fails} hard comparison(s) outside tolerance")
    return fails


if __name__ == "__main__":
    sys.exit(main())
