#!/usr/bin/env python3
"""freeze_rdcurr_bars.py - freeze the two RdCurr (non-allocating read) bars
into data/rdcurr_segments.csv, in i_segments.csv's schema.

The author noticed on 2026-09-07 that ``breakdown/`` had no RdCurr bar
("突然发现现在的 doc/writing/plots/breakdown 没做 rdcurr 的").  This directory
draws COPIES of ../../path2/breakdown's freezes and may not write them
(sync_data.py), and the paper figure has not adopted the bar yet, so the two
RdCurr bars get a freeze OF THEIR OWN here, produced by this script and
recorded in data/provenance_rdcurr.json.  If the paper figure adopts the bar,
move this file next to freeze_i_bars.py and add the output to sync_data.py's
SLOTS -- the schema is already the same.

    Path 2   InterD RdCurr     S1.CXL_R-nc     home = the requester's own socket
    Path 4   InterC/D RdCurr   S0.CXL_R-nc     home = the FAR socket

MEASURED: the same run as the other I-state bars, the June cacheline_state_lat
sweep, ``chart/chart_I_R.csv`` median_ns, minus the device bars' 3 ns drop
(``fe``), exactly as freeze_i_bars.py does it.

MODEL: the chain the author's ../../hypothesis_segments.csv carries for the bar
(the plot script swaps that chain in anyway; the frozen segments are written
from the same file so the two can never disagree).  The RdCurr chain is the
RdShared chain WITHOUT ``hmc_fill``: a snapshot read installs nothing in the
DCOH, so the device's install block is the one thing the bar lacks -- see
../path24/log.md, the 2026-09-07 entry, for the evidence.
"""

from __future__ import annotations

import csv
import datetime
import hashlib
import json
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[4]
RUN = REPO / "results/cacheline_state_lat_20260615_new_s_construction"
CHART = RUN / "chart" / "chart_I_R.csv"
HYP = HERE.parent / "hypothesis_segments.csv"
OUT = HERE / "data" / "rdcurr_segments.csv"
PROV = HERE / "data" / "provenance_rdcurr.json"

BARS = [("InterD RdCurr", 2, "S1.CXL_R-nc"),
        ("InterC/D RdCurr", 4, "S0.CXL_R-nc")]
DROPPED_NS = 3.0      # the device bars' `fe`, as in freeze_i_bars.py


def main():
    meas = {}
    with open(CHART, newline="") as fh:
        for r in csv.DictReader(fh):
            meas[r["corner"]] = float(r["median_ns"])
    chains = {}
    with open(HYP, newline="") as fh:
        for r in csv.DictReader(fh):
            if r["branch"] != "crit":
                continue
            chains.setdefault((r["bar"], int(r["path"])), []).append(
                (r["bucket"], float(r["ns"])))
    rows = []
    for bar, path, corner in BARS:
        segs = chains[(bar, path)]
        model = sum(ns for _, ns in segs)
        full = meas[corner]
        measured = full - DROPPED_NS
        for bucket, ns in segs:
            rows.append(dict(bar=bar, path=path, corner=corner, bucket=bucket,
                             ns=f"{ns:.0f}", parallel=0, model=f"{model:.0f}",
                             measured=f"{measured:.0f}",
                             residual=f"{model - measured:.0f}",
                             dropped_ns=f"{DROPPED_NS:.0f}",
                             measured_full=f"{full:.0f}"))
    OUT.parent.mkdir(exist_ok=True)
    with open(OUT, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)
    sha = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                         capture_output=True, text=True).stdout.strip()
    prov = dict(
        bars=[b for b, _, _ in BARS],
        corners=[c for _, _, c in BARS],
        paths={"Path 2": ["S1.CXL_R-nc"], "Path 4": ["S0.CXL_R-nc"]},
        run_dir=str(RUN.relative_to(REPO)),
        measured_from="chart/chart_I_R.csv median_ns, minus dropped_ns (3, the device bars' fe)",
        segments_from="../hypothesis_segments.csv, the `crit` rows of the two bars: the RdShared chain without hmc_fill",
        chart_sha256=hashlib.sha256(CHART.read_bytes()).hexdigest(),
        hypothesis_sha256=hashlib.sha256(HYP.read_bytes()).hexdigest(),
        frozen_utc=datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        git_sha=sha,
        why="the RdCurr bars asked for on 2026-09-07; this directory's own freeze until ../../path2/breakdown adopts the bar")
    PROV.write_text(json.dumps(prov, indent=2) + "\n")
    print(f"wrote {OUT} ({len(rows)} rows) and {PROV}")
    for bar, path, corner in BARS:
        segs = chains[(bar, path)]
        print(f"  {bar:<16} path {path}  {corner:<14} model {sum(n for _, n in segs):.0f}  "
              f"measured {meas[corner] - DROPPED_NS:.0f} ({meas[corner]:.0f} - {DROPPED_NS:.0f})")


if __name__ == "__main__":
    main()
