#!/usr/bin/env python3
"""Freeze the `rsf_ws_bwlat` read campaign into this figure's `data/`.

Run ONCE per promotion. The plot script reads only `data/`, never `log/`, so a
figure keeps rendering after the run directory is cleaned and a reviewer can
see exactly which rows are behind each point.

  python3 extract_rsf_ws_bwlat.py \
      --ac  log/rsf_ws_bwlat/sweepAC_read_20260829_031521_formal \
      --b   log/rsf_ws_bwlat/sweepB_read_20260829_003244_formal

WHAT IS SELECTED, and why it is not "all the rows":

  panels a, b   `uniform_perf_admitted` rows only (ds rev 2 section 5.4).
                That is STRICTER than rev 1's `perf_admitted`: it also
                requires that the pool did not split and that the cell's
                progress was bounded by a pacer or by the epoch-lead credit.
                Panel b's y is `uniform_progress_line_gbps` from the
                `balanced_unpaced` mode -- the rate at which the WHOLE working
                set was swept. Rev 1 plotted `achieved_line_gbps` from the
                free-running `unpaced` mode, which in a split cell is
                dominated by the fast survivors re-reading their own shards.
                THE TWO ARE NOT COMPARABLE POINT BY POINT.
  panel  c      sweep B's `primary` pass, `perf_admitted`, medianed per
                offered-load rung.
  panel  d      additionally the S0 IPQ witness must not be blind. Below the
                knee the IPQ delta IS the ambient, and a per-op ratio built
                from it is noise -- ds section 5.4 keeps that verdict separate
                from the performance one, and so does this. The filter is the
                CB_S0_IPQ bit alone, because that is the witness this panel
                plots; see the note at the panel-d block.
  split         `pool_split.csv` and `worker_balance.csv` come from the
                `unpaced` DIAGNOSTIC cells under `split_admitted`. They are
                the other half of rev 2's answer: the rungs the uniform curve
                may not use are still published, as a distribution, under
                their own verdict.

Every output carries `n`, the number of repetitions behind the point, because
panel d's coverage is thin (1-2 reps per working set) and a reader must be able
to see that without opening the run.

THE FIXED-RATE RERUN (spec doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md
§7.3) is frozen with --fixed instead of --ac/--b:

  python3 extract_rsf_ws_bwlat.py \
      --fixed log/rsf_ws_bwlat/sweepF_read_<stamp>_r128 \
      --fixed log/rsf_ws_bwlat/sweepF_read_<stamp>_r512 \
      --f0    log/rsf_ws_bwlat/sweepF0_read_<stamp>_ceiling

  It writes data/ws_fixed_r<R in Mops>.csv per F run and
  data/provenance_fixed.json, and NOTHING else: ws_latency.csv,
  ws_bandwidth.csv and provenance.json stay what the 2x2 figure and the BR
  figure read. Latency (`sample_p50_ns`) and bandwidth
  (`uniform_progress_line_gbps`) come from the SAME `fixed` cells, which is
  the point of the rerun. The admission of each cell is the reducer's own
  `fixed_classify()` -- imported, not re-typed -- so the figure cannot drift
  from `analysis/gates.csv`.
"""

import argparse
import csv
import json
import os
import statistics
import subprocess
import sys
from collections import defaultdict

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                    "..", "..", "..", "..", ".."))

PATHS = ["s0_s0dram", "s0_s1dram", "s0_hdm", "s1_hdm"]

# A LADDER POINT NEEDS REPETITIONS TO BE A CROSS-REPETITION MEDIAN.
# ds section 10.2's figure contract fixes every ladder point as a
# cross-repetition MEDIAN with a cross-repetition IQR I-bar. One admitted
# repetition has neither -- it is a single reading with a zero-width bar drawn
# as though it were a distribution. This is a contract rule, not a filter on
# values: it is applied to every ladder table alike, and the `n` column shows
# what each surviving point rests on. A rung that falls under it becomes a GAP,
# which is what the figure draws for "not measured".
MIN_REPS = 3


def load(run):
    with open(os.path.join(run, "result.csv"), newline="") as f:
        return list(csv.DictReader(f))


def num(r, k):
    v = r.get(k)
    if v is None or v == "":
        return None
    try:
        return float(v)
    except ValueError:
        return None


def q(vals):
    v = sorted(x for x in vals if x is not None)
    if not v:
        return (None, None, None, 0)
    if len(v) < 4:
        return (statistics.median(v), min(v), max(v), len(v))
    a = statistics.quantiles(v, n=4, method="inclusive")
    return (statistics.median(v), a[0], a[2], len(v))


def write(path, header, rows):
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(header)
        w.writerows(rows)
    print(f"  {os.path.basename(path)}: {len(rows)} rows")


FIXED_HEADER = ["path_id", "ws_display_mb", "n", "p50_median", "p50_q1",
                "p50_q3", "bw_median", "bw_q1", "bw_q3", "n_saturated",
                "target_line_gbps"]


def freeze_fixed(runs, f0, out):
    """Spec 2026-09-11 §7.3: one data/ws_fixed_r<R>.csv per F run."""
    sys.path.insert(0, os.path.join(REPO, "python", "experiments",
                                    "rsf_ws_bwlat"))
    import reduce as RD                      # the reducer's own rules
    prov_runs = []
    for run in runs:
        rows = RD.load(run)                  # refuses a mixed or unknown schema
        if any(int(r["schema_version"]) != 6 for r in rows):
            raise SystemExit(f"REFUSED: {run} is not schema 6 -- only an F "
                             f"run carries `fixed` cells")
        RD.fixed_classify(rows)
        with open(os.path.join(run, "manifest.json")) as f:
            man = json.load(f)
        R = float(man.get("fixed_ops_s") or 0)
        if R <= 0 or man.get("phase") != "F":
            raise SystemExit(f"REFUSED: {run} has no fixed_ops_s / phase F in "
                             f"its manifest -- was it run through "
                             f"run_rsf_ws_bwlat.py --phase F?")
        acc = defaultdict(lambda: {"p50": [], "bw": [], "sat": 0})
        for r in rows:
            if r["mode"] != RD.FIXED_MODE or r.get("pass_id") != "primary":
                continue
            k = (r["path_id"], int(r["ws_display_mb"]))
            if r.get("fixed_admitted") != 1:
                continue
            if r.get("sample_p50_ns") is not None:
                acc[k]["p50"].append(r["sample_p50_ns"])
            if r.get("uniform_progress_line_gbps") is not None:
                acc[k]["bw"].append(r["uniform_progress_line_gbps"])
            acc[k]["sat"] += 1 if r.get("fixed_saturated") == 1 else 0
        out_rows = []
        for p in PATHS:
            for ws in sorted({k[1] for k in acc if k[0] == p}):
                d = acc[(p, ws)]
                pm, pl, ph, n = q(d["p50"])
                bm, bl, bh, nb = q(d["bw"])
                if min(n, nb) < MIN_REPS:
                    continue                  # a GAP, as the contract says
                out_rows.append([p, ws, min(n, nb), f"{pm:.6g}", f"{pl:.6g}",
                                 f"{ph:.6g}", f"{bm:.6g}", f"{bl:.6g}",
                                 f"{bh:.6g}", d["sat"],
                                 f"{R * 64 / 1e9:.6g}"])
        name = f"ws_fixed_r{R / 1e6:g}.csv"
        write(os.path.join(out, name), FIXED_HEADER, out_rows)
        table = os.path.join(run, "analysis", "fixed_rate_table.csv")
        ratios = []
        if os.path.isfile(table):
            with open(table, newline="") as f:
                for t in csv.DictReader(f):
                    for k in ("ratio_min", "ratio_max"):
                        if t.get(k):
                            ratios.append(float(t[k]))
        prov_runs.append({
            "dir": run, "file": name, "fixed_ops_s": R,
            "offered_line_gbps": R * 64 / 1e9,
            "fixed_role": man.get("fixed_role"),
            "fixed_admission": man.get("fixed_admission"),
            "git_sha": man.get("git_sha"),
            "rows": len(rows),
            "fixed_cells": sum(1 for r in rows if r["mode"] == RD.FIXED_MODE),
            "fixed_admitted": sum(1 for r in rows
                                  if r.get("fixed_admitted") == 1),
            "fixed_saturated": sum(1 for r in rows
                                   if r.get("fixed_saturated") == 1),
            "delivery_ratio_min": min(ratios) if ratios else None,
            "delivery_ratio_max": max(ratios) if ratios else None,
        })
    sha = subprocess.run(["git", "rev-parse", "--short", "HEAD"],
                         capture_output=True, text=True).stdout.strip()
    prov = {
        "spec": "doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md 7.3",
        "git_sha": sha,
        "extracted_utc": subprocess.run(["date", "-u", "+%Y-%m-%dT%H:%M:%SZ"],
                                        capture_output=True,
                                        text=True).stdout.strip(),
        "f0_run": f0,
        "runs": prov_runs,
        "selection": {
            "cells": "mode == fixed, pass_id == primary, fixed_admitted == 1 "
                     "(reduce.py fixed_classify: every fatal gate passes, or "
                     "G_RATE alone fails AND the raw aggregate is >= 0.90 x "
                     "the same run's balanced_unpaced ceiling at that "
                     "(path, ws) with bin CV <= 0.10)",
            "latency": "sample_p50_ns, median over reps, IQR bar",
            "bandwidth": "uniform_progress_line_gbps of the SAME cells",
            "min_reps": MIN_REPS,
            "n_saturated": "admitted cells that are saturated; the figure "
                           "draws a rung hollow when n_saturated > n / 2",
        },
        "untouched": ["ws_latency.csv", "ws_bandwidth.csv", "provenance.json"],
    }
    with open(os.path.join(out, "provenance_fixed.json"), "w") as f:
        json.dump(prov, f, indent=2)
    print(f"  provenance_fixed.json: git {sha}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--ac", help="the sweep A+C run directory")
    ap.add_argument("--b", help="the sweep B run directory")
    ap.add_argument("--fixed", action="append", default=[],
                    help="spec 2026-09-11: an F run directory (repeatable); "
                         "replaces --ac/--b")
    ap.add_argument("--f0", default=None,
                    help="spec 2026-09-11: the F0 run that admitted them "
                         "(provenance only)")
    ap.add_argument("--out", default=os.path.join(os.path.dirname(
        os.path.abspath(__file__)), "data"))
    a = ap.parse_args()

    if a.fixed:
        if a.ac or a.b:
            raise SystemExit("REFUSED: --fixed freezes the fixed-rate rerun "
                             "only; run the --ac/--b freeze separately")
        os.makedirs(a.out, exist_ok=True)
        return freeze_fixed(a.fixed, a.f0, a.out)
    if not (a.ac and a.b):
        raise SystemExit("REFUSED: give --ac and --b (the rev-2 freeze) or "
                         "--fixed (the 2026-09-11 freeze)")

    ac, b = load(a.ac), load(a.b)
    os.makedirs(a.out, exist_ok=True)

    if ac and ac[0].get("schema_version") != "3":
        raise SystemExit(
            f"REFUSED: {a.ac} is schema {ac[0].get('schema_version')}, this "
            f"extractor freezes schema 3. Schema 1 has no "
            f"`uniform_progress_line_gbps` at all, and schema 2's G_RATE judged "
            f"the AGGREGATE rate bins rather than the uniform-progress ones "
            f"(ds rev 2 section 4.4), so its admission column is not the one "
            f"this figure selects on. Neither may be frozen here.")

    def adm(r):
        return r["perf_admitted"] == "1"

    def uni(r):
        """ds rev 2: the ONLY verdict a main-line panel may select on."""
        return r["uniform_perf_admitted"] == "1"

    def splt(r):
        return r["split_admitted"] == "1"

    # --- panels a and b: the working-set ladder --------------------------
    for name, mode, key in (
            ("ws_latency.csv", "lowrate", "sample_p50_ns"),
            ("ws_bandwidth.csv", "balanced_unpaced",
             "uniform_progress_line_gbps")):
        acc = defaultdict(list)
        for r in ac:
            if r["mode"] == mode and r["pass_id"] == "primary" and uni(r):
                v = num(r, key)
                if v is not None:
                    acc[(r["path_id"], int(float(r["ws_display_mb"])))].append(v)
        rows = []
        for p in PATHS:
            for ws in sorted({k[1] for k in acc if k[0] == p}):
                m, lo, hi, n = q(acc[(p, ws)])
                if n < MIN_REPS:
                    continue
                rows.append([p, ws, f"{m:.6g}", f"{lo:.6g}", f"{hi:.6g}", n])
        write(os.path.join(a.out, name),
              ["path_id", "ws_display_mb", "median", "q1", "q3", "n"], rows)

    # --- panel c: sweep B's offered-load curves --------------------------
    acc = defaultdict(lambda: ([], []))
    for r in b:
        if (r["path_id"] != "s0_hdm" or r["pass_id"] != "primary" or not adm(r)
                or r["unpaced"] == "1"):
            continue
        x, y = num(r, "achieved_line_gbps"), num(r, "sample_p50_ns")
        t = num(r, "target_mops")
        if None in (x, y, t):
            continue
        k = (int(float(r["ws_display_mb"])), round(t, 3))
        acc[k][0].append(x)
        acc[k][1].append(y)
    rows = []
    for (ws, t) in sorted(acc):
        xs, ys = acc[(ws, t)]
        rows.append([ws, f"{t:.6g}", f"{statistics.median(xs):.6g}",
                     f"{statistics.median(ys):.6g}", len(xs)])
    write(os.path.join(a.out, "queue.csv"),
          ["ws_display_mb", "target_mops", "achieved_line_gbps",
           "sample_p50_ns", "n"], rows)

    # --- panel d: the back-invalidation consequence ----------------------
    # THE FILTER IS THE WITNESS THIS PANEL PLOTS, NOT "no counter is blind".
    # `counter_blind` is a PER-EVENT diagnosis (ds section 5.4). This panel
    # plots S0 `TOR_INSERTS.IPQ` per operation, so the bit that matters is
    # CB_S0_IPQ. Requiring the whole mask to be zero also threw away every row
    # whose IPQ witness was clean but whose S1 SNOOPS_SENT was drowned in
    # ambient -- and on this rig S1 snoops are drowned almost always, which is
    # why rev 1's panel (d) had only 1-2 repetitions per rung. Below the knee
    # the IPQ delta genuinely IS the ambient, and those rungs still drop out,
    # which is the behaviour ds section 5.4 asks for.
    CB_S0_IPQ = 0x01                          # mirrors RSWB_CB_S0_IPQ
    acc = defaultdict(list)
    for r in ac:
        if r["path_id"] != "s0_hdm" or not adm(r):
            continue
        if int(r["counter_blind"], 0) & CB_S0_IPQ:   # not asked, not zero
            continue
        ipq, ops = num(r, "s0_tor_ipq"), num(r, "completed_ops")
        if not ipq or not ops:
            continue
        acc[int(float(r["ws_display_mb"]))].append(ipq / ops)
    rows = []
    for ws in sorted(acc):
        m, lo, hi, n = q(acc[ws])
        if n < MIN_REPS:
            continue
        rows.append([ws, f"{m:.6g}", f"{lo:.6g}", f"{hi:.6g}", n])
    write(os.path.join(a.out, "bi_per_op.csv"),
          ["ws_display_mb", "median", "q1", "q3", "n"], rows)

    # --- the split diagnostic (ds rev 2 sections 4.4, 10.2) --------------
    #
    # Rev 1 froze `worker_balance` here for ALL unpaced rows, admitted or not,
    # because the rejection was the only evidence the transition existed. Rev 2
    # keeps the spread and adds what the gate actually judges -- the
    # SAMPLER-EXCLUDED spread -- plus the fast/slow counts, so the reader sees
    # the shape of the split and not only its magnitude.
    acc = defaultdict(list)
    for r in ac:
        if r["path_id"] != "s0_hdm" or r["mode"] != "unpaced":
            continue                            # ALL rows, admitted or not:
        v = num(r, "worker_balance")            # the rejection IS the datum
        if v is not None:
            acc[int(float(r["ws_display_mb"]))].append(v)
    rows = []
    for ws in sorted(acc):
        m, lo, hi, n = q(acc[ws])
        rows.append([ws, f"{m:.6g}", f"{lo:.6g}", f"{hi:.6g}", n])
    write(os.path.join(a.out, "worker_balance.csv"),
          ["ws_display_mb", "median", "q1", "q3", "n"], rows)

    acc = defaultdict(lambda: defaultdict(list))
    for r in ac:
        if (r["path_id"] != "s0_hdm" or r["mode"] != "unpaced"
                or r["pass_id"] != "primary" or not splt(r)):
            continue
        ws = int(float(r["ws_display_mb"]))
        for k in ("worker_balance_no_sampler", "slow_worker_count",
                  "fast_worker_count", "raw_aggregate_line_gbps"):
            v = num(r, k)
            if v is not None:
                acc[ws][k].append(v)
        acc[ws]["pool_split"].append(1.0 if r["pool_split"] == "1" else 0.0)
    rows = []
    for ws in sorted(acc):
        d = acc[ws]
        bal, blo, bhi, n = q(d["worker_balance_no_sampler"])
        slow = statistics.median(d["slow_worker_count"]) \
            if d["slow_worker_count"] else None
        fast = statistics.median(d["fast_worker_count"]) \
            if d["fast_worker_count"] else None
        raw = statistics.median(d["raw_aggregate_line_gbps"]) \
            if d["raw_aggregate_line_gbps"] else None
        frac = (sum(d["pool_split"]) / len(d["pool_split"])
                if d["pool_split"] else None)
        rows.append([ws,
                     "" if bal is None else f"{bal:.6g}",
                     "" if blo is None else f"{blo:.6g}",
                     "" if bhi is None else f"{bhi:.6g}",
                     "" if slow is None else f"{slow:.6g}",
                     "" if fast is None else f"{fast:.6g}",
                     "" if frac is None else f"{frac:.6g}",
                     "" if raw is None else f"{raw:.6g}", n])
    write(os.path.join(a.out, "pool_split.csv"),
          ["ws_display_mb", "balance_no_sampler", "q1", "q3",
           "slow_workers", "fast_workers", "split_fraction",
           "raw_aggregate_line_gbps", "n"], rows)

    sha = subprocess.run(["git", "rev-parse", "--short", "HEAD"],
                         capture_output=True, text=True).stdout.strip()
    prov = {
        "git_sha": sha,
        "extracted_utc": subprocess.run(["date", "-u", "+%Y-%m-%dT%H:%M:%SZ"],
                                        capture_output=True,
                                        text=True).stdout.strip(),
        "runs": {
            "sweep_ac": {"dir": a.ac, "rows": len(ac),
                         "perf_admitted": sum(1 for r in ac if adm(r))},
            "sweep_b": {"dir": a.b, "rows": len(b),
                        "perf_admitted": sum(1 for r in b if adm(r))},
        },
        "schema_version": ac[0].get("schema_version") if ac else None,
        "selection": {
            "panels_a_b": "uniform_perf_admitted, pass_id == primary; "
                          "panel b is balanced_unpaced / "
                          "uniform_progress_line_gbps (ds rev 2 4.4)",
            "panel_c": "sweep B, s0_hdm, primary, perf_admitted, paced only",
            "panel_d": "perf_admitted AND the S0 IPQ witness not blind",
            "min_reps": MIN_REPS,
            "worker_balance": "ALL unpaced s0_hdm rows -- the rejected ones "
                              "are the transition evidence",
            "pool_split": "split_admitted unpaced s0_hdm primary rows",
        },
        "uniform_perf_admitted": sum(
            1 for r in ac if r.get("uniform_perf_admitted") == "1"),
        "lowrate_ops_s": json.load(open(os.path.join(
            a.b, "analysis", "lowrate_selection.json")))["selected_ops_s"],
    }
    with open(os.path.join(a.out, "provenance.json"), "w") as f:
        json.dump(prov, f, indent=2)
    print(f"  provenance.json: git {sha}")


if __name__ == "__main__":
    main()
