#!/usr/bin/env python3
"""Freeze one `dram_bwlat` run from `log/` into this figure's `data/`.

THE PLOT SCRIPT NEVER READS `log/`. Choosing the run, applying the gates and
computing the statistics happen exactly here, once, and the result is frozen as
CSV. Re-drawing the figure can then never quietly change a number.

THE GATE LOGIC IS NOT REIMPLEMENTED HERE. It is imported from
`python/experiments/dram_bwlat/reduce_dram_bwlat.py`, which is the one place
`G_CHA_MATCH` and `G_PASS_MATCH` are defined. A second copy in a plotting
directory is how a figure ends up admitting a cell the results document
rejected.

Writes four files:

  data/summary_dram_bwlat.csv   one row per (probe_path, imc_rel, rate_level):
                                the median and the p25/p75 across repetitions.
                                This is what the figure plots.
  data/points_dram_bwlat.csv    every ADMITTED per-repetition ladder cell that
                                went into those medians, so any point on the
                                page can be traced to the cells behind it.
  data/ceilings_dram_bwlat.csv  the Phase-1 unpaced calibration cells. They are
                                NOT on the ladder -- they are the only samples
                                above the pacer's reach, and `writing.tex`
                                quotes them.
  data/provenance.json          run id, checksums, the manifest keys that fix
                                the construction, and the git sha.

Usage:
    python3 extract_dram_bwlat.py --run log/dram_bwlat/formal_20260828_053332
"""

import argparse
import csv
import hashlib
import importlib.util
import json
import os
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[3]
REDUCER = REPO / "python/experiments/dram_bwlat/reduce_dram_bwlat.py"

_spec = importlib.util.spec_from_file_location("reduce_dram_bwlat", REDUCER)
red = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(red)

# The manifest keys that define the construction. Anything a reader would need
# to know before comparing this curve with another one.
MANIFEST_KEYS = [
    "label", "mapping_epoch", "addr_map_sha", "boot_id", "kernel_id",
    "cpu_model", "snc_mode", "imc_terms_used", "imc_model_id", "paths",
    "imc_rels", "rate_levels", "required_pass_set", "imc_box_m",
    "imc_box_d_resolved", "press_worker_n", "probe_cpu", "probe_freq_pinned",
    "probe_core_khz", "probe_ramp_floor_ns", "schema_version", "reps",
    "common_cha_set_s0", "common_cha_n_s0", "cha_set_id_s0",
    "common_cha_set_s1", "common_cha_n_s1", "cha_set_id_s1",
    "ceiling_gbps_s0_m", "ceiling_gbps_s0_d",
    "ceiling_gbps_s1_m", "ceiling_gbps_s1_d",
    "pmon_unavailable", "pmon_no_m2m", "msr_1a4_before_run",
    "pool_window_drop_reasons_s0", "pool_window_drop_reasons_s1",
    "pool_pa_recycled_s0", "pool_pa_recycled_s1",
    "thr_idle_ambient_frac", "thr_witness_ambient_frac",
    "thr_dev_path_floor_ns", "thr_host_path_floor_ns",
]

POINT_COLS = [
    "probe_path", "imc_rel", "rate_level", "rep", "logical_cell_id",
    "home_socket", "pressure_imc_box", "target_dram_gbps",
    "pressure_dram_gbps", "delta_latency_ns", "solo_before_ns",
    "solo_after_ns", "solo_interp_ns", "loaded_latency_ns",
    "loaded_p25_ns", "loaded_p75_ns", "pressure_completed_ops",
    "pressure_cha_maxdev", "imc_target_share", "probe_dir_per_op",
    "witness_blind", "ambient_dir_per_s", "gate_mask",
]

CEIL_COLS = POINT_COLS + ["pass_id"]


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def git_sha():
    try:
        return subprocess.run(["git", "-C", str(REPO), "rev-parse", "HEAD"],
                              capture_output=True, text=True).stdout.strip()
    except Exception:
        return ""


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run", required=True,
                    help="a log/dram_bwlat/<run_id> directory")
    ap.add_argument("--stamp", default="",
                    help="extraction date to record (default: today, UTC)")
    a = ap.parse_args()

    run = pathlib.Path(a.run)
    if not run.is_absolute():
        run = REPO / run
    res = run / "result.csv"
    man = run / "manifest.json"
    if not res.exists():
        raise SystemExit(f"{res} not found")

    rows = red.load(res)
    extra = red.apply_reducer_gates(rows)
    recs = red.summarise(rows, extra)
    if not recs:
        raise SystemExit(f"{res}: no admitted ladder cell survived the gates")

    out = HERE / "data"
    out.mkdir(exist_ok=True)

    with open(out / "summary_dram_bwlat.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(recs[0].keys()))
        w.writeheader()
        for rec in recs:
            w.writerow(rec)

    # The per-repetition cells behind those medians. Same admission rule as the
    # reducer's -- ladder phase, base pass, no gate bit set.
    npt = 0
    with open(out / "points_dram_bwlat.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=POINT_COLS, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            if red.phase_of(r["pass_id"]) != "ladder":
                continue
            if red.pass_of(r["pass_id"]) != "base":
                continue
            if int(r["gate_mask"], 16) | extra[id(r)]:
                continue
            w.writerow(r)
            npt += 1

    # Phase 1. These cells are the ONLY samples above the pacer's reach, so
    # they are frozen beside the ladder even though they are not on it -- and
    # their gate mask travels with them, because two of them are not clean.
    ncal = 0
    with open(out / "ceilings_dram_bwlat.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=CEIL_COLS, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            if red.phase_of(r["pass_id"]) != "calib":
                continue
            w.writerow(r)
            ncal += 1

    stamp = a.stamp
    if not stamp:
        from datetime import datetime, timezone
        stamp = datetime.now(timezone.utc).strftime("%Y-%m-%d")

    prov = {
        "figure": "dram_bwlat",
        "run": str(run.relative_to(REPO)) if str(run).startswith(str(REPO))
               else str(run),
        "extracted": stamp,
        "extracted_by": os.path.basename(__file__),
        "git_sha": git_sha(),
        "reducer": str(REDUCER.relative_to(REPO)),
        "checksums": {"result.csv": sha256(res)},
        "counts": {"summary_rows": len(recs), "admitted_ladder_cells": npt,
                   "calibration_cells": ncal, "all_rows": len(rows)},
        "manifest": {},
    }
    if man.exists():
        prov["checksums"]["manifest.json"] = sha256(man)
        m = json.load(open(man))
        prov["manifest"] = {k: m[k] for k in MANIFEST_KEYS if k in m}
    with open(out / "provenance.json", "w") as f:
        json.dump(prov, f, indent=2, sort_keys=False)
        f.write("\n")

    print(f"froze {len(recs)} summary rows, {npt} admitted ladder cells and "
          f"{ncal} calibration cells from {prov['run']}")
    print(f"  -> {out}/summary_dram_bwlat.csv")
    print(f"  -> {out}/points_dram_bwlat.csv")
    print(f"  -> {out}/ceilings_dram_bwlat.csv")
    print(f"  -> {out}/provenance.json")
    return 0


if __name__ == "__main__":
    sys.exit(main())
