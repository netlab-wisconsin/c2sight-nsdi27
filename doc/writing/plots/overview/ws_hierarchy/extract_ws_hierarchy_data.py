#!/usr/bin/env python3
"""extract_ws_hierarchy_data -- freeze one ws_hierarchy run into data/.

File:        doc/writing/plots/overview/ws_hierarchy/extract_ws_hierarchy_data.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Reduces log/ws_hierarchy/<run>/ (three measured arms) plus the frozen
    device bandwidth ladder (dualport_rerun F3, previously frozen by
    mod_sf/saturation, now archived) into four CSVs the plot script reads,
    and a provenance.json naming every source with its sha256.

    Design spec: doc/specs/2026-09-03-ws-hierarchy-ds.zh.md S7.2 (schema 1).

      host_lat.csv    label,target,ws_bytes,mode,n,ns_median,ns_p25,ns_p75,
                      cas_rd_per_op,gate
      device_lat.csv  label,target,ws_bytes,mode,n,ns_median,ns_p25,ns_p75,
                      cas_rd_per_op,duty_min,gate
      host_bw.csv     label,target,ws_bytes,mode,threads,n,gbs_median,gbs_min,
                      gbs_max,cas_rd_per_op,gate
      device_bw.csv   the archived ws_residency device_ws_ladder.csv, verbatim

    host_lat: every chunk of every rep with gate=ok pools into one
    distribution per (label, ws); ns_p25/p75 are its quartiles.
    device_lat: one value per rep (1e3 / complete_mops, the FPGA frame);
    p25/p75 are the quartiles of the rep values. gate=lowduty when any rep's
    duty < 0.99.
    host_bw: one value per rep (equiv_gibs x 1.073741824 -> GB/s);
    ws_bytes is the PER-THREAD working set (the `per_thread` note), so a
    private-mode row's bw_run working_set_bytes is 32x that.

Usage:
    python3 extract_ws_hierarchy_data.py --run log/ws_hierarchy/<ts> [--run <ts2> ...] \
        [--device-bw doc/writing/plots/_archive/ws_residency/data/device_ws_ladder.csv]

    --run may be repeated: every arm file found in every run is pooled
    (the 2026-09-03 campaign plus its 256M/512M private-rung extension).
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import shutil
import statistics
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
DEFAULT_DEVICE_BW = os.path.join(REPO, "doc", "writing", "plots", "_archive",
                                 "ws_residency", "data", "device_ws_ladder.csv")
GIB_TO_GB = 1.073741824
DUTY_GATE = 0.99
LABEL_HOST = {"dram_s0": "IntraC", "dram_s1": "InterC"}
LABEL_DEV = {"dram_s1": "InterD", "dram_s0": "InterC/D"}
SIZES = {"K": 1024, "M": 1024 ** 2, "G": 1024 ** 3}


def parse_size(s):
    s = s.strip()
    return int(s[:-1]) * SIZES[s[-1].upper()] if s[-1].upper() in SIZES else int(s)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()


def quartiles(vals):
    vals = sorted(vals)
    n = len(vals)
    if n == 1:
        return vals[0], vals[0], vals[0]
    med = statistics.median(vals)
    # quartiles by linear interpolation on the sorted sample (numpy default)
    def q(p):
        pos = p * (n - 1)
        lo = int(pos)
        hi = min(lo + 1, n - 1)
        return vals[lo] + (vals[hi] - vals[lo]) * (pos - lo)
    return med, q(0.25), q(0.75)


def notes(row):
    """bw_run's notes column, as a dict.  The user's --notes string arrives
    prefixed by bw_run as `note=<string>`, so a `--notes note=wsh_bw;...`
    reads back as `note=note=wsh_bw`; the double prefix is stripped here."""
    d = dict(x.split("=", 1) for x in row["notes"].split(";") if "=" in x)
    if d.get("note", "").startswith("note="):
        d["note"] = d["note"][5:]
    return d


def rows_from(runs, rel):
    """Pool the rows of `rel` from every run that has it."""
    out = []
    for run in runs:
        p = os.path.join(run, rel)
        if os.path.exists(p):
            out += list(csv.DictReader(open(p, newline="")))
    return out


def reduce_host_lat(runs):
    out = []
    for target in ("dram_s0", "dram_s1"):
        rows = rows_from(runs, os.path.join("host_lat_%s" % target, "result.csv"))
        if not rows:
            print("  host_lat %s: no result.csv, skipped" % target)
            continue
        by_ws = {}
        for r in rows:
            by_ws.setdefault(int(r["ws_bytes"]), []).append(r)
        for ws in sorted(by_ws):
            rs = by_ws[ws]
            ok = [r for r in rs if r["gate"] == "ok"]
            gate = "ok" if len(ok) == len(rs) else "downclocked"
            use = ok or rs
            ns = [float(r["ns_per_hop"]) for r in use]
            med, p25, p75 = quartiles(ns)
            cas = statistics.median(float(r["cas_rd_per_hop"]) for r in use)
            out.append(dict(label=LABEL_HOST[target], target=target, ws_bytes=ws,
                            mode="chase", n=len(use), ns_median=round(med, 3),
                            ns_p25=round(p25, 3), ns_p75=round(p75, 3),
                            cas_rd_per_op=round(cas, 4), gate=gate))
    return out


def reduce_device_lat(runs):
    rows = [r for r in rows_from(runs, "device_lat.csv")
            if notes(r).get("note") == "wsh_lat"]
    if not rows:
        print("  device_lat: no rows, skipped")
        return []
    by = {}
    for r in rows:
        n = notes(r)
        target = r["topology"].split("->")[-1].strip()      # dram_s1
        ws = int(n.get("window_bytes") or r["working_set_bytes"])
        by.setdefault((target, ws), []).append(r)
    out = []
    for (target, ws) in sorted(by, key=lambda k: (k[0], k[1])):
        rs = by[(target, ws)]
        ns = [1e3 / float(r["complete_mops"]) for r in rs if r["complete_mops"]]
        duty = [float(notes(r).get("duty", "1")) for r in rs]
        cas = [float(notes(r).get("imc_cas_rd_per_op", "nan")) for r in rs]
        med, p25, p75 = quartiles(ns)
        out.append(dict(label=LABEL_DEV[target], target=target, ws_bytes=ws,
                        mode="serialize", n=len(ns), ns_median=round(med, 2),
                        ns_p25=round(p25, 2), ns_p75=round(p75, 2),
                        cas_rd_per_op=round(statistics.median(cas), 4),
                        duty_min=round(min(duty), 4),
                        gate="ok" if min(duty) >= DUTY_GATE else "lowduty"))
    return out


def reduce_host_bw(runs):
    rows = [r for r in rows_from(runs, "host_bw.csv")
            if notes(r).get("note") == "wsh_bw"]
    if not rows:
        print("  host_bw: no rows, skipped")
        return []
    by = {}
    for r in rows:
        n = notes(r)
        target = r["topology"].split("->")[-1].strip()
        by.setdefault((target, parse_size(n["per_thread"]), n["mode"]), []).append(r)
    out = []
    for (target, ws, mode) in sorted(by, key=lambda k: (k[0], k[1], k[2])):
        rs = by[(target, ws, mode)]
        gbs = [float(r["equiv_gibs"]) * GIB_TO_GB for r in rs]
        cas = [float(notes(r).get("imc_cas_rd_per_op", "nan")) for r in rs]
        thr = {notes(r).get("threads") for r in rs}
        share = {notes(r).get("share_window") for r in rs}
        gate = "ok"
        if mode == "share" and share != {"1"}:
            gate = "share_flag"
        if len(thr) != 1:
            gate = "threads"
        out.append(dict(label=LABEL_HOST[target], target=target, ws_bytes=ws,
                        mode=mode, threads=thr.pop(), n=len(gbs),
                        gbs_median=round(statistics.median(gbs), 3),
                        gbs_min=round(min(gbs), 3), gbs_max=round(max(gbs), 3),
                        cas_rd_per_op=round(statistics.median(cas), 4), gate=gate))
    return out


def write(name, rows, cols):
    p = os.path.join(DATA, name)
    with open(p, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    print("  wrote %s (%d rows)" % (name, len(rows)))
    return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", required=True, action="append",
                    help="log/ws_hierarchy/<ts>; repeatable, rows are pooled")
    ap.add_argument("--device-bw", default=DEFAULT_DEVICE_BW)
    a = ap.parse_args()
    runs = [os.path.abspath(r) for r in a.run]
    os.makedirs(DATA, exist_ok=True)

    hl = reduce_host_lat(runs)
    dl = reduce_device_lat(runs)
    hb = reduce_host_bw(runs)
    write("host_lat.csv", hl, ["label", "target", "ws_bytes", "mode", "n", "ns_median",
                               "ns_p25", "ns_p75", "cas_rd_per_op", "gate"])
    write("device_lat.csv", dl, ["label", "target", "ws_bytes", "mode", "n", "ns_median",
                                 "ns_p25", "ns_p75", "cas_rd_per_op", "duty_min", "gate"])
    write("host_bw.csv", hb, ["label", "target", "ws_bytes", "mode", "threads", "n",
                             "gbs_median", "gbs_min", "gbs_max", "cas_rd_per_op", "gate"])
    shutil.copyfile(a.device_bw, os.path.join(DATA, "device_bw.csv"))
    print("  copied device_bw.csv from %s" % os.path.relpath(a.device_bw, REPO))

    sha = subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                         capture_output=True, text=True).stdout.strip()
    sources = {}
    for run in runs:
        for name in ("host_lat_dram_s0/result.csv", "host_lat_dram_s1/result.csv",
                     "device_lat.csv", "device_lat_ctrl.csv", "host_bw.csv",
                     "manifest.json"):
            p = os.path.join(run, name)
            if os.path.exists(p):
                sources[os.path.relpath(p, REPO)] = sha256(p)
    sources[os.path.relpath(a.device_bw, REPO)] = sha256(a.device_bw)
    prov = {
        "figure": "overview/ws_hierarchy",
        "schema": 1,
        "runs": [os.path.relpath(r, REPO) for r in runs],
        "device_bw_source": "log/dualport_rerun/F3_20260814_010708 (ports=2, "
                            "hint=shared), frozen by mod_sf/saturation on 2026-08-14 "
                            "and copied verbatim",
        "git_sha": sha,
        "sources_sha256": sources,
        "units": {"latency": "ns (host: TSC frame; device: FPGA 400 MHz frame)",
                  "bandwidth": "GB/s decimal (host CSV GiB/s x 1.073741824)"},
        "gates": {"device_lat.duty": DUTY_GATE},
    }
    with open(os.path.join(DATA, "provenance.json"), "w") as f:
        json.dump(prov, f, indent=2)
    print("  wrote provenance.json")
    return 0


if __name__ == "__main__":
    sys.exit(main())
