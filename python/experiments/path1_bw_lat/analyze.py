#!/usr/bin/env python3
"""
analyze — reduce path1 (cache-hit) host bw-lat runs to one summary CSV per row.

One input row is one (target, repetition).  One output row is one target,
reduced across repetitions to median / p25 / p75 -- the same reduction the
path2 figures use, so the two sets can be drawn on one axes.

Only cells with valid=1 are pooled.  Under --expect hit the validity gate is
the victim's own retired-load level mix (see
src/experiments/host_bw_lat/README.md), so a pooled cell is one where the
victim provably stayed in cache.

Usage:
  python3 python/experiments/path1_bw_lat/analyze.py <run-dir> [<run-dir> ...]
      [--out-dir DIR]     default: <first run dir>/../analysis
"""
import argparse
import csv
import json
import os
import statistics
import sys

GIB_TO_GB = 1.073741824    # host probes report binary GiB/s; figures state GB/s

OUT_COLS = [
    "target_bw_gib_s",
    "achieved_bw_gb_s_median", "achieved_bw_gb_s_p25", "achieved_bw_gb_s_p75",
    "lat_p50_ns_median", "lat_p50_ns_p25", "lat_p50_ns_p75",
    "lat_p95_ns_median",
    "solo_p50_ns_median", "delta_p50_ns_median",
    "l3_miss_per_hop_max", "n_valid", "n_seen",
    # The CO-RUN window's victim-core mix (schema 5).  The slot names are
    # generic; which events they carry depends on the run's --hit-vcore, and
    # the manifest's `vcore_set` is the record.  levels: L1/L2/L3 hit + L3
    # miss.  xsnp: XSNP_FWD (HitM) / XSNP_NO_FWD / XSNP_NONE + L3 miss.
    "co_l1_per_hop_median", "co_l2_per_hop_median",
    "co_l3_per_hop_median", "co_miss_per_hop_median",
]


def pct(v, q):
    """Percentile with linear interpolation; matches numpy's default."""
    if not v:
        return float("nan")
    s = sorted(v)
    if len(s) == 1:
        return s[0]
    pos = (len(s) - 1) * q
    lo = int(pos)
    hi = min(lo + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (pos - lo)


def reduce_run(run_dir):
    path = os.path.join(run_dir, "result.csv")
    cells = {}
    with open(path) as f:
        for r in csv.DictReader(f):
            if not r.get("target_bw_gib_s"):
                continue          # a torn final line from a run still writing
            key = r["target_bw_gib_s"]
            c = cells.setdefault(key, {"bw": [], "p50": [], "p95": [],
                                       "solo": [], "delta": [], "miss": [],
                                       "n_seen": 0})
            c["n_seen"] += 1
            if r.get("valid") != "1":
                continue
            c["bw"].append(float(r["achieved_bw_gib_s"]) * GIB_TO_GB)
            c["p50"].append(float(r["lat_p50_ns"]))
            c["p95"].append(float(r["lat_p95_ns"]))
            c["solo"].append(float(r["solo_before_p50_ns"]))
            c["delta"].append(float(r["delta_p50_ns"]))
            try:
                c["miss"].append(float(r["solo_l3_miss_per_hop"]))
            except (KeyError, TypeError, ValueError):
                pass
            for k in ("co_l1_per_hop", "co_l2_per_hop", "co_l3_per_hop",
                      "co_miss_per_hop"):
                try:
                    v = float(r[k])
                except (KeyError, TypeError, ValueError):
                    continue
                if v >= 0.0:          # -1 = the counters were unavailable
                    c.setdefault(k, []).append(v)
    rows = []
    for key, c in cells.items():
        if not c["p50"]:
            continue
        rows.append({
            "target_bw_gib_s": key,
            "achieved_bw_gb_s_median": "%.4f" % statistics.median(c["bw"]),
            "achieved_bw_gb_s_p25": "%.4f" % pct(c["bw"], 0.25),
            "achieved_bw_gb_s_p75": "%.4f" % pct(c["bw"], 0.75),
            "lat_p50_ns_median": "%.2f" % statistics.median(c["p50"]),
            "lat_p50_ns_p25": "%.2f" % pct(c["p50"], 0.25),
            "lat_p50_ns_p75": "%.2f" % pct(c["p50"], 0.75),
            "lat_p95_ns_median": "%.2f" % statistics.median(c["p95"]),
            "solo_p50_ns_median": "%.2f" % statistics.median(c["solo"]),
            "delta_p50_ns_median": "%.2f" % statistics.median(c["delta"]),
            "l3_miss_per_hop_max": "%.4f" % (max(c["miss"]) if c["miss"] else -1),
            "n_valid": len(c["p50"]),
            "n_seen": c["n_seen"],
        })
        for k in ("co_l1_per_hop", "co_l2_per_hop", "co_l3_per_hop",
                  "co_miss_per_hop"):
            v = c.get(k)
            rows[-1][k + "_median"] = ("%.4f" % statistics.median(v)) if v \
                                      else "-1"
    # -1 is the unpaced sentinel and belongs at the TOP of the ladder, not the
    # bottom -- sort on achieved bandwidth, which is the published axis anyway.
    rows.sort(key=lambda r: float(r["achieved_bw_gb_s_median"]))
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--out-dir", default=None)
    a = ap.parse_args()

    out_dir = a.out_dir or os.path.join(os.path.dirname(
        os.path.abspath(a.runs[0].rstrip("/"))), "analysis")
    os.makedirs(out_dir, exist_ok=True)

    prov = {}
    for run in a.runs:
        run = run.rstrip("/")
        name = os.path.basename(run)
        rows = reduce_run(run)
        out = os.path.join(out_dir, "summary_%s.csv" % name)
        with open(out, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=OUT_COLS)
            w.writeheader()
            for r in rows:
                w.writerow(r)
        dropped = sum(r["n_seen"] - r["n_valid"] for r in rows)
        prov[name] = {"run_dir": run, "cells": len(rows),
                      "reps_dropped_invalid": dropped}
        print("%-10s %2d cells -> %s%s" % (
            name, len(rows), out,
            "  (%d reps dropped as invalid)" % dropped if dropped else ""))

    with open(os.path.join(out_dir, "provenance.json"), "w") as f:
        json.dump(prov, f, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
