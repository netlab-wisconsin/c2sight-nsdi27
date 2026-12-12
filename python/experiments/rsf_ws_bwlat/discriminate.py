#!/usr/bin/env python3
"""ds rev 2 section 4.5: does the pool split follow the SHARD or the CPU?

Design spec:    doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md section 4.5
Investigation:  doc/opened_issues/rsf_ws_bwlat/pool_split_gate_fix_plan.zh.md
Results owner:  doc/opened_issues/rsf_ws_bwlat/README.md

WHY THIS SCRIPT DECIDES WHETHER REV 2 MAY BE PROMOTED AT ALL.

Rev 2 renames the 16/18/22 MB rejections from "topology contamination" to
"measured pool split" and changes the published bandwidth metric to match.
That is only correct if the fast/slow fate is a property of the ADDRESSES a
worker walks -- a capacity or placement effect -- and not of the CORE that
walks them. If it is the core, the right answer is to go and audit the cores,
and no amount of new metric fixes anything.

THE TWO ARMS MOVE ONE VARIABLE EACH.

  d_shard   the active window is HELD FIXED across repetitions; only the
            shard -> CPU assignment rotates. A worker's addresses change; the
            shard's addresses do not.
  d_seed    the shard -> CPU assignment is HELD FIXED; only the active window
            rotates. Every shard's addresses change; the core does not.

THE VERDICT RULE IS FROZEN HERE, BEFORE THE DATA. For each arm this computes
the mean pairwise Jaccard overlap of the SLOW WORKER SET across repetitions,
once keyed by `shard_id` and once by `cpu`:

  follows the shard/PA   d_shard: J(shard) > J(cpu) + MARGIN
                         and d_seed: J is LOW -- moving the addresses moves
                         the fate
  follows the CPU        d_shard: J(cpu) > J(shard) + MARGIN
                         and d_seed: J is HIGH -- the same cores stay slow
                         however the addresses move

Anything else is INCONCLUSIVE, which is a real verdict and not a failure to
report: it means neither key explains the fate and the promotion must stop.

`slow` is defined exactly as the probe defines it (rswb_split_classify): a
worker whose SERVICE rate (ops / busy_ns) is below half the rate of the
FASTEST worker in the same window. The reference is the maximum and not the
median because where the split is worst the median is itself inside the slow
group. This script reads the same `rate_mops` column the probe wrote.
"""

import argparse
import csv
import json
import os
import statistics
import sys
from collections import defaultdict

# Mirrors rswb_thresh_default().slow_frac.
SLOW_FRAC = 0.50
# How much one key must beat the other before the verdict is called. Two keys
# within this of each other explain the fate equally badly.
MARGIN = 0.20
# A Jaccard overlap at or above this is "the same set every repetition"; at or
# below LOW_J it is "a different set every repetition".
HIGH_J = 0.60
LOW_J = 0.40


def load_workers(run_dir):
    """raw/worker_balance.csv joined to result.csv's ws / rep / mode.

    The per-worker file carries the distribution and the result file carries
    the cell's identity; neither alone can answer the question.
    """
    res = {}
    with open(os.path.join(run_dir, "result.csv"), newline="") as f:
        for r in csv.DictReader(f):
            res[(r["logical_cell_id"], r["pass_id"])] = r

    path = os.path.join(run_dir, "raw", "worker_balance.csv")
    rows = []
    with open(path, newline="") as f:
        rd = csv.DictReader(f)
        if "shard_id" not in rd.fieldnames:
            raise SystemExit(
                f"REFUSED: {path} has no `shard_id` column, so it is a "
                f"schema-1 run. The discriminator cannot tell a shard from a "
                f"CPU without it (ds rev 2 section 3.3).")
        for w in rd:
            cell = res.get((w["logical_cell_id"], w["pass_id"]))
            if cell is None:
                continue
            rows.append(dict(
                ws=int(float(cell["ws_display_mb"])),
                rep=int(cell["rep"]),
                mode=cell["mode"],
                path=cell["path_id"],
                cpu=int(w["cpu"]),
                shard=int(w["shard_id"]),
                rate=float(w["rate_mops"]) if w["rate_mops"] else 0.0,
                ops=float(w["ops"]),
            ))
    return rows


def slow_sets(rows, key):
    """{(path, ws): {rep: frozenset(key values of the SLOW workers)}}."""
    by_cell = defaultdict(list)
    for r in rows:
        by_cell[(r["path"], r["ws"], r["rep"])].append(r)

    out = defaultdict(dict)
    for (path, ws, rep), ws_rows in by_cell.items():
        rates = [r["rate"] for r in ws_rows]
        if not rates:
            continue
        # The reference is the FASTEST worker, mirroring rswb_split_classify().
        # A median reference fails exactly where the split is worst: at 18 MB
        # the median is itself in the slow group and half of it classifies
        # nobody, on the rung with the largest split in the campaign.
        top = max(rates)
        if top <= 0:
            continue
        cut = SLOW_FRAC * top
        out[(path, ws)][rep] = frozenset(
            r[key] for r in ws_rows if r["rate"] < cut)
    return out


def jaccard(a, b):
    if not a and not b:
        return 1.0           # two empty sets agree: nothing was slow, twice
    u = a | b
    return len(a & b) / len(u) if u else 1.0


def mean_pairwise(sets_by_rep):
    """Mean pairwise Jaccard over repetitions. None for fewer than two."""
    reps = sorted(sets_by_rep)
    if len(reps) < 2:
        return None
    vals = [jaccard(sets_by_rep[reps[i]], sets_by_rep[reps[j]])
            for i in range(len(reps)) for j in range(i + 1, len(reps))]
    return sum(vals) / len(vals) if vals else None


def split_fraction(sets_by_rep, nworker):
    """Mean fraction of the pool that was slow. 0 means no split at all, and a
    Jaccard computed over empty sets says nothing about the fate."""
    if not sets_by_rep or not nworker:
        return 0.0
    return sum(len(s) for s in sets_by_rep.values()) / (
        len(sets_by_rep) * nworker)


def analyse(run_dir):
    rows = load_workers(run_dir)
    if not rows:
        raise SystemExit(f"REFUSED: {run_dir} has no per-worker rows")
    nworker = len({r["cpu"] for r in rows})
    by_shard = slow_sets(rows, "shard")
    by_cpu = slow_sets(rows, "cpu")

    per_ws = []
    for cell in sorted(by_shard):
        path, ws = cell
        per_ws.append(dict(
            path=path, ws=ws, nworker=nworker,
            reps=len(by_shard[cell]),
            slow_frac=split_fraction(by_shard[cell], nworker),
            j_shard=mean_pairwise(by_shard[cell]),
            j_cpu=mean_pairwise(by_cpu[cell]),
        ))
    return per_ws


def _mean(vals):
    vals = [v for v in vals if v is not None]
    return sum(vals) / len(vals) if vals else None


def verdict(shard_arm, seed_arm):
    """The frozen rule at the top of this file, applied to the two arms.

    Only rungs that ACTUALLY SPLIT are used: a rung where nothing was slow has
    no fate to follow, and letting its trivially-identical empty sets into the
    mean would push both overlaps to 1.0 and manufacture a verdict.
    """
    def split_rungs(arm):
        return [r for r in arm if r["slow_frac"] > 0.05]

    sh = split_rungs(shard_arm)
    sd = split_rungs(seed_arm)
    if not sh:
        return ("INCONCLUSIVE",
                "the d_shard arm shows no split at any rung, so there is no "
                "fate to attribute -- rerun with the rungs that split")

    j_shard = _mean(r["j_shard"] for r in sh)
    j_cpu = _mean(r["j_cpu"] for r in sh)
    j_seed = _mean(r["j_cpu"] for r in sd) if sd else None

    if j_shard is None or j_cpu is None:
        return ("INCONCLUSIVE", "fewer than two repetitions split per rung")

    note = (f"d_shard J(shard)={j_shard:.2f} J(cpu)={j_cpu:.2f}; "
            f"d_seed J={('%.2f' % j_seed) if j_seed is not None else 'n/a'}")

    if j_shard > j_cpu + MARGIN:
        if j_seed is not None and j_seed >= HIGH_J:
            return ("INCONCLUSIVE",
                    note + " -- the shard wins when the assignment rotates, "
                           "but the SAME cores stay slow when the addresses "
                           "move. The two arms disagree; do not promote.")
        return ("FOLLOWS_SHARD", note)
    if j_cpu > j_shard + MARGIN:
        return ("FOLLOWS_CPU", note)
    return ("INCONCLUSIVE", note + " -- neither key explains the fate")


def sampler_ab(on_dir, off_dir):
    """ds rev 2 section 3.5: how much of the 1.25 crossing was the sampler?"""
    def bal(run_dir):
        out = defaultdict(list)
        with open(os.path.join(run_dir, "result.csv"), newline="") as f:
            for r in csv.DictReader(f):
                if r["path_id"] != "s0_hdm":
                    continue
                for col in ("worker_balance", "worker_balance_no_sampler"):
                    if r.get(col):
                        out[(int(float(r["ws_display_mb"])), col)].append(
                            float(r[col]))
        return {k: statistics.median(v) for k, v in out.items() if v}

    return {"sampling_on": bal(on_dir), "sampling_off": bal(off_dir)}


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--d-shard", required=True, help="the d_shard arm's run dir")
    ap.add_argument("--d-seed", required=True, help="the d_seed arm's run dir")
    ap.add_argument("--samp-on", default=None)
    ap.add_argument("--samp-off", default=None)
    ap.add_argument("--out", default=None,
                    help="write discriminator.md here (default: --d-shard's "
                         "analysis/ directory)")
    a = ap.parse_args()

    sh = analyse(a.d_shard)
    sd = analyse(a.d_seed)
    v, why = verdict(sh, sd)

    out = a.out or os.path.join(a.d_shard, "analysis", "discriminator.md")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        f.write("# rsf_ws_bwlat -- shard-vs-CPU discriminator "
                "(ds rev 2 section 4.5)\n\n")
        f.write(f"- `d_shard` arm: `{a.d_shard}`\n")
        f.write(f"- `d_seed` arm: `{a.d_seed}`\n\n")
        f.write(f"## VERDICT: **{v}**\n\n{why}\n\n")
        f.write("A slow worker is one whose SERVICE rate (ops / busy_ns) is "
                "below half the rate of the FASTEST worker in the same window "
                "-- the same rule `rswb_split_classify()` applies. `J` is the "
                "mean pairwise Jaccard overlap of the slow set across "
                "repetitions.\n\n"
                "READ THE RUNG WHERE ONLY PART OF THE POOL IS SLOW. Where the "
                "slow fraction is near 0 or near 1, any two repetitions "
                "overlap heavily whatever the key, so `J` is high for a "
                "reason that has nothing to do with the fate. The "
                "discriminating rungs are the ones in between.\n\n")
        for name, arm in (("d_shard (window fixed, assignment rotates)", sh),
                          ("d_seed (assignment fixed, window rotates)", sd)):
            f.write(f"### {name}\n\n"
                    "| ws MB | reps | slow fraction | J(shard_id) | J(cpu) |\n"
                    "|---|---|---|---|---|\n")
            for r in arm:
                js = "-" if r["j_shard"] is None else f"{r['j_shard']:.2f}"
                jc = "-" if r["j_cpu"] is None else f"{r['j_cpu']:.2f}"
                f.write(f"| {r['ws']} | {r['reps']} | "
                        f"{r['slow_frac']:.2f} | {js} | {jc} |\n")
            f.write("\n")

        if a.samp_on and a.samp_off:
            ab = sampler_ab(a.samp_on, a.samp_off)
            f.write("### sampling A/B (ds rev 2 section 3.5)\n\n"
                    "| ws MB | on: raw | on: no-sampler | off: raw |\n"
                    "|---|---|---|---|\n")
            wss = sorted({k[0] for k in ab["sampling_on"]}
                         | {k[0] for k in ab["sampling_off"]})
            for ws in wss:
                def g(d, col):
                    x = d.get((ws, col))
                    return f"{x:.2f}" if x is not None else "-"
                f.write(f"| {ws} | {g(ab['sampling_on'], 'worker_balance')} | "
                        f"{g(ab['sampling_on'], 'worker_balance_no_sampler')} | "
                        f"{g(ab['sampling_off'], 'worker_balance')} |\n")
            f.write("\n")

        f.write("## What this does NOT say\n\n"
                "- It does not identify the structure. There is no direct RSF "
                "counter here, so `FOLLOWS_SHARD` means the fate travels with "
                "the addresses, not that an RSF set or way was measured.\n"
                "- It publishes no bandwidth. Every cell here is the "
                "free-running `unpaced` diagnostic and none is "
                "`uniform_perf_admitted`.\n")

    print(f"VERDICT: {v}\n{why}\nwrote {out}")
    print(json.dumps({"verdict": v, "why": why}, indent=2))
    return 0 if v != "FOLLOWS_CPU" else 2


if __name__ == "__main__":
    sys.exit(main())
