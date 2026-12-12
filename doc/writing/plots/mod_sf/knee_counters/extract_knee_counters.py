#!/usr/bin/env python3
"""Reduce the counter-armed repeat of the host_ws_knee ladder into data/.

Source run: log/sf_cliff_two_sided/20260817_195532/D_host_ws_knee_chapmon/
(the identical 13-rung ladder of ../knee/, taken 2026-08-17 with the CHA
PMON witness armed; ../knee/ draws the 2026-08-14 run, which had no witness).

Per rung (host_ws_mib), from the co-run cells in `lat` mode (the serialized
device hit loop -- the same cells the latency line of ../knee/ is built from):

    n_reps                 co-run reps that returned rc == 0
    latency_ns_med         median of latency_ns_avg
    h2d_per_op_med         median of h2d_per_op (the HMC miss rate, 0-1)
    <evt>_per_s_med/min/max   <evt> in sf_evict, llc_victims, sf_lookup_e,
                           sf_lookup_s: the per-cell count divided by that
                           cell's device_wall_seconds -- the CHA shutter
                           brackets exactly the measured device pass
                           (host_ws_knee_probe.c, "The CHA shutter brackets
                           THIS pass only"), so that is the counting window.
                           Counts are the sum over the local socket's 34
                           active CHAs (manifest: cha_active_host_socket).

The per-second normalisation matters: the cell's window grows with the
device latency (0.25 s at 120 ns, ~1.1 s at 532 ns), so a raw per-cell
count would inflate the top rungs 4x for the wrong reason.

Writes data/knee_counters.csv and data/provenance.json.  Run as a normal
user; reads log/ only.

A NEW RUN GOES INTO NEW FILES (spec doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md
§7.3).  The paced A4 ladder of that campaign is frozen with

    python3 .../extract_knee_counters.py --run-dir <A4 dir> --ctrl-dir <A2 dir> --tag paced

into data/knee_counters_paced.csv + data/provenance_paced.json; A2 (the same
paced ladder without the PMON) is its no-instrument control, exactly as the
2026-08-17 no-PMON run is for the default.  A non-default --run-dir without
--tag is REFUSED, so the 2026-08-17 freeze cannot be overwritten by accident.
"""
import argparse
import csv
import json
import os
import statistics as st
import subprocess
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
RUN = os.path.join(REPO, "log", "sf_cliff_two_sided", "20260817_195532",
                   "D_host_ws_knee_chapmon")
CTRL = os.path.join(REPO, "log", "sf_cliff_two_sided", "20260817_200535",
                    "D_host_ws_knee_nopmon_ctrl")
DATA = os.path.join(HERE, "data")
EVENTS = ["sf_evict", "llc_victims", "sf_lookup_e", "sf_lookup_s"]
MIB = 2 ** 20


def load(run):
    with open(os.path.join(run, "result.csv")) as f:
        rows = list(csv.DictReader(f))
    return [r for r in rows if r["arm"] == "co" and r["mode"] == "lat"
            and int(r["rc"]) == 0]


def reduce(rows):
    by = defaultdict(list)
    for r in rows:
        by[int(r["host_ws_bytes"]) / MIB].append(r)
    out = []
    for ws in sorted(by):
        cells = by[ws]
        rec = {"host_ws_mib": ws, "n_reps": len(cells),
               "latency_ns_med": st.median(float(c["latency_ns_avg"]) for c in cells),
               "h2d_per_op_med": st.median(float(c["h2d_per_op"]) for c in cells),
               "window_s_med": st.median(float(c["device_wall_seconds"]) for c in cells)}
        for ev in EVENTS:
            # The no-PMON control run leaves the cha_* columns empty.
            rates = [float(c["cha_" + ev]) / float(c["device_wall_seconds"])
                     for c in cells if c["cha_" + ev] != ""]
            rec[ev + "_per_s_med"] = st.median(rates) if rates else float("nan")
            rec[ev + "_per_s_min"] = min(rates) if rates else float("nan")
            rec[ev + "_per_s_max"] = max(rates) if rates else float("nan")
        out.append(rec)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run-dir", default=RUN,
                    help="the counter-armed ladder (default: the 2026-08-17 run)")
    ap.add_argument("--ctrl-dir", default=CTRL,
                    help="its no-instrument control ladder; 'none' to skip")
    ap.add_argument("--tag", default="",
                    help="suffix for the output files, e.g. 'paced' -> "
                         "data/knee_counters_paced.csv + provenance_paced.json")
    a = ap.parse_args()
    run = os.path.abspath(a.run_dir)
    ctrl_dir = None if a.ctrl_dir == "none" else os.path.abspath(a.ctrl_dir)
    if run != RUN and not a.tag:
        sys.exit("REFUSED: %s is not the 2026-08-17 run; freeze it into NEW "
                 "files with --tag (spec 2026-09-11 §7.3)" % run)
    sfx = "_" + a.tag if a.tag else ""
    out_csv = os.path.join(DATA, "knee_counters%s.csv" % sfx)
    out_prov = os.path.join(DATA, "provenance%s.json" % sfx)

    rows = load(run)
    recs = reduce(rows)
    if len(recs) != 13:
        sys.exit("expected 13 rungs, got %d" % len(recs))
    for r in recs:
        if r["n_reps"] < 3:
            sys.exit("rung %.2f has %d reps" % (r["host_ws_mib"], r["n_reps"]))
    if a.tag and any(c.get("cha_sf_evict", "") == "" for c in rows):
        sys.exit("REFUSED: %s has co/lat cells with no CHA counts -- was it "
                 "run with --cha-pmon?" % run)
    os.makedirs(DATA, exist_ok=True)
    cols = list(recs[0].keys())
    with open(out_csv, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        for r in recs:
            w.writerow({k: ("%.6g" % v if isinstance(v, float) else v)
                        for k, v in r.items()})

    with open(os.path.join(run, "manifest.json")) as f:
        man = json.load(f)
    # The no-instrument control of the same evening: its latency knee is the
    # check that arming the PMON did not move the knee.
    ctrl = reduce(load(ctrl_dir)) if ctrl_dir and os.path.isdir(ctrl_dir) else []
    prov = {
        "source_run_dir": run,
        "source_git_sha": man.get("git_sha") or man.get("git", {}).get("sha"),
        "cha_active_host_socket": man.get("cha_active_host_socket"),
        # spec 2026-09-11: the offered rate and prefetcher state of the
        # ladder, so the counters' workload is on the record beside them.
        "host_rate_gib_s_target": man.get("host_rate_gib_s_target"),
        "host_prefetch": man.get("host_prefetch"),
        "host_rate_admission": man.get("host_rate_admission"),
        "cells_used": len(rows),
        "rungs": len(recs),
        "counter_window": "device_wall_seconds of the measured pass "
                          "(plat_cha_shutter brackets the pass)",
        "control_run_dir": ctrl_dir if ctrl else None,
        "control_latency_ns_med": {"%.2f" % r["host_ws_mib"]: r["latency_ns_med"]
                                   for r in ctrl},
        "extracted_by": os.path.relpath(__file__, REPO),
        "extracted_at_git": subprocess.run(
            ["git", "rev-parse", "--short", "HEAD"], cwd=REPO,
            capture_output=True, text=True).stdout.strip(),
    }
    with open(out_prov, "w") as f:
        json.dump(prov, f, indent=2)
    for r in recs:
        print("%.2f MB/core  lat %6.1f  sf_evict %.3g/s  llc_victims %.3g/s  "
              "h2d/op %.4f" % (r["host_ws_mib"], r["latency_ns_med"],
                               r["sf_evict_per_s_med"], r["llc_victims_per_s_med"],
                               r["h2d_per_op_med"]))


if __name__ == "__main__":
    main()
