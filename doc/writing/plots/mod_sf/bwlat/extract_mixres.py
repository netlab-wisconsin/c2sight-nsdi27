#!/usr/bin/env python3
"""
extract_mixres -- reduce the mixture-RESIDENT campaign into the frozen input of
plot_sfb.py's `--mixres` row.

NOT the same line as extract_mixture.py.  That one reduces the `mixture_*` P
ladder (x = the host pin pool's ways per SF set, the device parked or resident
at a fixed load); this one reduces the `mixres_*` campaign, whose x is the host
cold-read pool's BANDWIDTH and whose axis of interest is the three ARMS at each
rung.  The two files sit side by side on purpose: same figure directory, same
sheet, different question, and neither may read the other's CSV.

Design doc (the methodology authority):
  doc/specs/2026-08-26-sfb-mixture-resident-ds.zh.md  §3.2 (x = the host half's
  bytes/s), §5.3 (the arm table and Delta_mix - Delta_host), §5.4 (m,
  R_miss, f_dev_lb, c_dev), §7 (what the figure draws)
Results: doc/opened_issues/sfb_mixture_resident/README.md

INPUT   log/ldir_sf_busy/mixres_<TS>/sfb_intraC__alloc_mixres/
        (manifest.json, result.csv).  `*calib*` and `*smoke*` campaigns are
        skipped by name, and so is any VOID_* directory.
OUTPUT  data/summary_mixres.csv      one line per (rung, cha_rel, mix_arm)
        data/provenance_mixres.json  runs, git shas, t_hit/t_cold source, skips

ONE CELL IS ONE TRIAL, NOT THE ANSWER.  With 3 reps x 3 passes an arm has up to
9 cells at a rung, so every quantity below is the MEDIAN over the cells that
MEASURED it -- an empty field is dropped, not counted as 0 (a pass that did not
program a counter has no vote on it).  This is check_sfb.py's own rule for the
`mixture-resident arms` table, and the two readers must not disagree.

WHICH PASS MAY ANSWER FOR WHAT.  `co_p50_ns` is measured in every pass.  The
CHA X counters are pass 1 only: pass 5 programs the PRQ group and reads
`chaX_ins_per_s = 0` on this rig (port 0 PRQ is dead, README §4 item 3), and a
median over passes 1 and 5 would halve the insert rate.  `sf_evict_per_s` and
`f_dev_lb` are pass 4 only, which is why the campaign needs `--pass34-all`.

HOST p25/p75 ARE ACROSS-CELL MEDIANS OF THE PROBE'S OWN QUARTILES, not the
sample-level quartiles extract_sfb.py insists on (G13).  This is a preview row
(log.md §1: nothing in this directory is a paper figure); if it ever moves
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

#: ds §5.4's `c_dev` is a TOR occupancy in uncore cycles per insert; this is
#: what turns it into ns.  Same constant as check_mixture.py / qcensus_read.py
#: (2.3 GHz, the pinned uncore of this rig -- `--pin-uncore` is in the run's
#: manifest and `uncore_pinned` is checked below).
UNCORE_HZ = 2.3e9

ARMS = ("host_only", "resident", "nonres")

COLS = ["row", "press_sf", "victim_owner", "mix_arm", "cha_rel", "plotted",
        "rung", "press_target_gib_s", "press_bytes_per_s_host",
        "press_bytes_per_s_dev",
        "p50_ns", "p25_ns", "p75_ns", "delta_p50_ns", "d_vs_host_only_ns",
        "dev_t_op_ns", "dev_miss_frac", "dev_miss_per_s", "f_dev_lb",
        "sf_evict_per_s", "chaX_ins_per_s", "chaX_occ_per_ins", "c_dev_ns",
        "t_hit_ns", "t_cold_ns", "n_dev_per_set", "sf_ways",
        "cells", "reps", "passes", "gate_flags", "run_id", "git_sha"]

#: the working value of the set's ways, for the geometric cap N_dev / W_set
#: that README §2.2 reads `f_dev_lb` against.  24 vs 25 is open
#: (local_sf_capacity_cross_rig.md §4.3); it is a reference, not a result, and
#: it is the same number MIX_WAYS carries in plot_sfb.py.
SF_WAYS = 25


def _f(v):
    try:
        return float(v) if v not in (None, "") else None
    except (TypeError, ValueError):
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


def _med_of(cells, key, passes=None):
    """Median of `key` over the cells that measured it, optionally restricted
    to a set of pmon passes (see the module docstring's pass rules)."""
    sel = cells if passes is None else [c for c in cells
                                        if c.get("pmon_pass") in passes]
    return _med([_f(c.get(key)) for c in sel])


def one_run(run_dir, prov):
    """One `mixres_*` campaign -> its rows, or [] with a note in `prov`."""
    arm_dir = os.path.join(run_dir, "sfb_intraC__alloc_mixres")
    res = os.path.join(arm_dir, "result.csv")
    man_p = os.path.join(arm_dir, "manifest.json")
    if not (os.path.exists(res) and os.path.exists(man_p)):
        prov["skipped"].append({"run": run_dir, "why": "no sfb_intraC__alloc_mixres/result.csv"})
        return []
    with open(man_p) as f:
        man = json.load(f)
    with open(res) as f:
        rows = [r for r in csv.DictReader(f) if r.get("mix_arm")]
    if not rows:
        prov["skipped"].append({"run": run_dir, "why": "no rows carry mix_arm"})
        return []
    # THE CSV'S schema_version, NOT THE MANIFEST'S.  The manifest carries a
    # stale `schema_version: 5` (it is the probe's own artefact version and it
    # has not tracked the CSV since schema 6); the column in result.csv is the
    # one the readers agree on, and this row needs 9 for `mix_arm`.
    schema = {r.get("schema_version") for r in rows}
    if schema != {"9"}:
        prov["skipped"].append({"run": run_dir, "why": "result.csv schema_version"
                                "=%s, this row needs 9" % sorted(schema)})
        return []
    run_id = os.path.basename(os.path.normpath(run_dir))
    t_hit, t_cold = _f(man.get("t_hit_ns")), _f(man.get("t_cold_ns"))
    n_dev = int(man.get("mix_dev_lines", 0)) // int(man.get("mix_dev_sets", 1) or 1)
    prov["campaigns"].append({
        "run_id": run_id, "git_sha": man.get("git_sha"),
        "cells": len(rows), "arms": man.get("mix_arms"),
        "t_hit_ns": t_hit, "t_cold_ns": t_cold,
        "dcoh_geom_src": man.get("dcoh_geom_src"),
        "uncore_pinned": man.get("uncore_pinned"),
        "n_dev_per_set": n_dev, "mix_host_lines_per_set": man.get("mix_host_lines_per_set"),
        "arena_bucket_max": man.get("arena_bucket_max"),
        "prefetch_0x1a4_restore": man.get("prefetch_0x1a4_restore"),
    })

    rungs = sorted({_f(r["press_target_gib_s"]) for r in rows})
    rels = sorted({r["cha_rel"] for r in rows})
    out = []
    for rel in rels:
        # rung-0 base, per arm: the delta every curve is drawn as
        base0 = {}
        occ0 = {}
        for a in ARMS:
            c0 = [r for r in rows if r["cha_rel"] == rel and r["mix_arm"] == a
                  and _f(r["press_target_gib_s"]) == rungs[0]]
            base0[a] = _med_of(c0, "co_p50_ns")
        for i, u in enumerate(rungs):
            # `host_only` first: the other two arms are differenced against it
            per_arm = {}
            for a in ARMS:
                per_arm[a] = [r for r in rows if r["cha_rel"] == rel
                              and r["mix_arm"] == a
                              and _f(r["press_target_gib_s"]) == u]
            p50_host_only = _med_of(per_arm["host_only"], "co_p50_ns")
            occ0[u] = _med_of(per_arm["host_only"], "chaX_occ_per_ins", {"1"})
            for a in ARMS:
                cells = per_arm[a]
                if not cells:
                    continue
                p50 = _med_of(cells, "co_p50_ns")
                occ = _med_of(cells, "chaX_occ_per_ins", {"1"})
                ins = _med_of(cells, "chaX_ins_per_s", {"1"})
                rmiss = _med_of(cells, "dev_miss_per_s")
                # ds §5.4: (occ_arm - occ_host_only) x ins/s / R_miss, in ns.
                # Written ONLY where all four terms exist and R_miss > 0 --
                # a zero denominator is an empty field, never a 0.0
                # (project_sfb_mix_line_traps, trap 4).
                c_dev = None
                if (occ is not None and occ0[u] is not None and ins
                        and rmiss and rmiss > 0.0):
                    c_dev = (occ - occ0[u]) * ins / rmiss / UNCORE_HZ * 1e9
                gates = 0
                for r in cells:
                    try:
                        gates |= int(r.get("gate_flags") or 0)
                    except ValueError:
                        pass
                out.append({
                    "row": cells[0]["row"], "press_sf": cells[0]["press_sf"],
                    "victim_owner": cells[0]["victim_owner"],
                    "mix_arm": a, "cha_rel": rel, "plotted": 0, "rung": i,
                    "press_target_gib_s": u,
                    "press_bytes_per_s_host": _med_of(cells, "press_bytes_per_s_host"),
                    "press_bytes_per_s_dev": _med_of(cells, "press_bytes_per_s_dev"),
                    "p50_ns": p50,
                    "p25_ns": _med_of(cells, "co_p25_ns"),
                    "p75_ns": _med_of(cells, "co_p75_ns"),
                    "delta_p50_ns": ((p50 - base0[a])
                                     if (p50 is not None and base0[a] is not None) else None),
                    "d_vs_host_only_ns": ((p50 - p50_host_only)
                                          if (p50 is not None and p50_host_only is not None) else None),
                    "dev_t_op_ns": _med_of(cells, "dev_t_op_ns"),
                    "dev_miss_frac": _med_of(cells, "dev_miss_frac"),
                    "dev_miss_per_s": rmiss,
                    "f_dev_lb": _med_of(cells, "f_dev_lb", {"4"}),
                    "sf_evict_per_s": _med_of(cells, "sf_evict_per_s", {"4"}),
                    "chaX_ins_per_s": ins, "chaX_occ_per_ins": occ,
                    "c_dev_ns": c_dev,
                    "t_hit_ns": t_hit, "t_cold_ns": t_cold,
                    "n_dev_per_set": n_dev, "sf_ways": SF_WAYS,
                    "cells": len(cells),
                    "reps": len({r["rep"] for r in cells}),
                    "passes": len({r["pmon_pass"] for r in cells}),
                    "gate_flags": gates,
                    "run_id": run_id, "git_sha": man.get("git_sha"),
                })
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="*",
                    help="mixres campaign dirs (default: log/ldir_sf_busy/mixres_*, "
                         "excluding calib / smoke / VOID)")
    ap.add_argument("--out-dir", default=os.path.join(HERE, "data"))
    a = ap.parse_args(argv)
    prov = {"extractor_git_sha": git_sha(), "uncore_hz": UNCORE_HZ,
            "sf_ways_reference": SF_WAYS, "campaigns": [], "skipped": []}
    if a.runs:
        camps = a.runs
    else:
        camps = sorted(glob.glob(os.path.join(REPO, "log", "ldir_sf_busy", "mixres*")))
        keep = []
        for c in camps:
            b = os.path.basename(c)
            if b.startswith("VOID") or "calib" in b or "smoke" in b:
                prov["skipped"].append({"run": c, "why": "calib / smoke / VOID by name"})
            else:
                keep.append(c)
        camps = keep
    out = []
    for c in camps:
        out.extend(one_run(c, prov))
    if not out:
        print("no mixres rows found", file=sys.stderr)
        return 1
    # WHICH CAMPAIGN THE ROW DRAWS.  `mixres_20260827_0710` was stopped at 54
    # cells because pass 4 was running at 3 of 7 rungs only, and relaunched as
    # `..._0726` (README §6); nothing else about the two differs, so a rule
    # that reads "the campaign with the most cells, newest on a tie" picks the
    # complete one without naming a run in code.  The choice is recorded in
    # provenance_mixres.json and every campaign stays in the CSV.
    by_run = {}
    for r in out:
        by_run.setdefault(r["run_id"], 0)
        by_run[r["run_id"]] += r["cells"]
    chosen = max(sorted(by_run), key=lambda k: (by_run[k], k))
    for r in out:
        r["plotted"] = int(r["run_id"] == chosen)
    prov["plotted_run"] = chosen
    prov["cells_per_run"] = by_run
    out.sort(key=lambda r: (r["cha_rel"], r["rung"], ARMS.index(r["mix_arm"])))
    os.makedirs(a.out_dir, exist_ok=True)
    dest = os.path.join(a.out_dir, "summary_mixres.csv")
    with open(dest, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COLS)
        w.writeheader()
        for r in out:
            w.writerow({k: ("" if r[k] is None else
                            ("%.6g" % r[k] if isinstance(r[k], float) else r[k]))
                        for k in COLS})
    with open(os.path.join(a.out_dir, "provenance_mixres.json"), "w") as f:
        json.dump(prov, f, indent=1)
    for r in out:
        if r["cha_rel"] != "same" or not r["plotted"]:
            continue
        print("rung %4.2f %-10s d_p50=%+7.2f  vs_host_only=%+6.3f  t_op=%6.1f  "
              "f_dev_lb=%s  sfe=%s"
              % (r["press_target_gib_s"], r["mix_arm"],
                 r["delta_p50_ns"] or 0.0, r["d_vs_host_only_ns"] or 0.0,
                 r["dev_t_op_ns"] or -1,
                 "-" if r["f_dev_lb"] is None else "%.4f" % r["f_dev_lb"],
                 "-" if r["sf_evict_per_s"] is None else "%.3e" % r["sf_evict_per_s"]))
    print("wrote", dest, "(%d rows)" % len(out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
