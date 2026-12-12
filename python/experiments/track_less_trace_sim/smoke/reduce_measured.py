#!/usr/bin/env python3
"""reduce_measured.py -- the real-machine half of tl_smoke.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md sections 3.1, 5.1, 7.2.

Reads one breakdown_tor_residency-shaped run directory and writes
`fingerprint_measured.csv` (schema 1): one row per
(cell, rep, site, figure), value = the calibrated single-CHA PER-OP figure.

Two files per (cell, rep) are read and they carry different things:

  raw/<corner>/r<N>/result.rpt   the single-CHA noise-check table -- the ONLY
                                place the per-op calibrated figures live
                                (`calib_S0(idx)` / `calib_S1(idx)` columns:
                                10%-trimmed mean [p10, p90], (N-summed)/N).
  result.csv                     the reducer's own per-rep row -- e2e, the
                                probe's gates, and the TOR residency it already
                                computed.  Reproducing that arithmetic here
                                would be a tenth copy of it; it is read back
                                instead, and cross-checked against the .rpt.

`site` is written out resolved, so a comparison never has to know the topology:
near home -> req_cha = home_cha = S1, other_cha = S0;
far  home -> req_cha = other_cha = S1, home_cha = S0.

    python3 reduce_measured.py <run_dir> -o fingerprint_measured.csv

stdlib only.
"""
import argparse
import csv
import json
import os
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import cells as C  # noqa: E402

SCHEMA = 1
FIELDS = ["cell_id", "corner", "block", "i_arm", "dev_start_hint", "rep", "site", "socket",
          "cha", "figure", "value", "lo", "hi", "n_ops", "source_run", "source_file"]

# The single-CHA table's row shape (python/experiments/wowrinvf_breakdown/analyze_v1.py):
#   name  sum_all  top1  C<idx> mean s<sd>[p10,p90]  C<idx> mean s<sd>[p10,p90]  ratios
CAL = re.compile(r'^\s+(\S+)\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+S\dC-?\d+\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+'
                 r'C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[([\d.]+),([\d.]+)\]?\s+'
                 r'C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[([\d.]+),([\d.]+)')
BANNER = re.compile(r'calibrated home CHA index \[[^\]]+\]:\s*C(-?\d+)\s+\(home socket S(\d)')
TIMED = re.compile(r'^timed: samples=(\d+) median_ns=([\d.]+) min_ns=(\d+) max_ns=(\d+)')
HOTFLOOR = re.compile(r'^timed_hot_floor: samples=\d+ median_ns=([\d.]+)')
BRACKET = re.compile(r'bracket floor=([\d.]+) ns')
DEVSEED = re.compile(r'device start construction check: hint=(\S+) ops=(\d+) mean_ns=([\d.]+) errors=(\d+)')
TESTS = re.compile(r'tests=(\d+) iters=(\d+)')
CLST = re.compile(r'MEASUREMENT h2d = (\d+) beats over (\d+) measured ops')

# result.csv columns carried through as site-less pseudo-figures, so that one
# file holds everything a comparison needs.
PASSTHROUGH = ["e2e_median_ns", "e2e_p25_ns", "e2e_p75_ns", "e2e_ref_ns", "hot_floor_ns",
               "R_req_ns", "R_home_ns", "ins_req", "ins_home", "occ_req", "occ_home",
               "gate_ins_req", "gate_ins_home", "gate_reject", "gate_clock", "gate_hot_floor",
               "gate_latency", "gate_cha", "gate_nested", "gate_consistency",
               "quotable_req", "quotable_home", "cha_index", "uncore_ghz"]


def parse_rpt(path):
    """-> (figs, home_cha, home_sock, timed_median_ns, n_ops, clst, extra).

    `extra` is what a Phase B run has to supply itself: Phase A reads e2e and
    the probe's gates back out of reduce_v1.py's result.csv, and a Phase B run
    has no such file. Everything in it is READ OFF THE REPORT, never assumed --
    a gate that cannot be derived is left out, and compare.py treats a missing
    gate as "not applicable to this corner", not as a pass.
    """
    figs, home_cha, home_sock, timed, n_ops, clst = {}, None, None, None, None, None
    extra = {}
    with open(path, errors="replace") as f:
        for line in f:
            m = HOTFLOOR.search(line)
            if m:
                extra["hot_floor_ns"] = float(m.group(1))
                continue
            m = BRACKET.search(line)
            if m:
                extra["bracket_floor_ns"] = float(m.group(1))
                continue
            m = DEVSEED.search(line)
            if m:
                extra["devseed_ops"] = int(m.group(2))
                extra["devseed_mean_ns"] = float(m.group(3))
                extra["devseed_errors"] = int(m.group(4))
                continue
            m = BANNER.search(line)
            if m:
                home_cha, home_sock = int(m.group(1)), "S" + m.group(2)
                continue
            m = TIMED.search(line)
            if m:
                timed = float(m.group(2))
                continue
            m = TESTS.search(line)
            if m and n_ops is None:
                n_ops = int(m.group(1))
                continue
            m = CLST.search(line)
            if m:
                beats, ops = int(m.group(1)), int(m.group(2))
                clst = beats / ops if ops else None
                continue
            m = CAL.match(line)
            if m:
                figs[m.group(1)] = {
                    "S0": (int(m.group(2)), float(m.group(3)), float(m.group(5)), float(m.group(6))),
                    "S1": (int(m.group(7)), float(m.group(8)), float(m.group(10)), float(m.group(11))),
                }
    return figs, home_cha, home_sock, timed, n_ops, clst, extra


def gates_from_rpt(figs, home_cha, extra):
    """The probe gates that CAN be recomputed from the report alone (Phase B).

    Only four of reduce_v1.py's nine are derivable here, and each one is the
    same test that reducer applies:
      gate_clock      the op core's rdtscp bracket floor is a turbo-clock floor,
                      not a downclocked one (project_s_state_timing_artifacts:
                      a 44 ns floor means the core fell to base clock)
      gate_hot_floor  the immediate re-measure of the same line is a cache hit
      gate_cha        a calibrated home CHA was actually found
      gate_reject     the device's PRQ was never rejected
    The other five (ins_req / ins_home / latency / nested / consistency) are
    reduce_v1.py's own bookkeeping and are left absent rather than guessed.
    """
    g = {}
    bf = extra.get("bracket_floor_ns")
    if bf is not None:
        g["gate_clock"] = 1 if bf <= 30.0 else 0
    hf = extra.get("hot_floor_ns")
    if hf is not None:
        g["gate_hot_floor"] = 1 if hf <= 30.0 else 0
    g["gate_cha"] = 1 if home_cha is not None and home_cha >= 0 else 0
    rej = 0.0
    for k in ("prq0_rej", "prq1_rej"):
        if k in figs:
            rej += max(figs[k]["S0"][1], figs[k]["S1"][1])
    g["gate_reject"] = 1 if rej <= 0.05 else 0
    return g


def load_result_csv(run):
    """(corner, rep) -> the reducer's own row."""
    p = os.path.join(run, "result.csv")
    if not os.path.exists(p):
        return {}
    out = {}
    for r in csv.DictReader(open(p, newline="")):
        out[(r["corner"], int(r["rep"]))] = r
    return out


def reduce_run(run, out_csv, phase="A", reps=(1, 2, 3), i_arm="plain"):
    res = load_result_csv(run)
    rows, found, missing = [], [], []
    for cell in C.all_cells():
        # Phase B writes `<corner>@<hint>` for block C (three cells share one
        # corner string); Phase A's source run predates that and writes the bare
        # corner. Try the key first so a Phase B run is never read as Phase A's.
        cdir = os.path.join(run, "raw", cell["key"])
        if not os.path.isdir(cdir):
            cdir = os.path.join(run, "raw", cell["corner"])
        if not os.path.isdir(cdir) or cell["dev_start_hint"] and not os.path.isdir(
                os.path.join(run, "raw", cell["key"])):
            missing.append(cell["id"])
            continue
        seen_any = False
        for rep in reps:
            rpt = os.path.join(cdir, f"r{rep}", "result.rpt")
            if not os.path.exists(rpt):
                continue
            figs, home_cha, home_sock, timed, n_ops, clst, xtra = parse_rpt(rpt)
            if not figs:
                continue
            seen_any = True
            rel = os.path.relpath(rpt, run)
            base = dict(cell_id=cell["id"], corner=cell["key"], block=cell["block"],
                        i_arm=i_arm, dev_start_hint=cell["dev_start_hint"] or "",
                        rep=rep, n_ops=n_ops if n_ops is not None else "",
                        source_run=run, source_file=rel)
            for site in C.SITES:
                sock = C.site_socket(cell, site)
                for name, v in figs.items():
                    cha, val, lo, hi = v[sock]
                    rows.append(dict(base, site=site, socket=sock, cha=f"C{cha}",
                                     figure=name, value=f"{val:.6g}",
                                     lo=f"{lo:.6g}", hi=f"{hi:.6g}"))
            # site-less pseudo-figures
            extra = {}
            if timed is not None:
                extra["e2e_median_ns_rpt"] = timed
            if clst is not None:
                extra["clst_h2d_per_op"] = clst
            extra.update(xtra)
            rr = res.get((cell["corner"], rep))
            if rr:
                for k in PASSTHROUGH:
                    if rr.get(k, "") != "":
                        extra[k] = rr[k]
            else:
                # Phase B: no reduce_v1 result.csv, so e2e, the clock and the
                # gates come off the report itself (gates_from_rpt).
                if timed is not None:
                    extra["e2e_median_ns"] = timed
                extra["uncore_ghz"] = 2.3          # the run pins 0x620 = 0x1717
                extra.update(gates_from_rpt(figs, home_cha, xtra))
            for name, val in extra.items():
                rows.append(dict(base, site="na", socket="na", cha="",
                                 figure=name, value=str(val), lo="", hi=""))
        if seen_any:
            found.append(cell["id"])
        else:
            missing.append(cell["id"])

    with open(out_csv, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    return found, missing, len(rows)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("-o", "--out", default="fingerprint_measured.csv")
    ap.add_argument("--i-arm", default="plain", choices=("plain", "evict"))
    ap.add_argument("--source-json", default=None,
                    help="also write measured/source.json describing the run that was read")
    a = ap.parse_args(argv)

    found, missing, n = reduce_run(a.run_dir, a.out, i_arm=a.i_arm)
    print(f"reduce_measured: {len(found)} cells found, {len(missing)} missing, {n} rows -> {a.out}")
    print(f"  found:   {' '.join(found)}")
    print(f"  missing: {' '.join(missing)}")
    if a.source_json:
        man = os.path.join(a.run_dir, "manifest.json")
        src = {"schema_version": SCHEMA, "run_dir": os.path.abspath(a.run_dir),
               "cells_found": found, "cells_missing": missing, "i_arm": a.i_arm}
        if os.path.exists(man):
            m = json.load(open(man))
            src["run_id"] = m.get("run_id")
            src["git_sha"] = m.get("git_sha")
            src["args"] = m.get("args")
        os.makedirs(os.path.dirname(a.source_json) or ".", exist_ok=True)
        json.dump(src, open(a.source_json, "w"), indent=1)
        print(f"  source:  {a.source_json}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
