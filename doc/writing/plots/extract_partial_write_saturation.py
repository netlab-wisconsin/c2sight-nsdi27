#!/usr/bin/env python3
"""Freeze the partial-write remeasurement for the five saturation tables.

Plan: doc/specs/2026-09-11-partial-write-remeasure-plan.zh.md §8.1.
Methodology: doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md §5, §7.
Results: doc/opened_issues/partial_write_paths/README.md.

The five tables beside the host curves (P1-P4 and HDM Host Bias) gain four
payload columns for NC and NCP: 8 / 32 / 63 B are the PARTIAL opcodes and
64 B is the same-image full-line control. This script only COPIES the rows
the campaign's analysis already decided -- one per figure / condition / hint /
mask -- into each figure's data/ with a provenance file beside it. It never
computes a number and never takes one from the command line or a hand edit.

    python3 extract_partial_write_saturation.py --run log/partial_write_paths/<stamp>_remeasure
    python3 extract_partial_write_saturation.py --run <same> --check   # replay, write nothing

Freeze locations (relative to doc/writing/plots/):
    path1/saturation/data/partial_write_saturation.csv   p1 + p3
    path2/saturation/data/partial_write_saturation.csv   p2 + p4
    _archive/host_bias/saturation/data/partial_write_saturation.csv  hb_hdm_m / hb_hdm_i / hb_dram_m
each with provenance_partial_write_saturation.json.

THE SELECTION RULE (ds §5, plan §5): 2 ports, unpaced, the median of three
valid reps, in USEFUL GB/s (completed x popcount(wstrb) / active s). A group
the confirm phase proved better at a paced point carries that point instead,
and its operating_point says so. `generator_limited` rows are a lower bound
(`>=`); a group without three valid reps is `--`. Never zero, never the old
full-line number.
"""
import argparse
import csv
import hashlib
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
OUT = {
    "path1/saturation/data/partial_write_saturation.csv": ("1", "3"),
    # P2/P4 and Host Bias left the paper on 2026-09-16; their frozen copies
    # live under _archive/ and are still refreshed here.
    "path2/saturation/data/partial_write_saturation.csv": ("2", "4"),
    "_archive/host_bias/saturation/data/partial_write_saturation.csv": ("hb",),
}
FIELDS = ("figure,profile_id,condition,label,hint,mask_id,write_bytes,partial,"
          "op_expected,target_kind,useful_gbs_median,useful_gbs_min,"
          "useful_gbs_max,line_equiv_gbs_median,mops_median,mops_min,mops_max,"
          "wall_useful_gbs_median,duty_median,p1_stall_median,p0_stall_median,"
          "valid_reps,reps,saturation_status,operating_point,table_cell,"
          "placement,window_bytes,ports,rtl_timestamp,source_run,source_raw,"
          "case_ids").split(",")
MASKS = ("lo8", "lo32", "lo63", "full64")
EXPECT = {"1": 8, "2": 8, "3": 8, "4": 8, "hb": 24}   # rows per figure


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def read(path):
    with open(path) as f:
        return list(csv.DictReader(f))


def collect(run):
    src = REPO / run / "analysis" / "saturation_table_rows.csv"
    if not src.exists():
        raise SystemExit(f"{src} missing: run analyze_partial_write.py first")
    rows = read(src)
    frozen = {}
    for dest, figures in OUT.items():
        picked = [r for r in rows if r["figure"] in figures]
        for fig in figures:
            n = sum(r["figure"] == fig for r in picked)
            if n != EXPECT[fig]:
                raise SystemExit(f"figure {fig}: {n} rows in {src}, expected "
                                 f"{EXPECT[fig]} (2 hints x 4 masks per condition)")
        for r in picked:
            if r["mask_id"] not in MASKS:
                raise SystemExit(f"unexpected mask {r['mask_id']} in {src}")
        frozen[dest] = [{k: r[k] for k in FIELDS} for r in picked]
    return src, frozen


def provenance(run, src, dest, rows):
    root = REPO / run
    index = json.loads((root / "run_index.json").read_text())
    phases = {}
    for ph, attempts in index["phases"].items():
        done = [a for a in attempts if a.get("status") == "complete"]
        if done:
            a = done[-1]
            man = json.loads((REPO / a["path"] / "manifest.json").read_text())
            phases[ph] = dict(path=a["path"], result_sha256=a.get("result_sha256"),
                              summary_sha256=a.get("summary_sha256"),
                              binary_sha256=man.get("binary_sha256"),
                              git_sha=man.get("git_sha"),
                              git_dirty=man.get("git_dirty"),
                              rtl_timestamp_loaded=man.get("preflight", {}).get(
                                  "rtl_timestamp_loaded"),
                              rtl_tag_checkout=man.get("rtl_tag_checkout"))
    return {
        "generated_by": "doc/writing/plots/extract_partial_write_saturation.py",
        "command": f"python3 doc/writing/plots/extract_partial_write_saturation.py --run {run}",
        "git_sha": subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                                  capture_output=True, text=True).stdout.strip(),
        "source_run": run,
        "source_run_abs": str(root.resolve()),
        "run_index_sha256": sha256(root / "run_index.json"),
        "source_csv": str(src.relative_to(REPO)) if str(src).startswith(str(REPO)) else str(src),
        "source_csv_sha256": sha256(src),
        "phases": phases,
        "spec": index.get("spec"), "plan": index.get("plan"),
        "results_doc": "doc/opened_issues/partial_write_paths/README.md",
        "selection_rule": (
            "2 AXI ports, unpaced, median of 3 valid reps, useful GB/s = "
            "completed x popcount(wstrb) / FPGA active s; a confirm-phase "
            "best_stable point replaces unpaced only when it reproduced "
            "(> 5 % over unpaced, 3 reps); generator_limited prints '>=' ; "
            "< 3 valid reps prints '--'"),
        "units": "useful_gbs_* and line_equiv_gbs_* are SI GB/s (1e9 B/s); "
                 "mops_* are 1e6 completed writes per second; neither GB/s "
                 "is wire bandwidth",
        "opcodes": "host DRAM: nc lo8/lo32/lo63 -> WOWrInv, nc full64 -> "
                   "WOWrInvF, nc_push partial -> WrInv, nc_push full64 -> "
                   "ItoMWr (IP User Guide 2.2.2.1, pp.17-18; opcode_evidence = "
                   "ip_mapping); HDM rows are named by the interface only "
                   "(hint + target + mask), op_expected = NA",
        "rows": len(rows),
        "case_ids": sorted({c for r in rows for c in r["case_ids"].split(";") if c}),
        "cannot_say": [
            "Nothing about wire bytes: a partial write's flit cost is not "
            "measured; useful GB/s counts updated bytes only.",
            "64 B is a different opcode from 8/32/63 B, and under nc_push "
            "also a different data placement (ItoMWr pushes into the host "
            "cache, WrInv does not); the step to 64 B is not one more byte.",
            "Holder rows (P1, P3, HDM M, DRAM M) are repeated single-pass "
            "service rates over a rebuilt start state; duty and wall useful "
            "GB/s are beside them in this file.",
        ],
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", required=True,
                    help="campaign root, e.g. log/partial_write_paths/<stamp>_remeasure")
    ap.add_argument("--check", action="store_true",
                    help="replay against what is frozen now; write nothing")
    a = ap.parse_args()
    run = a.run.rstrip("/")
    src, frozen = collect(run)
    bad = 0
    for rel, rows in frozen.items():
        dest = HERE / rel
        if a.check:
            have = read(dest) if dest.exists() else []
            key = lambda r: (r["figure"], r["condition"], r["hint"], r["mask_id"])
            hv = {key(r): r for r in have}
            for r in rows:
                h = hv.get(key(r))
                same = h is not None and all(h[k] == r[k] for k in FIELDS)
                bad += not same
                print(f"{rel}  fig {r['figure']:<2} {r['condition']:<6} "
                      f"{r['label']:<3} {r['mask_id']:<6} {r['table_cell']:>7}  "
                      f"{'OK' if same else 'DIFFERS' if h else 'NEW'}")
            if len(have) != len(rows):
                bad += 1
                print(f"{rel}: frozen has {len(have)} rows, source {len(rows)}")
            continue
        with dest.open("w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=FIELDS)
            w.writeheader()
            w.writerows(rows)
        side = dest.with_name("provenance_partial_write_saturation.json")
        side.write_text(json.dumps(provenance(run, src, rel, rows), indent=2) + "\n")
        print(f"Wrote {dest} ({len(rows)} rows) and {side.name}")
    if a.check:
        print("check: %s" % ("PASS" if not bad else f"FAIL ({bad} differences)"))
        sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
