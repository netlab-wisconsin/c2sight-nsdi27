#!/usr/bin/env python3
"""Reduce raw Path1/Path2 rows and reject incomplete or inconsistent points."""
import argparse
import csv
import glob
import json
import os
import statistics

REQUIRED = ("schema_version,campaign,case_id,attempt,phase,path,profile,rep,home_node,"
    "issuer_cpus,holder_cpus,threads,holders,window_bytes,holder_bytes,op_bytes,"
    "fence_kind,fence_interval_bytes,rounds,completed_ops,samples,active_s,setup_s,"
    "wall_s,duty,stored_gbs,stored_gibs,mops,wall_gbs,raw_p25_ns,raw_p50_ns,"
    "raw_p75_ns,raw_p95_ns,raw_p99_ns,raw_mean_ns,frame_p50_ns,p25_ns,p50_ns,"
    "p75_ns,p95_ns,p99_ns,mean_ns,valid,gate_failures,limiter,source_dir").split(",")


def require_row(row):
    missing = [k for k in REQUIRED if k not in row]
    if missing: raise ValueError("missing frozen columns: " + ",".join(missing))
    if row["valid"] not in ("1", "true", "True"): raise ValueError("invalid row " + row["case_id"])
    if row["phase"].startswith("bw"):
        ops, window = int(row["completed_ops"]), int(row["window_bytes"])
        rounds = int(row["rounds"])
        if ops != rounds * window // 64:
            raise ValueError(f"{row['case_id']}: completed_ops does not cover each line once per round")
    if row["phase"] == "lat" and int(row["samples"]) != 10240:
        raise ValueError(f"{row['case_id']}: latency sample count is not 10240")


def reduce(rows):
    for r in rows: require_row(r)
    groups = {}
    for r in rows:
        k = (r["phase"], r["path"], r["profile"], r["threads"], r["fence_interval_bytes"])
        groups.setdefault(k, []).append(r)
    result = []
    for k, rs in sorted(groups.items()):
        if len(rs) < 3: raise ValueError(f"{k}: fewer than three valid reps")
        metric = "p50_ns" if rs[0]["phase"] == "lat" else "stored_gbs"
        vals = [float(r[metric]) for r in rs]
        med = statistics.median(vals)
        spread = (max(vals) - min(vals)) / med if med else float("inf")
        result.append(dict(phase=k[0], path=k[1], profile=k[2], threads=k[3],
            fence_interval_bytes=k[4], metric=metric, median=med, rep_spread=spread,
            reps=len(rs), needs_extra_reps=spread > .10))
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input", help="canonical summary.csv")
    ap.add_argument("--out", default=None)
    args = ap.parse_args()
    with open(args.input, newline="") as f: rows = list(csv.DictReader(f))
    result = reduce(rows)
    out = args.out or os.path.join(os.path.dirname(args.input), "analysis", "reduced.json")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f: json.dump(result, f, indent=2)


if __name__ == "__main__":
    main()
