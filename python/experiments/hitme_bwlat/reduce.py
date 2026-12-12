#!/usr/bin/env python3
"""
python/experiments/hitme_bwlat/reduce.py

Reduce a HitMe bw-lat campaign's result.csv into the per-rung table the figure
is drawn from, plus the validity summary a reader needs beside it.

Design spec: doc/specs/2026-08-27-hitme-bwlat-ds.zh.md
Results doc: doc/opened_issues/hitme_bwlat/README.md

WHAT IT DOES NOT DO, ON PURPOSE
-------------------------------
It never drops a row.  Rows rejected by a gate carry admitted=0 and stay in
result.csv as evidence; this script REPORTS how many there are per rung and
excludes them from the curve, which is a different act from deleting them.

The per-sample latency is summarised as MEDIAN with a p25/p75 interval, never
mean +/- sd.  The TSC distribution on this box has a heavy tail -- one
descheduled sample moves a mean by more than any effect this experiment can
resolve -- so a mean would be reporting the scheduler.

The reduction is two-stage and the order matters:
  1. per CELL (one probe_path x cha_rel x rate x rep), take the median of that
     cell's admitted samples.  A cell is one construction, one window, one
     matched solo: it is the unit that either happened or did not.
  2. per RUNG, take the median over the cells' medians and the p25/p75 over
     the same.  Taking one pooled percentile over every sample instead would
     let a cell with more surviving samples outvote its siblings.

Usage:  reduce.py <campaign-base-or-run-dir> [...]
Writes <run-dir>/analysis/{curve.csv,summary.txt} and prints the summary.
"""
import csv
import os
import statistics
import sys


def pct(v, q):
    """Nearest-rank percentile of an unsorted list, the repo's definition."""
    if not v:
        return float("nan")
    s = sorted(v)
    i = int(q * (len(s) - 1) + 0.5)
    return s[max(0, min(len(s) - 1, i))]


def find_runs(root):
    out = []
    for dirpath, _dirnames, filenames in os.walk(root):
        if "result.csv" in filenames:
            out.append(dirpath)
    return sorted(out)


def load(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def load_windows(run):
    """raw/windows.csv, keyed by cell_id -> {window: row}.

    THE PURITY WITNESS LIVES HERE, NOT IN result.csv.  result.csv carries the
    LOADED window's counters, and on the same-CHA arm the loaded window's
    cha_hit is probe PLUS pressure -- the two are the same event to the
    counter, so it is not a purity figure at all and reporting it as one would
    be the single most misleading number this experiment could print.  The
    solo windows are where the probe is alone at CHA X, and windows.csv is
    where they are kept.
    """
    p = os.path.join(run, "raw", "windows.csv")
    if not os.path.exists(p):
        return {}
    out = {}
    for r in load(p):
        out.setdefault(r["cell_id"], {})[r["window"]] = r
    return out


def reduce_run(run):
    rows = load(os.path.join(run, "result.csv"))
    if not rows:
        return None
    wins = load_windows(run)

    # ---- stage 1: one median per cell -----------------------------------
    cells = {}
    for r in rows:
        key = (r["probe_path"], r["cha_rel"], r["pressure_target_frac"],
               int(r["rep"]), int(r["pass_id"]))
        c = cells.setdefault(key, {"lat": [], "delta": [], "n": 0, "adm": 0,
                                   "local": 0, "row": r})
        c["n"] += 1
        if r["admitted"] == "1":
            c["adm"] += 1
            c["lat"].append(float(r["sample_ns"]))
            c["delta"].append(float(r["delta_sample_ns"]))
        if r["probe_local_hit"] == "1":
            c["local"] += 1

    # ---- stage 2: one point per rung ------------------------------------
    rungs = {}
    for (path, rel, frac, rep, pid), c in cells.items():
        k = (path, rel, frac, pid)
        g = rungs.setdefault(k, {"cells": 0, "adm_cells": 0, "delta": [],
                                 "lat": [], "x": [], "zero": [], "cv": [],
                                 "hitop": [], "dirop": [], "leak": [],
                                 "age99": [], "samples": 0, "adm_samples": 0,
                                 "local": 0})
        g["cells"] += 1
        g["samples"] += c["n"]
        g["adm_samples"] += c["adm"]
        g["local"] += c["local"]
        r = c["row"]
        # solo-window purity (see load_windows) with the loaded-window value
        # as a fallback for phase-0 runs, which have only one window.
        w = wins.get(r["cell_id"], {})
        sb, sa = w.get("solo_before"), w.get("solo_after")
        if sb and sa:
            g["hitop"].append(0.5 * (float(sb["x_hit_work"])
                                     + float(sa["x_hit_work"])))
            g["dirop"].append(0.5 * (float(sb["x_dir_net"])
                                     + float(sa["x_dir_net"])))
        else:
            g["hitop"].append(float(r["cha_hit"]))
            g["dirop"].append(float(r["cha_dir"]))
        if sb and float(sb["mperf"]) > 0 and sa and float(sa["mperf"]) > 0:
            g.setdefault("freq", []).append(
                min(float(sb["aperf"]) / float(sb["mperf"]),
                    float(sa["aperf"]) / float(sa["mperf"])))
        g["zero"].append(float(r["pressure_zero_bin_frac"]))
        g["cv"].append(float(r["pressure_hit_cv"]))
        g["age99"].append(float(r["probe_entry_age_p99_ns"]))
        if c["adm"]:
            g["adm_cells"] += 1
            g["delta"].append(statistics.median(c["delta"]))
            g["lat"].append(statistics.median(c["lat"]))
            g["x"].append(float(r["pressure_hit_mops"]))

    os.makedirs(os.path.join(run, "analysis"), exist_ok=True)
    cpath = os.path.join(run, "analysis", "curve.csv")
    with open(cpath, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["probe_path", "cha_rel", "rate_tok", "pass_id",
                    "cells", "admitted_cells", "samples", "admitted_samples",
                    "x_hit_mops_med", "delta_ns_med", "delta_ns_p25",
                    "delta_ns_p75", "lat_ns_med",
                    "cha_hit_per_op_med", "cha_dir_per_op_med",
                    "zero_bin_max", "hit_cv_max", "entry_age_p99_max_ns",
                    "local_hit_frac", "solo_freq_ratio_min"])
        for k in sorted(rungs):
            g = rungs[k]
            w.writerow(list(k) + [
                g["cells"], g["adm_cells"], g["samples"], g["adm_samples"],
                round(statistics.median(g["x"]), 4) if g["x"] else "",
                round(statistics.median(g["delta"]), 2) if g["delta"] else "",
                round(pct(g["delta"], 0.25), 2) if g["delta"] else "",
                round(pct(g["delta"], 0.75), 2) if g["delta"] else "",
                round(statistics.median(g["lat"]), 2) if g["lat"] else "",
                round(statistics.median(g["hitop"]), 4),
                round(statistics.median(g["dirop"]), 4),
                round(max(g["zero"]), 4), round(max(g["cv"]), 4),
                round(max(g["age99"]), 0),
                round(g["local"] / g["samples"], 4) if g["samples"] else "",
                round(min(g["freq"]), 3) if g.get("freq") else "",
            ])

    lines = []
    lines.append("run: %s" % run)
    lines.append("%-8s %-5s %-8s %10s %10s %10s %9s %8s %8s %8s"
                 % ("path", "rel", "rate", "x_Mhit/s", "delta_ns",
                    "[p25,p75]", "lat_ns", "hit/op", "cells", "adm"))
    for k in sorted(rungs, key=lambda t: (t[0], t[1], t[3],
                                          statistics.median(rungs[t]["x"])
                                          if rungs[t]["x"] else -1)):
        g = rungs[k]
        if not g["delta"]:
            lines.append("%-8s %-5s %-8s %10s  NO ADMITTED CELL (%d cells, "
                         "%d samples kept as evidence)"
                         % (k[0], k[1], k[2], "", g["cells"], g["samples"]))
            continue
        lines.append("%-8s %-5s %-8s %10.3f %10.1f  [%5.1f,%5.1f] %8.1f "
                     "%8.4f %8d %8d"
                     % (k[0], k[1], k[2], statistics.median(g["x"]),
                        statistics.median(g["delta"]),
                        pct(g["delta"], 0.25), pct(g["delta"], 0.75),
                        statistics.median(g["lat"]),
                        statistics.median(g["hitop"]),
                        g["cells"], g["adm_cells"]))

    # the validity summary that must travel WITH the numbers
    worst_hit = min((statistics.median(g["hitop"]) for g in rungs.values()),
                    default=float("nan"))
    # A PARKED rung's bins are all zero BY DEFINITION -- that is what parked
    # means -- so folding them into "the worst zero-bin fraction" would report
    # the control as an instability.
    worst_zero = max((max(g["zero"]) for k, g in rungs.items()
                      if k[2] != "parked"), default=0.0)
    worst_age = max((max(g["age99"]) for g in rungs.values()), default=0.0)
    rej = sum(g["samples"] - g["adm_samples"] for g in rungs.values())
    tot = sum(g["samples"] for g in rungs.values())
    lines.append("")
    worst_freq = min((min(g["freq"]) for g in rungs.values() if g.get("freq")),
                     default=float("nan"))
    lines.append("validity: lowest SOLO-window probe hit/op %.4f | highest "
                 "loaded zero-bin fraction %.4f | highest probe entry age p99 "
                 "%.2f ms | lowest solo APERF/MPERF %.3f | %d of %d sample "
                 "rows not admitted (kept with admitted=0)"
                 % (worst_hit, worst_zero, worst_age / 1e6, worst_freq,
                    rej, tot))
    txt = "\n".join(lines) + "\n"
    with open(os.path.join(run, "analysis", "summary.txt"), "w") as f:
        f.write(txt)
    return txt


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    any_run = False
    for root in argv[1:]:
        for run in find_runs(root):
            t = reduce_run(run)
            if t:
                any_run = True
                print(t)
    if not any_run:
        print("no result.csv under: %s" % " ".join(argv[1:]))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
