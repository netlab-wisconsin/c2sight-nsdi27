#!/usr/bin/env python3
"""Reduce a device_admission replacement campaign to the frozen plot inputs.

Design authority: doc/specs/2026-09-08-device-allocation-replacement-ds.zh.md
section 4.4 (paired aggregation) and section 4.5 (the delivery list).

THE AGGREGATION ORDER IS FIXED AND IT IS NOT AN AVERAGE OF AVERAGES BY ACCIDENT

  1. PAIR first. Two rows form a pair only when they agree on
     (target_seed, op, B, row, rep_block, trial_index, counter_group, phase)
     and differ only in `regime`. Either arm invalid, a non-positive
     denominator or an NA metric => the paired metric DOES NOT EXIST for that
     trial. It is never filled from another trial.
  2. median over the valid pairs inside one (seed, block).
  3. median over the seeds inside that block, equally weighted.
  4. across blocks: the median, and a min-max I-bar. min-max is a RANGE, not a
     confidence interval.

  A ratio of medians taken across arms is NOT the same number as a median of
  paired ratios, and the 20 trials inside one block are NOT 20 independent
  reps. Both mistakes are named in the spec; this file is where they are
  prevented.

OUTPUT (into --out, the figure's frozen data/ directory)

  summary.csv      one row per (row, op, B, metric, panel): value, lo, hi,
                   n_valid_trials / seeds / blocks, cell_ids, counter_group
  qc.csv           every cell that did not enter the aggregation, and why
  provenance.json  the run directories, git sha, schema version, input hashes
"""
import argparse
import csv
import collections
import datetime
import hashlib
import json
import os
import statistics
import subprocess
import sys

# The metrics the figure draws, and which panel each one belongs to.
# `paired` marks the ones formed inside a trial pair rather than per arm.
ABS_METRICS = [
    ("achieved_gb_s", "a"),
    ("host_tor_mean_entries", "b"),
    ("ip_backpressure_pct", "c"),
    ("outstanding_mean", "e"),
    ("host_tor_residency_ns", "f"),
    ("host_prq_inserts_per_op", "g"),
    ("imc_cas_rd_per_op", "w"),
    ("completion_latency_mean_ns", "w"),
]
PAIRED_METRICS = [("throughput_ratio", "d"), ("throughput_delta_gb_s", "x")]

PAIR_KEY = ("row", "op", "window_bytes", "rep", "trial", "counter_group", "phase", "seed")


def fnum(s):
    if s is None or s == "":
        return None
    try:
        v = float(s)
    except ValueError:
        return None
    return None if v != v else v


def sha_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()[:16]


def load_cells(root):
    """Every result.csv under @root, plus the manifest keys the pairing needs."""
    rows, files = [], []
    for d in sorted(os.listdir(root)):
        cell = os.path.join(root, d)
        rcsv = os.path.join(cell, "result.csv")
        mani = os.path.join(cell, "manifest.json")
        if not (os.path.isdir(cell) and os.path.exists(rcsv)):
            continue
        seed = None
        if os.path.exists(mani):
            try:
                m = json.load(open(mani))
                # exp_init dumps every resolved option; the key name is the CLI
                # flag. Fall back to the directory name, which encodes it too.
                for k in ("target-seed", "target_seed"):
                    if k in m:
                        seed = int(str(m[k]).strip('"'))
                        break
                if seed is None and "options" in m:
                    seed = int(str(m["options"].get("target-seed")).strip('"'))
            except Exception:
                seed = None
        if seed is None:
            for part in d.split("__"):
                if part.startswith("s") and part[1:].isdigit():
                    seed = int(part[1:])
        files.append((rcsv, sha_of(rcsv)))
        with open(rcsv, newline="") as f:
            for r in csv.DictReader(f):
                r["seed"] = seed
                r["_cell"] = d
                r["trial"] = r["cell_id"].rsplit("_t", 1)[-1].split("_")[0]
                rows.append(r)
    return rows, files


def metric_of(r, name):
    if name == "ip_backpressure_pct":
        v = fnum(r.get("ip_backpressure_frac"))
        return None if v is None else 100.0 * v
    return fnum(r.get(name))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run", nargs="+", help="one or more log/device_admission/<stamp> directories")
    ap.add_argument("--out", required=True, help="the figure's data/ directory")
    ap.add_argument("--min-pairs", type=int, default=10,
                    help="valid pairs a (seed, block) must keep, half of the planned 20")
    args = ap.parse_args()

    rows, files = [], []
    for root in args.run:
        rr, ff = load_cells(root)
        rows += rr
        files += ff
    if not rows:
        print("REFUSED: no result.csv under %s" % ", ".join(args.run), file=sys.stderr)
        return 1

    qc = []
    # --- 1. pair -----------------------------------------------------------
    by_key = collections.defaultdict(dict)
    for r in rows:
        key = tuple(r.get(k) for k in PAIR_KEY)
        reg = r["regime"]
        if reg in by_key[key]:
            qc.append(dict(cell=r["_cell"], cell_id=r["cell_id"],
                           why="duplicate %s row for one pair key" % reg))
            continue
        by_key[key][reg] = r

    pairs, arms = [], []
    for key, d in by_key.items():
        e, f = d.get("empty_fill"), d.get("prefilled_replace")
        for reg, r in d.items():
            if r["valid"] != "1":
                qc.append(dict(cell=r["_cell"], cell_id=r["cell_id"],
                               why="invalid: " + r.get("gate_flags", "")))
        if e is None or f is None:
            for r in d.values():
                qc.append(dict(cell=r["_cell"], cell_id=r["cell_id"],
                               why="unpaired: the other arm is missing"))
            continue
        if e["valid"] != "1" or f["valid"] != "1":
            continue
        pairs.append((key, e, f))
        arms.append((key, "empty_fill", e))
        arms.append((key, "prefilled_replace", f))

    # --- 2..4. nested aggregation -----------------------------------------
    # group -> (row, op, B, metric, panel, regime) -> {block: {seed: [values]}}
    acc = collections.defaultdict(lambda: collections.defaultdict(lambda: collections.defaultdict(list)))
    ids = collections.defaultdict(set)

    def add(gk, block, seed, val, cell_id):
        if val is None:
            return
        acc[gk][block][seed].append(val)
        ids[gk].add(cell_id)

    for key, reg, r in arms:
        gk_base = (r["row"], r["op"], int(r["window_bytes"]) // 64, reg)
        for name, panel in ABS_METRICS:
            add((gk_base, name, panel), r["rep"], r["seed"], metric_of(r, name), r["cell_id"])
    for key, e, f in pairs:
        gk_base = (e["row"], e["op"], int(e["window_bytes"]) // 64, "pair")
        be, bf = metric_of(e, "achieved_gb_s"), metric_of(f, "achieved_gb_s")
        if be is None or bf is None or be <= 0:
            qc.append(dict(cell=e["_cell"], cell_id=e["cell_id"],
                           why="paired ratio has no positive denominator"))
            continue
        add((gk_base, "throughput_ratio", "d"), e["rep"], e["seed"], bf / be,
            e["cell_id"] + "|" + f["cell_id"])
        add((gk_base, "throughput_delta_gb_s", "x"), e["rep"], e["seed"], bf - be,
            e["cell_id"] + "|" + f["cell_id"])

    os.makedirs(args.out, exist_ok=True)
    out_rows = []
    for gk, blocks in sorted(acc.items(), key=lambda kv: str(kv[0])):
        (row, op, b, regime), metric, panel = gk
        block_meds, n_trials, n_seeds = [], 0, set()
        for block, seeds in sorted(blocks.items()):
            seed_meds = []
            for seed, vals in sorted(seeds.items(), key=lambda kv: str(kv[0])):
                if len(vals) < args.min_pairs:
                    qc.append(dict(cell="%s/%s/B=%d/%s" % (row, op, b, metric),
                                   cell_id="block=%s seed=%s" % (block, seed),
                                   why="only %d valid values, below --min-pairs %d"
                                       % (len(vals), args.min_pairs)))
                    continue
                seed_meds.append(statistics.median(vals))
                n_trials += len(vals)
                n_seeds.add((block, seed))
            if seed_meds:
                block_meds.append(statistics.median(seed_meds))
        if not block_meds:
            continue
        out_rows.append(dict(
            row=row, op=op, batch_lines=b, regime=regime, metric=metric, panel=panel,
            value="%.6g" % statistics.median(block_meds),
            lo="%.6g" % min(block_meds), hi="%.6g" % max(block_meds),
            n_valid_trials=n_trials, n_valid_seeds=len(n_seeds), n_valid_blocks=len(block_meds),
            counter_group="prq",
            pair_ids=";".join(sorted(ids[gk])[:4]) + (";..." if len(ids[gk]) > 4 else "")))

    with open(os.path.join(args.out, "summary.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(out_rows[0].keys()) if out_rows else
                           ["row", "op", "batch_lines", "regime", "metric", "panel",
                            "value", "lo", "hi", "n_valid_trials", "n_valid_seeds",
                            "n_valid_blocks", "counter_group", "pair_ids"])
        w.writeheader()
        for r in out_rows:
            w.writerow(r)
    with open(os.path.join(args.out, "qc.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["cell", "cell_id", "why"])
        w.writeheader()
        for r in qc:
            w.writerow(r)

    sha = subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                         text=True).stdout.strip()
    with open(os.path.join(args.out, "provenance.json"), "w") as f:
        json.dump(dict(runs=[os.path.abspath(r) for r in args.run],
                       git_sha=sha, schema_version=1,
                       reduced=datetime.datetime.now(datetime.timezone.utc).isoformat(),
                       min_pairs=args.min_pairs,
                       n_rows_in=len(rows), n_pairs=len(pairs),
                       n_summary_rows=len(out_rows), n_qc_rows=len(qc),
                       inputs=[{"path": p, "sha256_16": s} for p, s in files]),
                  f, indent=2)
    print("[reduce] %d raw rows -> %d pairs -> %d summary rows (%d QC notes)"
          % (len(rows), len(pairs), len(out_rows), len(qc)))
    print("[reduce] wrote %s/{summary.csv,qc.csv,provenance.json}" % args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
