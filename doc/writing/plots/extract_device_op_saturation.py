#!/usr/bin/env python3
"""Freeze the 2026-09-09/10 device-op saturation campaign for the table previews.

The five saturation table previews list one device operating point per opcode.
Until now those points came from three different campaigns and, on Path 1/3,
from two different holder placements: the four `nc`/write rows were `shard`
(16 holders, interleaved 1 KiB blocks) while the `shared` row was a `split`
stand-in, because "the shard placement was never swept with this hint"
(path1/saturation/data/provenance.json, `device_shared_note`).

`doc/opened_issues/device_op_saturation/` swept it.  One run now supplies every
row of a table, at one construction, with three repetitions and every
instrument gate passed, so the column is internally comparable for the first
time.  This script only reduces; the renderers read the CSV it writes.

    python3 extract_device_op_saturation.py            # writes both data/ files
    python3 extract_device_op_saturation.py --check    # compares, writes nothing
"""

import argparse
import csv
import json
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
RUNS = REPO / "log/device_op_saturation"
PATHS_RUN = "20260909_2315_paths"

# (label, campaign op key, D2H opcode) in the order the table prints them:
# the three reads, then the three writes.
#
# `RdO` and `RdOND` were ONE row until 2026-09-10.  The published figures call
# the allocating write `RdOwn` because it is an `RdOwn` whose response carries
# no data (caption.md), and the device's `owned` READ -- a real RdOwn that
# returns the line -- had no row at all.  Two ops cannot share one name in a
# table that now lists both, so the write is spelled out as `RdOND` (user,
# 2026-09-10) and `RdO` is the read it was always short for.
ROWS = [("RdS", "rd_shared", "RdShared"), ("RdC", "rd_nc", "RdCurr"),
        ("RdO", "rd_owned", "RdOwn"), ("RdOND", "wr_owned", "RdOwnNoData"),
        ("NCP", "wr_push", "ItoMWr"), ("NC", "wr_nc", "WOWrInvF")]

# Which campaign cell each figure's table row means.  P1/P3 hold the line in a
# host core's M state; P2/P4 read cold DRAM.  Two ports and unpaced throughout,
# so the number is the operating point and not a rung of the ladder.
FIGURES = [
    dict(figure="1", path="P1", series="InterD", placement="shard",
         out="path1/saturation/data/device_op_saturation.csv",
         controls=["split"]),
    dict(figure="3", path="P3", series="InterC/D", placement="shard",
         out="path1/saturation/data/device_op_saturation.csv",
         controls=["split"]),
    dict(figure="2", path="P2", series="LS DRAM", placement="none",
         out="path2/saturation/data/device_op_saturation.csv", controls=[]),
    dict(figure="4", path="P4", series="RS DRAM", placement="none",
         out="path2/saturation/data/device_op_saturation.csv", controls=[]),
]

FIELDS = ("figure,path,series,label,op,opcode,ports,placement,rung_mops,"
          "window_bytes,mops_median,mops_min,mops_max,gbs_median,duty_median,"
          "p1_stall_median,p0_stall_median,reps,valid_reps,run_dir").split(",")


def read(path):
    with open(path) as handle:
        return list(csv.DictReader(handle))


def median(values):
    values = sorted(v for v in values if v == v)
    if not values:
        return float("nan")
    mid = len(values) // 2
    return values[mid] if len(values) % 2 else (values[mid - 1] + values[mid]) / 2


def cells(run):
    """summary rows keyed by cell identity, with the per-cell stalls beside them."""
    stalls = {}
    for row in read(RUNS / run / "result.csv"):
        if row["valid"] != "1":
            continue
        key = (row["path"], row["op"], row["ports"], row["rung_mops"], row["placement"])
        for column in ("p1_stall", "p0_stall"):
            try:
                stalls.setdefault((key, column), []).append(float(row[column]))
            except ValueError:
                pass
    out = {}
    for row in read(RUNS / run / "summary.csv"):
        key = (row["path"], row["op"], row["ports"], row["rung_mops"], row["placement"])
        row["p1_stall_median"] = median(stalls.get((key, "p1_stall"), []))
        row["p0_stall_median"] = median(stalls.get((key, "p0_stall"), []))
        out[key] = row
    return out


def collect():
    data = cells(PATHS_RUN)
    frozen = {}
    for figure in FIGURES:
        rows = []
        for placement in [figure["placement"]] + figure["controls"]:
            for label, op, opcode in ROWS:
                key = (figure["path"], op, "2", "0", placement)
                if key not in data:
                    raise SystemExit(f"{PATHS_RUN} has no cell {key}")
                cell = data[key]
                if int(cell["valid_reps"]) < 3:
                    raise SystemExit(f"{key} has {cell['valid_reps']} valid reps, not 3")
                rows.append(dict(
                    figure=figure["figure"], path=figure["path"],
                    series=figure["series"], label=label, op=op, opcode=opcode,
                    ports=2, placement=placement, rung_mops=0,
                    window_bytes=cell["window_bytes"],
                    mops_median=cell["mops_median"], mops_min=cell["mops_min"],
                    mops_max=cell["mops_max"], gbs_median=cell["gbs_median"],
                    duty_median=cell["duty_median"],
                    p1_stall_median=f"{cell['p1_stall_median']:.4f}",
                    p0_stall_median=f"{cell['p0_stall_median']:.4f}",
                    reps=cell["reps"], valid_reps=cell["valid_reps"],
                    run_dir=f"log/device_op_saturation/{PATHS_RUN}"))
        frozen.setdefault(figure["out"], []).extend(rows)
    return frozen


def provenance():
    manifest = json.loads((RUNS / PATHS_RUN / "manifest.json").read_text())
    return {
        "generated_by": "doc/writing/plots/extract_device_op_saturation.py",
        "git_sha": subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                                  capture_output=True, text=True).stdout.strip(),
        "run_dir": f"log/device_op_saturation/{PATHS_RUN}",
        "run_git_sha": manifest["git_sha"],
        "binary_sha256": manifest["binary_sha256"],
        "results_doc": "doc/opened_issues/device_op_saturation/README.md",
        "design_spec": manifest["spec"],
        "cells": manifest["reduction"],
        "construction": {
            "actor": "bin/bw_run --actor device, 2 AXI request ports, unpaced",
            "P1/P3": "host_dirty_shard:16 over a 2 MiB window, 50 rounds of "
                     "(rebuild the M state, consume exactly one pass); the "
                     "reported rate is the FPGA's own frame and excludes the "
                     "rebuild, which is why duty is well below 1",
            "P2/P4": "cold 1 GiB window, no holder, a single continuous stream",
            "why 2 ports": "one AXI port issues ~398 Mops/s, so a one-port "
                           "plateau near 398 cannot be told from the path's own "
                           "limit; four of the five rows sit there",
        },
        "machine": {
            "msr_1a4_before_run": manifest["msr_1a4_before_run"],
            "msr_620_before_run": manifest["msr_620_before_run"],
            "prefetch_restore_mismatches": manifest["prefetch_restore_mismatches"],
            "uncore_restore": manifest["uncore_restore"],
            "bmc_unchanged": manifest["bmc_unchanged"],
        },
        "gates": "every cell passed rc/ops/BSTAT/fire/port/PA/placement/iMC/"
                 "flush/idle/frame and, on P2/P4, the eight uncore_cxlcm events; "
                 "0 gates fired in 528 cells",
        "cannot_say": [
            "Nothing about which structure sets the RdShared / RdOwn / "
            "RdOwnNoData plateau: the second port buys nothing and both ports "
            "stall 0.46-0.84, so the limit is downstream of the generator, but "
            "no counter in this run names it.",
            "Nothing about a P1/P3 link utilisation: the holder rebuild is real "
            "CXL traffic the actor cannot bracket out, so link_util is NA on "
            "every holder row.",
            "Nothing about a sustained holder workload. Each P1/P3 number is "
            "repeated single-pass throughput over a rebuilt initial state.",
            "Nothing about RdCurr's own ceiling on P1/P2/P3/P4: it runs at "
            "stall 0.000, so 50-51 GB/s is this generator's rate, not the path's.",
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true",
                        help="print the delta against what is frozen now")
    args = parser.parse_args()
    frozen = collect()
    for relative, rows in sorted(frozen.items()):
        destination = HERE / relative
        if args.check:
            existing = {(r["figure"], r["label"], r["placement"]): float(r["gbs_median"])
                        for r in read(destination)} if destination.exists() else {}
            for row in rows:
                key = (row["figure"], row["label"], row["placement"])
                was = existing.get(key)
                delta = f"{(float(row['gbs_median']) / was - 1) * 100:+.2f} %" if was else "new"
                print(f"{relative}  fig {row['figure']}  {row['label']:<4}"
                      f"{row['placement']:<7}{float(row['gbs_median']):8.3f} GB/s  {delta}")
            continue
        with destination.open("w", newline="") as handle:
            writer = csv.DictWriter(handle, fieldnames=FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        print(f"Wrote {destination} ({len(rows)} rows)")
        side = destination.with_name("provenance_device_op_saturation.json")
        side.write_text(json.dumps(provenance(), indent=2) + "\n")
        print(f"Wrote {side}")


if __name__ == "__main__":
    main()
