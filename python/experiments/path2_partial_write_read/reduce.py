#!/usr/bin/env python3
"""Reduce Path2 partial-write/read raw files without turning signed nets into 0."""
import argparse
import csv
import json
from pathlib import Path
import statistics

PAYLOAD = {"NTWF": 64, "NTW": 32, "NCP": 32, "NCPF": 64,
           "NC": 32, "NCF": 64}


def median(xs):
    return statistics.median(xs) if xs else None


def reduce(root):
    root = Path(root)
    manifest = json.loads((root / "manifest.json").read_text())
    rows = []
    for raw in root.glob("latency/**/raw/latency.csv"):
        samples = list(csv.DictReader(raw.open()))
        if len(samples) != manifest["samples"]:
            raise ValueError(f"{raw}: expected {manifest['samples']} samples, got {len(samples)}")
        a = samples[0]["arm"]
        raw_ns = [float(x["raw_ns"]) for x in samples]
        corrected = [float(x["corrected_ns"]) for x in samples]
        rows.append({"call": raw.parent.parent.name, "arm": a,
                     "payload_bytes": PAYLOAD[a], "phase": "latency",
                     "pass": "NA", "completed_ops": len(samples),
                     "lat_raw_p50_ns": median(raw_ns),
                     "lat_corrected_p50_ns": median(corrected),
                     "lat_p95_ns": sorted(raw_ns)[int(.95*(len(raw_ns)-1))],
                     "lat_mean_ns": statistics.mean(raw_ns), "gates": "PASS"})
    for raw in root.glob("pmon/**/raw/pmon.csv"):
        values = list(csv.DictReader(raw.open()))
        if not values:
            raise ValueError(f"{raw}: no PMON rows")
        run_log = raw.parent.parent / "run.log"
        log_text = run_log.read_text(errors="replace") if run_log.exists() else ""
        cha_msr_io = values[0]["pass"].startswith("cha_") and "MSR: Input/output error" in log_text
        for v in values:
            # Deliberately preserve the sign: WORK-IDLE can honestly be negative.
            rows.append({"call": raw.parent.parent.name, "arm": v["arm"],
                         "payload_bytes": PAYLOAD[v["arm"]], "phase": "pmon",
                         "pass": v["pass"], "completed_ops": v["ops"],
                         "lat_raw_p50_ns": "", "lat_corrected_p50_ns": "",
                         "lat_p95_ns": "", "lat_mean_ns": "", "gates":
                         "FAIL_CHA_MSR_IO" if cha_msr_io else ("PASS" if
                         v["available"] == "1" and float(v["mux_frac"]) == 1 else "FAIL")})
    out = root / "result.csv"
    fields = ("call arm payload_bytes phase pass completed_ops lat_raw_p50_ns "
              "lat_corrected_p50_ns lat_p95_ns lat_mean_ns gates").split()
    with out.open("w", newline="") as f:
        w = csv.DictWriter(f, fields); w.writeheader(); w.writerows(rows)
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("campaign")
    args = ap.parse_args()
    reduce(args.campaign)


if __name__ == "__main__":
    main()
