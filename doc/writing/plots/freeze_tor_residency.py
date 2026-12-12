#!/usr/bin/env python3
"""Freeze one breakdown_tor_residency run into both breakdown figures' data/.

ONE RUN FEEDS TWO FIGURES, so the freeze lives here at the plots root beside
`make_group_figs.py` rather than being copied into each figure directory.  It
writes, for each of `path1/breakdown/` (Paths 1 and 3) and `path2/breakdown/`
(Paths 2 and 4):

    data/tor_residency.csv    one row per BAR: the class, the CHA, the ns, the
                              inserts per op, and every gate's verdict
    data/provenance_tor.json  the run, the git sha, the source sha256, the
                              instrument, and what is deliberately not quoted

The plot scripts read `tor_residency.csv` and build their `TOR_RES` from it, so
no residency is hand-typed in a plot script and the two figures cannot drift
apart.  Refresh after a re-run with:

    python3 doc/writing/plots/freeze_tor_residency.py log/breakdown_tor_residency/<run_id>

SUPPLEMENT RUNS (2026-09-16).  A bar added to a figure after the base run gets
its own short run; list it after the base run and its bars are appended:

    python3 doc/writing/plots/freeze_tor_residency.py \
        log/breakdown_tor_residency/v2_matched_20260903 \
        log/breakdown_tor_residency/rdcurr_matched_20260916

A supplement may only ADD bars.  A bar that is already in an earlier run is an
error, so a supplement can never silently replace a base-run number.  Every row
carries its own `run_dir`, and provenance_tor.json lists each supplement with
its bars.

WHAT A ROW MEANS.  `R_req_ns` is Little's law over ONE class at ONE CHA --
TOR occupancy / TOR inserts / the pinned 2.3 GHz uncore clock -- i.e. the MEAN
lifetime of that class's entries in the window, not one op's duration.  It is
an INDEPENDENT OBSERVATION beside the bar, never a segment of it: a TOR entry
can outlive the requester or close before it (details in
src/experiments/breakdown_tor_residency/README.md).

WHICH HALVES REACH THE FIGURE.  `instrument_ok_*` -- inserts ~1/op, the uncore
pinned and restored, the CHA and bucket verified, and the Path-4 pair nested.
`quotable_*` additionally requires this run to reproduce the bar's own measured
total (the ds section 5 gate G4); the four HOST WRITE bars fail only that,
because their totals come from the 2026-06 sweep and this run is prefetch-off
on a different op core.  The bracket is drawn from `instrument_ok_*`, since
every residency on these figures has always come from a run other than its
bar's; the G4 status travels in the CSV and the caption.
"""
import csv, hashlib, json, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
FIGS = {"path1/breakdown": HERE / "path1/breakdown",
        "path2/breakdown": HERE / "path2/breakdown"}

COLS = ["bar", "path", "corner", "requester", "opcode", "holder", "home",
        "class_req", "socket_req", "cha", "R_req_ns", "R_req_lo_ns", "R_req_hi_ns", "ins_req",
        "class_home", "socket_home", "R_home_ns", "ins_home",
        "R_drd_ns", "R_snp_ns",
        "e2e_ns", "e2e_ref_ns", "e2e_delta_pct",
        "instrument_ok_req", "instrument_ok_home", "quotable_req", "quotable_home",
        "gate_latency", "notes", "run_dir"]


def _f(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def _rel(run_dir):
    return str(pathlib.Path(run_dir).absolute().relative_to(REPO))  # absolute, not resolve: log/ is a symlink to /data


def load(run_dir):
    """summary.csv -> {figure: [row, ...]}; the three twins carry no bar."""
    out = {k: [] for k in FIGS}
    with open(pathlib.Path(run_dir) / "summary.csv", newline="") as fh:
        for r in csv.DictReader(fh):
            if r["figure"] in out:
                r["run_dir"] = _rel(run_dir)
                out[r["figure"]].append(r)
    return out


def write_csv(fig, rows, cha):
    p = FIGS[fig] / "data" / "tor_residency.csv"
    with open(p, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(COLS)
        for r in sorted(rows, key=lambda x: (int(x["path"]), x["bar"])):
            d = _f(r["e2e_delta_pct"])
            w.writerow([
                r["bar"], r["path"], r["corner"], r["requester"], r["opcode"],
                r["holder"], r["home"], r["class_req"], r["socket_req"], cha,
                r["R_req_ns"], r["R_req_lo"], r["R_req_hi"], r["ins_req"],
                r["class_home"], r["socket_home"], r["R_home_ns"], r["ins_home"],
                r["R_drd_ns"], r["R_snp_ns"],
                r["e2e_median_ns"], r["e2e_ref_ns"], f"{d:+.1f}" if d is not None else "",
                r["instrument_ok_req"], r["instrument_ok_home"],
                r["quotable_req"], r["quotable_home"], r["gate_latency"], r["notes"],
                r["run_dir"]])
    print(f"wrote {p} ({len(rows)} bars)")


def write_provenance(fig, rows, run_dir, man, supplements=()):
    src = pathlib.Path(run_dir) / "summary.csv"
    prov = {
        "figure": fig,
        "what": "the bracket after each bar's end label: the request's own TOR residency",
        "residency_from": "Little's law, TOR_OCCUPANCY / TOR_INSERTS / the pinned uncore clock",
        "run_dir": _rel(run_dir),
        "run_id": man.get("run_id"),
        "git_sha": man.get("git_sha"),
        "probe": "bin/cacheline_state_latency --pmon-cha-calib --cha-pin 15 --cha-bucket 16",
        "driver": "python/experiments/breakdown_tor_residency/run_v1.py",
        "design_spec": "doc/specs/2026-09-03-breakdown-tor-residency-ds.zh.md",
        "results_doc": "doc/opened_issues/breakdown_tor_residency/README.md",
        "cells": len(man.get("cells", [])),
        "reps": (man.get("args") or {}).get("reps"),
        "pmon_reps": man.get("pmon_reps"),
        "cha_pin": man.get("cha_pin"),
        "cha_bucket": man.get("cha_bucket"),
        "uncore_0x620": man.get("uncore_0x620"),
        "uncore_ghz": 2.3,
        "msr_1a4_before_run": (man.get("rig") or {}).get("msr_1a4_before_run"),
        "msr_1a4_after_run": man.get("msr_1a4_after_run"),
        "passes": {
            "IA": "PASS_Q tor_occ_ia_any / tor_ins_ia_any -- TOR_OCCUPANCY|INSERTS, "
                  "umask 0x01 (iA), xtra TOR_XTRA_IA: EVERY iA request, hit and miss",
            "PRQ_NON_IOSF": "PASS_N tor_occ_prq / tor_ins_prq -- the device's D2H request",
            "RRQ": "PASS_P tor_occ_rrq_any / tor_ins_rrq_any -- umask 0x40 + TOR_XTRA_NOFILT, "
                   "any opcode; TOR_OCCUPANCY.RRQ is undocumented, alive by measurement only",
            "IPQ": "PASS_R tor_occ_ipq / tor_ins_ipq -- the holder socket's incoming snoop",
        },
        "sources": [{"path": str(src.absolute().relative_to(REPO)),
                     "sha256": hashlib.sha256(src.read_bytes()).hexdigest()}],
        "not_quoted": [
            "nothing on the device side: this run is --pmon-idle matched, which is what "
            "gives a device cell an IDLE arm at all (main.c forces WORK-only PMON for a "
            "device op), so the Path-4 device bars' home half passes both gates and is "
            "drawn.  The sentence that stood here until 2026-09-05 described the earlier "
            "spin-idle run and contradicted this one's instrument_ok_home / quotable_home.",
            "the four host WRITE bars fail G4 -- this run's e2e is 5.1-11.7 % above the "
            "2026-06 total the bar draws -- so bar and bracket come from different runs",
        ],
        "bars": [{"bar": r["bar"], "path": int(r["path"]), "corner": r["corner"],
                  "class": r["class_req"], "R_req_ns": _f(r["R_req_ns"]),
                  "R_home_ns": _f(r["R_home_ns"]),
                  "instrument_ok_req": r["instrument_ok_req"] == "1",
                  "instrument_ok_home": r["instrument_ok_home"] == "1"}
                 for r in sorted(rows, key=lambda x: (int(x["path"]), x["bar"]))],
    }
    if supplements:
        prov["supplements"] = supplements
    p = FIGS[fig] / "data" / "provenance_tor.json"
    p.write_text(json.dumps(prov, indent=1) + "\n")
    print(f"wrote {p}")


def main(run_dir, *supplement_dirs):
    man = json.loads((pathlib.Path(run_dir) / "manifest.json").read_text())
    cha = f"C{man.get('cha_pin')}"
    base = load(run_dir)
    supp = {fig: [] for fig in FIGS}
    for sd in supplement_dirs:
        sman = json.loads((pathlib.Path(sd) / "manifest.json").read_text())
        if sman.get("cha_pin") != man.get("cha_pin") or sman.get("cha_bucket") != man.get("cha_bucket"):
            sys.exit(f"{sd}: CHA pin/bucket differ from the base run -- not comparable")
        for fig, rows in load(sd).items():
            have = {r["bar"] for r in base[fig]}
            dup = sorted(r["bar"] for r in rows if r["bar"] in have)
            if dup:
                sys.exit(f"{sd}: {fig} bars already frozen from an earlier run: {dup}")
            base[fig] += rows
            if rows:
                src = pathlib.Path(sd) / "summary.csv"
                supp[fig].append({"run_dir": _rel(sd), "run_id": sman.get("run_id"),
                                  "git_sha": sman.get("git_sha"),
                                  "pmon_idle": (sman.get("args") or {}).get("pmon_idle"),
                                  "reps": (sman.get("args") or {}).get("reps"),
                                  "sha256": hashlib.sha256(src.read_bytes()).hexdigest(),
                                  "bars": sorted(r["bar"] for r in rows)})
    for fig, rows in base.items():
        if not rows:
            sys.exit(f"no rows for {fig} in {run_dir}/summary.csv")
        write_csv(fig, rows, cha)
        write_provenance(fig, rows, run_dir, man, supp[fig])
    return 0


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    sys.exit(main(*sys.argv[1:]))
