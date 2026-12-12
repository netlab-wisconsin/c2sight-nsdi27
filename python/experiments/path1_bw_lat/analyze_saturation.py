#!/usr/bin/env python3
"""analyze_saturation.py — reduce a path1 saturation run to the figure table.

Input:  a run directory from run_path1_saturation.py (p1/, p2/, ... each with
        bw.csv), or any directory containing bw.csv files.
Output: <run>/analysis/
          summary.csv       one row per (row, level, threads); median over the
                            passes with the min/max envelope kept
          gate.txt          the cache-HIT verdict, cell by cell
          provenance.json   git sha, source CSVs, the gate thresholds

The summary keeps the column names of the path2 saturation table
(`doc/writing/plots/_archive/path2/saturation/data/host_saturation.csv`) wherever the
two mean the same thing, so the two figures can share plotting code, and adds
the columns path1 needs and path2 has no use for: the per-thread stripe, and
the cache-level mix that says the run was a hit at all.

Units.  The probe reports GiB/s; the paper is decimal GB/s.  Both are in the
table, converted once here (x 1.073741824) rather than in the plot script.

The gate.  A path1 number only means "cache bandwidth" if the loads really were
served by cache, so every cell is checked twice:

  level witness   MEM_LOAD_RETIRED L3_MISS / all four, summed over the worker
                  cores, must be under MAX_L3MISS_FRAC.  Per-thread and
                  retirement-based, so another tenant on the socket cannot
                  move it.
  DRAM witness    iMC CAS reads per completed op must be under MAX_CAS_PER_OP.
                  Socket-wide, so it CAN be moved by another tenant -- it is
                  the corroborating witness, not the deciding one, and it only
                  exists on the DRAM rows (an HDM row is behind CXL.mem).

A cell that fails the level witness is kept in summary.csv with gate=FAIL
rather than dropped: a run that stopped being cache-resident is a result about
the machine, and silently deleting those rows is how a ceiling gets quoted for
a regime it was never measured in.
"""

import argparse
import csv
import glob
import json
import os
import re
import statistics
import subprocess
import sys

GIB_TO_GB = 1.073741824

MAX_L3MISS_FRAC = 0.02      # >2% of retired loads missing the LLC is not a hit
MAX_CAS_PER_OP = 0.05       # DRAM rows only; a real hit never reaches the iMC

# Retired loads per completed 64 B op, relative to the same level row's
# 1-thread value.  MEM_LOAD_RETIRED attributes a load to where the line was
# when it RETIRED, not to where the data travelled from, so a load that
# stalled and was then satisfied out of L1 retires as an L1 hit -- which is
# how the 2026-08-19 run showed l3miss/op = 0.0000 on cells that were
# demonstrably running at HDM media rate.  What those cells DO show is a
# blown-up loads/op: the loop retires many loads per line it manages to
# deliver.  This ratio is therefore the third witness, and the one that
# catches the failure the other two cannot.  See the results doc, §3.4.
MAX_LOADS_PER_OP_RATIO = 1.6

ROW_DETAIL = {
    "intraC":  "LS core -> LS DRAM",
    "interC":  "LS core -> RS DRAM (crosses UPI)",
    "interD":  "LS core -> HDM (crosses CXL)",
    "interCD": "RS core -> HDM (crosses UPI + CXL)",
}


def note(notes, key):
    """One `;key=value` field out of bw_run's notes column, as a float."""
    m = re.search(r"(?:^|;)" + re.escape(key) + r"=([-0-9.eE+]+)", notes or "")
    return float(m.group(1)) if m else float("nan")


def parse_case(case):
    """P1SAT.<row>.<level>.rd.t<N>  ->  (row, level, threads)."""
    m = re.match(r"P1SAT\.([^.]+)\.([^.]+)\.(rd|wr)\.t(\d+)$", case or "")
    if not m:
        return None
    return m.group(1), m.group(2), m.group(3), int(m.group(4))


def load(run_dir):
    cells = []
    csvs = sorted(glob.glob(os.path.join(run_dir, "*", "bw.csv"))) or \
        sorted(glob.glob(os.path.join(run_dir, "bw.csv")))
    for path in csvs:
        with open(path) as f:
            for r in csv.DictReader(f):
                p = parse_case(r.get("case"))
                if not p:
                    continue
                row, level, dirn, threads = p
                ops = float(r.get("completed_ops") or 0)
                cas = note(r["notes"], "imc_cas_rd")
                cells.append({
                    "src": path,
                    "row": row, "level": level, "dir": dirn, "threads": threads,
                    "ws_bytes": int(r.get("working_set_bytes") or 0),
                    "mops": float(r.get("complete_mops") or 0),
                    "gibs": float(r.get("equiv_gibs") or 0),
                    "op_socket": int(note(r["notes"], "op_socket")),
                    "l1": note(r["notes"], "lvl_l1_frac"),
                    "l2": note(r["notes"], "lvl_l2_frac"),
                    "l3": note(r["notes"], "lvl_l3_frac"),
                    "l3miss": note(r["notes"], "lvl_l3miss_frac"),
                    "hit": note(r["notes"], "lvl_hit_frac"),
                    "cas_per_op": (cas / ops) if (ops and cas == cas) else float("nan"),
                    "has_imc": "imc_cas_rd=" in (r["notes"] or ""),
                    # Retired loads per COMPLETED OP.  One op is one 64 B line,
                    # so this is the loop's own shape and should be flat along
                    # a level row.  It is not: see LOADS_PER_OP_RATIO below.
                    "loads_per_op": ((note(r["notes"], "lvl_l1")
                                      + note(r["notes"], "lvl_l2")
                                      + note(r["notes"], "lvl_l3")
                                      + note(r["notes"], "lvl_l3miss")) / ops)
                                    if ops else float("nan"),
                    "l3miss_per_op": (note(r["notes"], "lvl_l3miss") / ops)
                                     if ops else float("nan"),
                })
    return cells, csvs


def med(xs):
    return statistics.median(xs) if xs else float("nan")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--out-dir", default=None)
    args = ap.parse_args()

    run_dir = os.path.abspath(args.run_dir)
    out_dir = args.out_dir or os.path.join(run_dir, "analysis")
    os.makedirs(out_dir, exist_ok=True)

    cells, csvs = load(run_dir)
    if not cells:
        raise SystemExit("no P1SAT cells found under %s" % run_dir)

    groups = {}
    for c in cells:
        groups.setdefault((c["row"], c["level"], c["dir"], c["threads"]), []).append(c)

    fields = ["row", "level", "detail", "op_socket", "dir", "threads",
              "stripe_bytes", "ws_bytes", "reps",
              "mops_median", "mops_min", "mops_max",
              "gibs_median", "gibs_min", "gibs_max", "gbs_median",
              "lvl_l1_frac", "lvl_l2_frac", "lvl_l3_frac", "lvl_l3miss_frac_max",
              "l3miss_per_op_max", "loads_per_op", "loads_per_op_ratio",
              "cas_per_op_max", "gate"]

    # Per (row, level) baseline for the loads/op ratio: the 1-thread cell,
    # which is the point in each row least able to overflow anything.
    base = {}
    for (row, level, dirn, threads), g in groups.items():
        if threads == min(t for (r2, l2, d2, t) in groups
                          if (r2, l2, d2) == (row, level, dirn)):
            base[(row, level, dirn)] = med([c["loads_per_op"] for c in g])

    out_rows, gate_lines, n_fail = [], [], 0
    for key in sorted(groups, key=lambda k: (k[0], k[1], k[3])):
        row, level, dirn, threads = key
        g = groups[key]
        gibs = [c["gibs"] for c in g]
        mops = [c["mops"] for c in g]
        l3miss_max = max(c["l3miss"] for c in g)
        cas_vals = [c["cas_per_op"] for c in g
                    if c["has_imc"] and c["cas_per_op"] == c["cas_per_op"]]
        cas_max = max(cas_vals) if cas_vals else float("nan")

        lpo = med([c["loads_per_op"] for c in g])
        b = base.get((row, level, dirn), float("nan"))
        lpo_ratio = (lpo / b) if (b == b and b > 0) else float("nan")
        l3m_per_op = max(c["l3miss_per_op"] for c in g)

        why = []
        if not (l3miss_max <= MAX_L3MISS_FRAC):
            why.append("l3miss %.4f > %.4f" % (l3miss_max, MAX_L3MISS_FRAC))
        if cas_vals and cas_max > MAX_CAS_PER_OP:
            why.append("cas/op %.4f > %.4f" % (cas_max, MAX_CAS_PER_OP))
        if lpo_ratio == lpo_ratio and lpo_ratio > MAX_LOADS_PER_OP_RATIO:
            why.append("loads/op %.2fx its 1-thread value (> %.2fx): the loop "
                       "is retiring loads it is not turning into delivered "
                       "lines" % (lpo_ratio, MAX_LOADS_PER_OP_RATIO))
        gate = "PASS" if not why else "FAIL"
        if why:
            n_fail += 1
        gate_lines.append("%-9s %-10s t%-3d %s%s"
                          % (row, level, threads, gate,
                             ("  -- " + "; ".join(why)) if why else ""))

        ws = g[0]["ws_bytes"]
        out_rows.append({
            "row": row, "level": level, "detail": ROW_DETAIL.get(row, ""),
            "op_socket": "s%d" % g[0]["op_socket"], "dir": dirn,
            "threads": threads,
            "stripe_bytes": ws // threads, "ws_bytes": ws, "reps": len(g),
            "mops_median": round(med(mops), 3),
            "mops_min": round(min(mops), 3), "mops_max": round(max(mops), 3),
            "gibs_median": round(med(gibs), 4),
            "gibs_min": round(min(gibs), 4), "gibs_max": round(max(gibs), 4),
            "gbs_median": round(med(gibs) * GIB_TO_GB, 4),
            "lvl_l1_frac": round(med([c["l1"] for c in g]), 4),
            "lvl_l2_frac": round(med([c["l2"] for c in g]), 4),
            "lvl_l3_frac": round(med([c["l3"] for c in g]), 4),
            "lvl_l3miss_frac_max": round(l3miss_max, 6),
            "l3miss_per_op_max": round(l3m_per_op, 6),
            "loads_per_op": round(lpo, 4),
            "loads_per_op_ratio": ("" if lpo_ratio != lpo_ratio
                                   else round(lpo_ratio, 3)),
            "cas_per_op_max": ("" if cas_max != cas_max else round(cas_max, 5)),
            "gate": gate,
        })

    with open(os.path.join(out_dir, "summary.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(out_rows)

    with open(os.path.join(out_dir, "gate.txt"), "w") as f:
        f.write("path1 saturation cache-HIT gate\n")
        f.write("  level witness: lvl_l3miss_frac <= %.4f (deciding)\n" % MAX_L3MISS_FRAC)
        f.write("  DRAM witness : cas/op <= %.4f (corroborating, DRAM rows only)\n"
                % MAX_CAS_PER_OP)
        f.write("  loop witness : loads/op <= %.2fx the row's 1-thread value\n"
                "                 (catches the regime MEM_LOAD_RETIRED cannot "
                "-- see the results doc)\n\n" % MAX_LOADS_PER_OP_RATIO)
        f.write("\n".join(gate_lines) + "\n")
        f.write("\n%d of %d cells FAIL\n" % (n_fail, len(out_rows)))

    with open(os.path.join(out_dir, "provenance.json"), "w") as f:
        json.dump({
            "generated_by": "python/experiments/path1_bw_lat/analyze_saturation.py",
            "git_sha": subprocess.run(["git", "rev-parse", "HEAD"],
                                      capture_output=True, text=True,
                                      cwd=os.path.dirname(__file__)).stdout.strip(),
            "run_dir": run_dir,
            "source_csvs": csvs,
            "cells_read": len(cells),
            "groups": len(out_rows),
            "gate": {"max_l3miss_frac": MAX_L3MISS_FRAC,
                     "max_cas_per_op": MAX_CAS_PER_OP,
                     "max_loads_per_op_ratio": MAX_LOADS_PER_OP_RATIO,
                     "failing_groups": n_fail},
            "units": "gibs_* are GiB/s as the probe reports them; gbs_median is "
                     "decimal GB/s (x %.9f) for the paper" % GIB_TO_GB,
        }, f, indent=2)

    print("wrote %s" % os.path.join(out_dir, "summary.csv"))
    print("  %d groups from %d cells in %d CSV(s)" % (len(out_rows), len(cells), len(csvs)))
    print("  gate: %d PASS / %d FAIL" % (len(out_rows) - n_fail, n_fail))
    hdr = "%-9s %-10s %5s %8s %10s %8s %9s %9s %s" % (
        "row", "level", "thr", "wsMiB", "GB/s", "l3_frac", "l3miss/op",
        "loads/op", "gate")
    print("\n" + hdr)
    for r in out_rows:
        print("%-9s %-10s %5d %8.0f %10.2f %8.3f %9.5f %9s %s"
              % (r["row"], r["level"], r["threads"], r["ws_bytes"] / 1048576.0,
                 r["gbs_median"], r["lvl_l3_frac"], r["l3miss_per_op_max"],
                 r["loads_per_op_ratio"] or "-", r["gate"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
