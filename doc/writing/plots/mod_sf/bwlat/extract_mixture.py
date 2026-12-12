#!/usr/bin/env python3
"""
extract_mixture -- reduce the mixture_pressure P ladder into the frozen input
of plot_sfb.py's third row (`--mixture`).

Design doc (the methodology authority):
  doc/specs/2026-08-26-mixture-pressure-ds.zh.md  §4.2 (the plan, the CSV
  schema, which run is plotted when a P was run more than once), §5.3 (G22,
  the busy-time t_op), §5.5 (post_holds), §5.6 (f_dev_lb)
Results: doc/opened_issues/mixture_pressure/README.md §10

INPUT   log/ldir_sf_busy/mixture_<TS>/<cell>/sfb_intraC__alloc_dev_{victim,pinfit}/
        (manifest.json, result.csv, raw/cell.*.log).  VOID_* campaigns are
        skipped by name; `nonres` (band collapsed, ds §4 cell 4) is skipped
        because its x is not a P.
OUTPUT  data/summary_mixture.csv      one line per (P, campaign)
        data/provenance_mixture.json  runs, git shas, t_hit source, skips

THE READER IS THE CAMPAIGN'S OWN.  t_op (busy-time, G22), sf_evict rung 0/10,
post_holds (G18 after the co-run) and the residency call come from
check_mixture.cell_summary(); this file adds only the host bystander's p50 at
rung 0 / rung 10 and the two deltas ds §4.2 defines.

HOST p25/p75 ARE ACROSS-REP MEDIANS OF THE PROBE'S OWN QUARTILES, not the
sample-level quartiles extract_sfb.py insists on (G13).  This row is a preview
row (log.md §1: nothing in this directory is a paper figure); if it ever moves
toward the paper the sample sink must be joined the way extract_sfb.py does.
"""
import argparse
import csv
import glob
import json
import os
import statistics
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python", "experiments", "ldir_sf_busy"))
import check_mixture as cm  # noqa: E402

GEOMETRY = os.path.join(REPO, "log", "dcoh_geometry", "geom_20260825_161026",
                        "geometry.json")
COLS = ["P", "n_dev", "cell", "run_id", "campaign", "plotted",
        "t_op_ns", "t_hit_ns", "dev_delta_ns",
        "host_p50_rung0", "host_p50_rung10", "host_delta_ns",
        "host_p25_rung10", "host_p75_rung10",
        "sf_evict_per_s_rung10", "sf_evict_per_s_rung0",
        "dev_ops_per_s", "f_dev_lb", "resident", "post_holds",
        "band_bits", "git_sha"]


def _f(v):
    try:
        return float(v) if v not in (None, "") else None
    except ValueError:
        return None


def _med(xs):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else None


def git_sha():
    try:
        return subprocess.check_output(["git", "rev-parse", "--short", "HEAD"],
                                       cwd=REPO, text=True).strip()
    except Exception:
        return ""


def one_arm(arm_dir, t_hit, prov):
    campaign = os.path.basename(os.path.dirname(os.path.normpath(arm_dir)))
    cell = os.path.basename(os.path.normpath(arm_dir))
    d, man, rows = cm.read_rows(arm_dir)
    bits = man.get("arena_band_bits")
    if str(bits) != "2045":
        prov["skipped"].append({"arm": arm_dir, "why": "arena_band_bits=%s "
                                "(collapsed band, ds §4 cell 4): x is not a P" % bits})
        return None
    P = int(man["pin_ways"])
    n_dev = int(man["arena_lines"]) // int(man["arena_band_k"])
    s = cm.cell_summary(arm_dir)
    loaded = cm.loaded(rows, 4) + cm.loaded(rows, 5)
    base = cm.baseline(rows, 4) + cm.baseline(rows, 5)
    p50_10 = _med([_f(r.get("co_p50_ns")) for r in loaded])
    p50_0 = _med([_f(r.get("co_p50_ns")) for r in base])
    t_op = s["t_op_ns"]
    resident = (t_op is not None and t_op <= cm.G22_T_OP_NS)
    dev_ops = (1e9 / t_op) if t_op else None
    sfe10 = s["sf_evict_per_s"]
    f_dev_lb = (dev_ops / (dev_ops + sfe10)
                if (dev_ops and sfe10 is not None and not resident) else None)
    return {
        "P": P, "n_dev": n_dev, "cell": cell, "run_id": campaign + "/" + cell,
        "campaign": campaign, "plotted": 0,
        "t_op_ns": t_op, "t_hit_ns": t_hit,
        "dev_delta_ns": (t_op - t_hit) if t_op is not None else None,
        "host_p50_rung0": p50_0, "host_p50_rung10": p50_10,
        "host_delta_ns": (p50_10 - p50_0) if (p50_10 is not None and p50_0 is not None) else None,
        "host_p25_rung10": _med([_f(r.get("co_p25_ns")) for r in loaded]),
        "host_p75_rung10": _med([_f(r.get("co_p75_ns")) for r in loaded]),
        "sf_evict_per_s_rung10": sfe10,
        "sf_evict_per_s_rung0": s["sf_evict_per_s_rung0"],
        "dev_ops_per_s": dev_ops, "f_dev_lb": f_dev_lb,
        "resident": int(resident),
        "post_holds": ("" if not s["clst_seen"] else int(bool(s["clst_ok"]))),
        "band_bits": bits, "git_sha": man.get("git_sha"),
    }


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="*",
                    help="mixture campaign dirs (default: log/ldir_sf_busy/mixture_*)")
    ap.add_argument("--out-dir", default=os.path.join(HERE, "data"))
    ap.add_argument("--geometry", default=GEOMETRY)
    a = ap.parse_args(argv)
    camps = a.runs or sorted(glob.glob(os.path.join(REPO, "log", "ldir_sf_busy", "mixture_*")))
    camps = [c for c in camps if not os.path.basename(c).startswith("VOID")]
    with open(a.geometry) as f:
        geo = json.load(f)
    t_hit = float(geo["owned"]["t_hit"])
    prov = {"extractor_git_sha": git_sha(), "geometry": a.geometry,
            "t_hit_ns": t_hit, "campaigns": [], "skipped": []}
    out = []
    for c in camps:
        for arm in sorted(glob.glob(os.path.join(c, "*", ""))):
            if not glob.glob(os.path.join(arm, "sfb_intraC__*", "result.csv")):
                continue
            r = one_arm(arm, t_hit, prov)
            if r:
                out.append(r)
                prov["campaigns"].append({"run_id": r["run_id"], "P": r["P"],
                                          "git_sha": r["git_sha"]})
    # ds §4.2: one P run more than once -> the NEWEST campaign is plotted
    newest = {}
    for r in out:
        if r["P"] not in newest or r["campaign"] > newest[r["P"]]:
            newest[r["P"]] = r["campaign"]
    for r in out:
        r["plotted"] = int(r["campaign"] == newest[r["P"]])
    out.sort(key=lambda r: (r["P"], r["campaign"]))
    os.makedirs(a.out_dir, exist_ok=True)
    dest = os.path.join(a.out_dir, "summary_mixture.csv")
    with open(dest, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COLS)
        w.writeheader()
        for r in out:
            w.writerow({k: ("" if r[k] is None else
                            ("%.4f" % r[k] if isinstance(r[k], float) else r[k]))
                        for k in COLS})
    with open(os.path.join(a.out_dir, "provenance_mixture.json"), "w") as f:
        json.dump(prov, f, indent=1)
    for r in out:
        print("P=%2d %-7s %-24s t_op=%6.1f dev_d=%+7.1f host_d=%+6.2f sfe10=%.3g plotted=%d"
              % (r["P"], r["cell"], r["campaign"], r["t_op_ns"] or -1,
                 r["dev_delta_ns"] or 0, r["host_delta_ns"] or 0,
                 r["sf_evict_per_s_rung10"] or 0, r["plotted"]))
    print("wrote", dest)
    return 0


if __name__ == "__main__":
    sys.exit(main())
