#!/usr/bin/env python3
"""The MECHANISTIC model: host and device contend for one 3 MB structure.

WHY THIS EXISTS, AND HOW IT DIFFERS FROM ``simulate_loop.py``.

``simulate_loop.py`` is a *transfer function*: you hand it a measured eviction
hazard and it tells you what the device's repair loop turns that into.  It
cannot run outside the working-set range where some experiment resolved that
hazard, which is why its curve is short.

This file is the other half, and it is what "model the contention" actually
means: nothing measured about evictions goes in.  The inputs are the two
agents' *issue behaviour* and the structure's *geometry*:

  * the structure       24 ways x 2048 sets per CHA = 3.00 MB/CHA
  * the host's issue    per-core working set W, achieved bandwidth (-> scan
                        period), and q = the fraction of core accesses that
                        miss L2 and therefore reach the directory
  * the device's issue  4096 lines re-read in a loop, 120 ns hit / 537 ns miss
  * one fitted number   rho = P(a silent clean L2 victim releases its directory
                        entry) = 0.70, fitted in sf_replacement against the
                        SF_EVICTION ladder

and the output is the device's miss rate at every rung of the ladder, 1.0 ->
4.0 MB/core, with no measured hazard anywhere in the chain.

It is assembled from ``python/models/sf_replacement/`` rather than reimplemented:
``sfsim.setsim`` already simulates one directory set with a cyclic pressure
stream, a replacement policy, the rho release process and a victim entry in
either the one-shot or the re-installed mode; ``sfsim.geometry`` already turns
a working set into the per-(CHA, set) line-count distribution.  What was
missing was only a driver pointing that machinery at the CLOSED-LOOP run's
ladder, which is what this is.

READ THIS BEFORE BELIEVING THE OUTPUT.  ``sf_replacement_policy_model.md``
section 7.3 already established that a single-level 24-way capacity model,
fitted to the SF_EVICTION ladder, needs a directory miss ratio ~39x above what
``LLC_LOOKUP.SF_E`` measures in the same CSV row.  So this model is known to be
inconsistent with the counters somewhere, and the point of running it is to see
WHERE its full-range curve departs from the measured miss rate -- not to claim
it as a prediction.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import statistics as st
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "python", "models", "sf_replacement"))

import measured as M  # noqa: E402
from sfsim.model import Rung, T_REFRESH_S  # noqa: E402
from sfsim.fit import PolicyCfg, Tables, predict  # noqa: E402

LINE_BYTES = 64
GIB = 1 << 30

#: stage-A winner of the sf_replacement fit (log/sf_replacement/20260818_062755
#: verdict.json).  All eight policies land within 10 % of each other on the
#: eviction ladder, so this choice is not load-bearing; rho and dispersion are.
FIT_POLICY = "fifo"
FIT_RHO = 0.70
FIT_DISPERSION = 1.00


def closed_loop_rungs(n_cha: int = 32) -> tuple[list[Rung], list[dict]]:
    """The closed-loop run's own ladder, as model inputs + measured targets.

    Every field is read from that run's result.csv:
      ws_bytes_per_core   the rung
      host_gib_s          achieved aggregate bandwidth -> the scan period
      q                   LLC_LOOKUP.SF_E / completed lines, the L2 miss ratio
                          (the model's "how much of the host's issue actually
                          reaches the directory")
    and the measured H2D miss/op rides along as the target.
    """
    path = os.path.join(REPO, M.CLOSED_RUN, "result.csv")
    by = {}
    with open(path) as fh:
        for r in csv.DictReader(fh):
            if r.get("mode") != "lat" or r.get("arm") != "co" or r.get("rc") != "0":
                continue
            if r.get("h2d_per_op", "") == "":
                continue
            w = int(r["host_ws_bytes"])
            d = by.setdefault(w, {"gib": [], "sf_e": [], "secs": [],
                                  "miss": [], "cores": [], "counts": 0.0})
            d["gib"].append(float(r["host_gib_s"]))
            d["miss"].append(float(r["h2d_per_op"]))
            d["cores"].append(float(r.get("host_physical_cores") or n_cha))
            d["secs"].append(float(r["host_seconds"]))
            if r.get("cha_sf_lookup_e", ""):
                d["sf_e"].append(float(r["cha_sf_lookup_e"]))
            d["counts"] += float(r.get("h2d_cxldp") or 0)

    rungs, targets = [], []
    for w in sorted(by):
        d = by[w]
        gib = st.median(d["gib"])
        cores = st.median(d["cores"])
        secs = st.median(d["secs"])
        # q: directory-visible accesses per core access.  The CHA shutter and
        # the host progress counter share the cell, so the ratio is unitless
        # and needs no separate normalisation.
        lines = gib * GIB * secs / LINE_BYTES
        q = min(max(st.median(d["sf_e"]) / lines, 0.0), 1.0) if d["sf_e"] and lines else 1.0
        rungs.append(Rung(mb_per_cha=w / (1 << 20) * cores / n_cha,
                          ws_bytes_per_core=w, host_gib_s=gib, q=q,
                          n_cores=int(cores), n_cha=n_cha))
        targets.append(dict(mb_per_cha=w / (1 << 20) * cores / n_cha,
                            measured_miss=st.median(d["miss"]),
                            raw_counts=d["counts"], q=q,
                            t_cycle_us=rungs[-1].t_cycle_s * 1e6,
                            mean_k=rungs[-1].geometry().mean_k))
    return rungs, targets


def run(policy=FIT_POLICY, rho=FIT_RHO, dispersion=FIT_DISPERSION,
        ways=24, seed=20260818, n_sets=96, kmax=48):
    rungs, targets = closed_loop_rungs()
    cfg = PolicyCfg(name=policy, rho=rho, ways=ways)
    tab = Tables(cfg, rungs, seed=seed, n_sets=n_sets, kmax=kmax)
    out = []
    for ri, (r, t) in enumerate(zip(rungs, targets)):
        rng = np.random.default_rng(seed + 31 * ri)
        p = predict(tab, ri, dispersion, dev=True, rng=rng, want_closed=True)
        # predict() returns the closed-loop back-invalidation rate; the loop
        # turns that into miss/op over one refresh period, exactly as the
        # measured h2d_per_op is defined.
        pred_miss = p.get("h2d_per_op")
        if pred_miss is None:
            pred_miss = p.get("closed_rate", 0.0) * T_REFRESH_S
        out.append(dict(t, model_miss=pred_miss,
                        model_drop_oneshot=p.get("drop"),
                        model_evict_rate=p.get("evict_rate")))
    return out, dict(policy=policy, rho=rho, dispersion=dispersion, ways=ways,
                     seed=seed, n_sets=n_sets, kmax=kmax)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--policy", default=FIT_POLICY)
    ap.add_argument("--rho", type=float, default=FIT_RHO)
    ap.add_argument("--dispersion", type=float, default=FIT_DISPERSION)
    ap.add_argument("--ways", type=int, default=24)
    ap.add_argument("--n-sets", type=int, default=96)
    ap.add_argument("--out", default=None)
    args = ap.parse_args()

    rows, params = run(policy=args.policy, rho=args.rho,
                       dispersion=args.dispersion, ways=args.ways,
                       n_sets=args.n_sets)

    print(f"{'MB/CHA':>7} {'mean k':>7} {'q':>8} {'t_cyc us':>9} "
          f"{'model miss':>12} {'measured':>12} {'ratio':>9} {'H2D cnt':>9}")
    for r in rows:
        mm, me = r["model_miss"], r["measured_miss"]
        ratio = (mm / me) if me > 0 else float("nan")
        print(f"{r['mb_per_cha']:7.2f} {r['mean_k']:7.1f} {r['q']:8.4f} "
              f"{r['t_cycle_us']:9.1f} {mm:12.3e} {me:12.3e} {ratio:9.2f} "
              f"{r['raw_counts']:9.0f}")

    if args.out:
        cols = sorted({k for r in rows for k in r})
        with open(args.out, "w", newline="") as fh:
            wr = csv.DictWriter(fh, fieldnames=cols)
            wr.writeheader()
            wr.writerows(rows)
        try:
            sha = subprocess.check_output(
                ["git", "rev-parse", "--short", "HEAD"], cwd=REPO,
                text=True).strip()
        except Exception:
            sha = "unknown"
        with open(os.path.splitext(args.out)[0] + "_provenance.json", "w") as fh:
            json.dump(dict(generated_by="python/models/sf_contention/mechanistic.py",
                           git_sha=sha, params=params,
                           source_run=M.CLOSED_RUN,
                           inputs="ws_bytes_per_core, host_gib_s, q from the "
                                  "run's own CSV; structure 24x2048; rho "
                                  "fitted in sf_replacement",
                           caveat="single-level 24-way capacity model is in "
                                  "tension with LLC_LOOKUP.SF_E by ~39x "
                                  "(sf_replacement_policy_model.md 7.3)"),
                      fh, indent=2)
        print("wrote", args.out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
