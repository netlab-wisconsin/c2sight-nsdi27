#!/usr/bin/env python3
"""extract_fwd_data.py - freeze one fwd_hitme_breakdown run into this figure's data/.
Repo rule: log/ is the raw-run area; a paper figure must not re-derive itself
when a log is re-reduced.  Copies result.csv, RE-DERIVES the segment table from
it through the reducer, and writes provenance.json (git sha, run_id, sources).
Usage: python3 extract_fwd_data.py --run-dir log/fwd_hitme_breakdown/<run_id>

WHY SEGMENTS ARE RE-DERIVED AND NOT COPIED (changed 2026-08-31).  This used to
copy the run's analysis/segments.csv verbatim.  That file is written by a sudo
run and is root-owned, so a change to the reducer's canon model -- the 2026-09-01
retraction of the RDir 22 + Snoop 16 split back into one 38, say -- could not
reach the figure
without re-running the reducer as root over a finished run.  Reading result.csv
and calling reduce_fwd_hitme.segments() instead keeps the SAME single
bookkeeping (the model still lives in the reducer, nothing is computed here)
while leaving the log directory untouched.  The run's own analysis/segments.csv
may therefore be older than data/fwd_segments.csv; the reducer is the authority,
not that file.
"""
import argparse, csv, importlib.util, json, pathlib, shutil, subprocess
HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[4]
ap = argparse.ArgumentParser(); ap.add_argument("--run-dir", required=True); a = ap.parse_args()
run = (REPO / a.run_dir).resolve(); out = HERE / "data"; out.mkdir(exist_ok=True)
shutil.copy(run / "result.csv", out / "fwd_result.csv")

_red_path = REPO / "python" / "experiments" / "fwd_hitme_breakdown" / "reduce_fwd_hitme.py"
_spec = importlib.util.spec_from_file_location("reduce_fwd_hitme", _red_path)
red = importlib.util.module_from_spec(_spec); _spec.loader.exec_module(red)

# result.csv is all strings; segments() needs the three fields cell_medians()
# reads to be numbers.  Nothing else is touched.
with open(run / "result.csv", newline="") as fh:
    rows = list(csv.DictReader(fh))
for r in rows:
    r["median_ns"] = float(r["median_ns"]); r["gate_bits"] = int(r["gate_bits"])
segs = red.segments(rows)
assert segs, "segments() returned nothing -- a required cell is missing from result.csv"
with open(out / "fwd_segments.csv", "w", newline="") as fh:
    cols = ["bar", "corner", "m_construct", "bucket", "ns", "parallel", "model",
            "measured", "residual", "dropped_ns", "measured_full"]
    w = csv.DictWriter(fh, fieldnames=cols); w.writeheader()
    for s in segs: w.writerow(s)
(out / "provenance.json").write_text(json.dumps(dict(
    run_id=run.name, run_dir=str(run.relative_to(REPO)),
    git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True, cwd=REPO).stdout.strip(),
    sources=["result.csv"], segments_from="reduce_fwd_hitme.segments(result.csv)",
    manifest=json.loads((run / "manifest.json").read_text())), indent=1))
print(f"froze {run.name} -> {out}")
