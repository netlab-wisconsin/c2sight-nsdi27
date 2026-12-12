#!/usr/bin/env python3
"""
cxlcm_port — reduce `perf stat -a -I <ms> -x ";"` output taken around one
device_bw_lat_probe run into the ds §11.4 metrics.

Design: doc/specs/done/2026-08-21-device-bw-lat-admission-split-ds.zh.md §11.

Input: the perf CSV (one line per interval per event) plus the probe's
result.csv (for the achieved Mops reconciliation).  Output: one JSON/CSV
line per run with

    n_intervals, n_in_cell, clk, inserts, ne, full,
    ne_frac, full_frac, ne_per_insert, inserts_per_s, achieved_mops, recon

In-cell intervals are those whose INSERTS >= IN_CELL_FRAC x max(INSERTS)
(ds §11.4): boundary intervals contain idle time and are dropped.  The
per-insert metric (NE/INSERTS) is idle-insensitive; the fractions are only
meaningful on in-cell intervals.

perf -x ";" columns (perf 6.x): time, count, unit, event, run_time, pct, ...
A count of "<not counted>" / "<not supported>" is treated as missing and the
interval is dropped with a note.
"""
import argparse
import csv
import json
import statistics
import sys

IN_CELL_FRAC = 0.8

EV = {
    "clk":     "uncore_cxlcm/event=0x1,umask=0x1/",
    "inserts": "uncore_cxlcm/event=0x41,umask=0x1/",
    "ne":      "uncore_cxlcm/event=0x42,umask=0x1/",
    "full":    "uncore_cxlcm/event=0x52,umask=0x1/",
}


def parse_perf(path, events=EV):
    """-> dict time -> {key: count}; only intervals with every event present."""
    by_t = {}
    bad = 0
    inv = {v: k for k, v in events.items()}
    with open(path) as fh:
        for line in fh:
            if not line.strip() or line.startswith("#"):
                continue
            f = line.rstrip("\n").split(";")
            if len(f) < 4:
                continue
            t, cnt, ev = f[0].strip(), f[1].strip(), f[3].strip()
            if ev not in inv:
                continue
            try:
                c = int(cnt)
            except ValueError:
                bad += 1
                continue
            by_t.setdefault(float(t), {})[inv[ev]] = c
    full = {t: d for t, d in by_t.items() if len(d) == len(events)}
    return full, bad


def reduce(perf_csv, result_csv, interval_ms, events=EV, in_cell_frac=IN_CELL_FRAC):
    ivs, bad = parse_perf(perf_csv, events)
    keys = list(events)
    if not ivs:
        return {"error": "no complete intervals", "bad_counts": bad}
    mx = max(d["inserts"] for d in ivs.values())
    cell = {t: d for t, d in ivs.items() if d["inserts"] >= in_cell_frac * mx and mx > 0}
    S = {k: sum(d[k] for d in cell.values()) for k in keys}
    dt = len(cell) * interval_ms / 1000.0
    out = {
        "perf_csv": perf_csv, "n_intervals": len(ivs), "n_in_cell": len(cell),
        "bad_counts": bad, "max_inserts_per_interval": mx,
    }
    out.update({k: S[k] for k in keys})
    out["ne_frac"] = S["ne"] / S["clk"] if S["clk"] else float("nan")
    out["full_frac"] = S["full"] / S["clk"] if S["clk"] else float("nan")
    out["ne_per_insert"] = S["ne"] / S["inserts"] if S["inserts"] else float("nan")
    out["full_per_insert"] = S["full"] / S["inserts"] if S["inserts"] else float("nan")
    if "ne_data" in S:
        out["ne_data_frac"] = S["ne_data"] / S["clk"] if S["clk"] else float("nan")
    out["inserts_per_s"] = S["inserts"] / dt if dt else float("nan")
    out["box_ghz"] = S["clk"] / dt / 1e9 if dt else float("nan")
    # reconciliation against the probe's own achieved Mops (valid loaded cells)
    ach = []
    if result_csv:
        with open(result_csv, newline="") as fh:
            for r in csv.DictReader(fh):
                if r.get("valid") == "1" and float(r["rate_mops_target"]) != -1.0:
                    ach.append(float(r["achieved_mops"]))
    out["achieved_mops_median"] = statistics.median(ach) if ach else float("nan")
    out["recon"] = (out["inserts_per_s"] / 1e6 / out["achieved_mops_median"]
                    if ach and out["achieved_mops_median"] else float("nan"))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--perf", required=True)
    ap.add_argument("--result", default=None, help="the probe run's result.csv")
    ap.add_argument("--interval-ms", type=float, required=True)
    ap.add_argument("--umask-set", default="req",
                    help="req (default: INSERTS/NE/FULL.CACHE_REQ) | rsp (NE/FULL.CACHE_RSP + NE.CACHE_DATA, no inserts)")
    ap.add_argument("--label", default="")
    a = ap.parse_args(argv)
    if a.umask_set == "rsp":
        events = {
            "clk":     "uncore_cxlcm/event=0x1,umask=0x1/",
            "inserts": "uncore_cxlcm/event=0x41,umask=0x1/",   # still CACHE_REQ, for in-cell selection
            "ne":      "uncore_cxlcm/event=0x42,umask=0x2/",   # NE.CACHE_RSP
            "full":    "uncore_cxlcm/event=0x52,umask=0x2/",   # FULL.CACHE_RSP
            "ne_data": "uncore_cxlcm/event=0x42,umask=0x4/",   # NE.CACHE_DATA
        }
    else:
        events = EV
    out = reduce(a.perf, a.result, a.interval_ms, events)
    out["label"] = a.label
    out["umask_set"] = a.umask_set
    print(json.dumps(out, indent=1, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
