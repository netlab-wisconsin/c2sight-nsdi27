#!/usr/bin/env python3
"""
E8a reducer -- the P1 / P3 host write self-load ladder, one row per rung.

    run       log/wr_selfload/p13_host_<stamp>_<row>/{result.csv,manifest.json}
    out       log/wr_selfload/p13_host_<stamp>_analysis/p13_summary.csv
    ds        doc/specs/done/2026-08-21-ldir-bwlat-ds.zh.md section 12
    results   doc/opened_issues/wr_selfload/README.md

The probe CSV is `HI_CSV3_HEADER` (schema 3), one row per (rep, rung).  This
collapses the reps with a MEDIAN -- never a mean, never a std: a loaded write
is bimodal and a mean of a bimodal sample is a number no single write ever
takes ([[feedback_latency_plot_robust_stats]]).

WHAT THE COLUMNS MEAN, AND THE TWO THAT DO NOT MEAN WHAT THEY LOOK LIKE.

  `rfo_occ_per_op`  vcore_e0 / probe_samples -- core cycles of outstanding
                    demand-RFO time per timed store.  Divide by the core's GHz
                    for ns.  The DENOMINATOR IS THE PROBE'S OWN SAMPLE COUNT,
                    not a PMU inserts counter: this host's `perf list` has no
                    OFFCORE_REQUESTS.DEMAND_RFO and ds 12.3 refuses to invent
                    one.
  `rfo_depth`       vcore_e0 / vcore_e1 -- the mean number of RFOs in flight
                    WHILE AT LEAST ONE WAS.  It is also the check on the one
                    inferred half of the encoding: e0 and e1 are the same event
                    and umask and differ only in the cmask, so e0 >= e1 always
                    and `rfo_depth == 1.000` exactly would mean the cmask
                    inference is wrong and slot 0 is not an accumulator.
  `fwd_*`           EMPTY on a write run, and that is correct, not missing:
                    every forward witness this probe owns is a load-retirement
                    event.  The manifest says `g1_judged` false.
"""
import argparse
import csv
import glob
import json
import os
import statistics as st
import sys

ROWS = ["ldir_intraC", "ldir_interC"]
# wr_saturation/README.md section 2, 16 threads, split placement.  This is the
# GATE reference only; the runner spaces its rungs on this instrument's OWN
# unpaced ceiling, which is a different (larger) number -- see run_wr_selfload_p13.py.
E6_CEILING = {"ldir_intraC": 59.03, "ldir_interC": 41.21}
# The pressure has to reach 0.9 of E6's ceiling at the top rung (work order E8a).
G_PRESS_FRAC = 0.90

COLS = ["row", "rung", "target", "ach_gib_s", "press_frac_e6",
        "p50", "p25", "p75", "p95", "p99", "delta_p50",
        "solo_p50", "rec_p50", "n_samples", "reps_ok",
        "rfo_occ_per_op", "rfo_depth", "l1d_pend_per_op",
        "cas_rd_per_op", "imc_wr_gib", "press_stall_frac",
        "holder_late", "press_late", "press_dup", "gate_flags"]


def f(x, d=0.0):
    try:
        return float(x)
    except (TypeError, ValueError):
        return d


def med(v):
    v = [x for x in v if x is not None]
    return st.median(v) if v else None


def reduce_row(rundir):
    res = os.path.join(rundir, "result.csv")
    man = os.path.join(rundir, "manifest.json")
    if not os.path.exists(res):
        return None, None
    rows = list(csv.DictReader(open(res)))
    meta = json.load(open(man)) if os.path.exists(man) else {}
    by = {}
    for r in rows:
        by.setdefault(r["press_target_gib_s"], []).append(r)
    out = []
    for tgt, group in sorted(by.items(), key=lambda kv: f(kv[0], -1e9)):
        g = group
        occ = med([f(x["vcore_e0"]) for x in g])
        cyc = med([f(x["vcore_e1"]) for x in g])
        nsm = med([f(x["probe_samples"]) for x in g])
        l1d = med([f(x["vcore_e3"]) for x in g])
        ach = med([f(x["press_achieved_gib_s"]) for x in g])
        rowname = g[0]["row"]
        out.append({
            "row": rowname,
            "rung": tgt,
            "target": f(tgt),
            "ach_gib_s": ach,
            "press_frac_e6": (ach / E6_CEILING[rowname]) if ach else 0.0,
            "p50": med([f(x["co_p50_ns"]) for x in g]),
            "p25": med([f(x["co_p25_ns"]) for x in g]),
            "p75": med([f(x["co_p75_ns"]) for x in g]),
            "p95": med([f(x["co_p95_ns"]) for x in g]),
            "p99": med([f(x["co_p99_ns"]) for x in g]),
            "delta_p50": med([f(x["delta_p50_ns"]) for x in g]),
            "solo_p50": med([f(x["solo_p50_ns"]) for x in g]),
            "rec_p50": med([f(x["rec_p50_ns"]) for x in g]),
            "n_samples": nsm,
            "reps_ok": len(g),
            "rfo_occ_per_op": (occ / nsm) if (occ and nsm) else None,
            "rfo_depth": (occ / cyc) if (occ and cyc) else None,
            "l1d_pend_per_op": (l1d / nsm) if (l1d and nsm) else None,
            "cas_rd_per_op": med([f(x["imc_cas_rd_per_op"]) for x in g]),
            "imc_wr_gib": med([f(x["imc_wr_gib"]) for x in g]),
            "press_stall_frac": med([f(x["press_stall_frac"]) for x in g]),
            "holder_late": med([f(x["holder_late_blocks"]) for x in g]),
            "press_late": med([f(x["press_late_blocks"]) for x in g]),
            "press_dup": med([f(x["press_dup_lines"]) for x in g]),
            "gate_flags": "|".join(sorted({x["gate_flags"] for x in g})),
        })
    return out, meta


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("stamp", help="the run stamp, e.g. 20260902_212500")
    ap.add_argument("--root", default="log/wr_selfload")
    a = ap.parse_args()

    allrows, metas = [], {}
    for row in ROWS:
        d = os.path.join(a.root, "p13_host_%s_%s" % (a.stamp, row))
        if not os.path.isdir(d):
            print("[skip] %s: no such run dir" % d)
            continue
        rr, meta = reduce_row(d)
        if rr is None:
            print("[skip] %s: no result.csv" % d)
            continue
        allrows += rr
        metas[row] = {k: meta.get(k) for k in
                      ("git_sha", "probe_op", "probe_write", "press_op",
                       "press_mode", "holder_mode", "vcore_set",
                       "vcore_set_override", "g1_judged", "probe_store_off",
                       # THIS probe spells the prefetch bracket with its own
                       # two keys, not the `msr_1a4_before_run` that
                       # host_bw_lat_probe uses.  Asking for the wrong name
                       # returns None and silently loses the record that the
                       # prefetchers were off.
                       "prefetch_cpus", "prefetch_0x1a4_disabled",
                       "prefetch_0x1a4_restore")}
    if not allrows:
        sys.exit("nothing reduced")

    outdir = os.path.join(a.root, "p13_host_%s_analysis" % a.stamp)
    os.makedirs(outdir, exist_ok=True)
    csvp = os.path.join(outdir, "p13_summary.csv")
    with open(csvp, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS)
        w.writeheader()
        for r in allrows:
            w.writerow({k: ("" if r.get(k) is None else r[k]) for k in COLS})
    with open(os.path.join(outdir, "manifests.json"), "w") as fh:
        json.dump(metas, fh, indent=2)

    hdr = ("%-13s %8s %9s %7s %7s %7s %7s %8s %9s %8s %7s"
           % ("row", "target", "ach", "p25", "p50", "p75", "p95",
              "delta", "rfo/op", "depth", "press/E6"))
    print(hdr)
    print("-" * len(hdr))
    for r in allrows:
        print("%-13s %8s %9.2f %7.0f %7.0f %7.0f %7.0f %8.1f %9.1f %8.2f %7.2f"
              % (r["row"], r["rung"], r["ach_gib_s"] or 0,
                 r["p25"] or 0, r["p50"] or 0, r["p75"] or 0, r["p95"] or 0,
                 r["delta_p50"] or 0, r["rfo_occ_per_op"] or 0,
                 r["rfo_depth"] or 0, r["press_frac_e6"]))
    print("\n[gates]")
    for row in ROWS:
        rr = [r for r in allrows if r["row"] == row]
        if not rr:
            continue
        top = max(rr, key=lambda x: x["ach_gib_s"] or 0)
        print("  %-13s top rung %.2f GiB/s = %.2f of E6's %.2f  -> %s"
              % (row, top["ach_gib_s"], top["press_frac_e6"], E6_CEILING[row],
                 "PASS" if top["press_frac_e6"] >= G_PRESS_FRAC else "FAIL"))
        dup = max((r["press_dup"] or 0) for r in rr)
        print("  %-13s press_dup_lines max %g -> %s"
              % (row, dup, "PASS" if dup == 0 else "FAIL"))
        depths = [r["rfo_depth"] for r in rr if r["rfo_depth"]]
        if depths:
            print("  %-13s rfo_depth %.3f..%.3f -> %s"
                  % (row, min(depths), max(depths),
                     "cmask inference OK" if max(depths) > 1.0005
                     else "SUSPECT: slot0 == slot1, see ds 12.3"))
        flags = sorted({r["gate_flags"] for r in rr if r["gate_flags"]})
        print("  %-13s gate_flags seen: %s" % (row, flags or ["(none)"]))
    print("\n[out] %s" % csvp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
