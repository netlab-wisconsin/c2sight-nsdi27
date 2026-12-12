#!/usr/bin/env python3
"""Does re-referencing a directory entry protect it?  Per policy.

File:        python/models/sf_replacement/recency_check.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
  run_model.py's stage E runs the "recency counterfactual" -- the closed-loop
  arm re-run with the device's periodic re-read treated as a directory lookup
  that refreshes replacement state -- but it runs it only under the policy that
  won stage A.  When that winner is FIFO, the check is **vacuous**: FIFO ignores
  hits by construction, so refreshing changes nothing and the ratio is exactly
  1.00 at every rung.  That is a property of FIFO, not evidence about the
  silicon.

  This companion runs the same comparison under every policy, so the reader can
  see which policies *could* have shown recency protection and by how much.  It
  is the quantitative partner of the mechanical argument in the verdict: a
  closed-loop device re-read HITS in the device's own cache (120 ns/op against
  537 ns from the host), never reaches the CHA, and therefore cannot refresh
  anything -- so even for a policy where refreshing would matter, the local SF
  never sees the refresh.

  Writes `recency_counterfactual.json` into the run directory.
Usage:
  python3 python/models/sf_replacement/recency_check.py log/sf_replacement/<stamp>
  Run as a NORMAL USER.
"""

from __future__ import annotations

import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import numpy as np  # noqa: E402

from sfsim import targets as T  # noqa: E402
from sfsim.fit import PolicyCfg, Tables  # noqa: E402
from sfsim.geometry import k_distribution  # noqa: E402
from sfsim.model import T_REFRESH_S  # noqa: E402
from sfsim.setsim import VictimMode  # noqa: E402

POLICIES = [("fifo", {}), ("random", {}), ("lru", {}), ("srrip", {}),
            ("nru", {}), ("seglru", {"p_ways": 12})]
KMAX = 42


def run(rungs, policy, params, rho, dispersion, seed, n_sets, window_s):
    cfg = PolicyCfg(name=policy, params=tuple(sorted(params.items())),
                    rho=rho, ways=24)
    tab = Tables(cfg, rungs, seed=seed, n_sets=n_sets, closed_window_s=window_s,
                 kmax=KMAX)
    out = []
    rng = np.random.default_rng(seed)
    for ri, r in enumerate(rungs):
        ks, pmf = k_distribution(r.geometry(), "exact_layout",
                                 hash_dispersion=dispersion, rng=rng, kmax=KMAX)
        keep = pmf > 0
        ks, pmf = ks[keep].tolist(), pmf[keep].tolist()
        plain = sum(w * tab.closed_at(ri, int(k), False, VictimMode.REINSTALLED)
                    for k, w in zip(ks, pmf))
        refr = sum(w * tab.closed_at(ri, int(k), False, VictimMode.SF_REFRESHED)
                   for k, w in zip(ks, pmf))
        out.append({
            "mb_per_cha": r.mb_per_cha,
            "p_ref_reinstalled_hz": plain,
            "p_ref_sf_refreshed_hz": refr,
            "protection_factor": (plain / refr) if refr > 0 else None,
            "h2d_per_op_reinstalled": plain * T_REFRESH_S,
            "h2d_per_op_refreshed": refr * T_REFRESH_S,
        })
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--rho", type=float, default=None,
                    help="default: the run's fitted rho")
    ap.add_argument("--dispersion", type=float, default=None)
    ap.add_argument("--seed", type=int, default=20260818)
    ap.add_argument("--n-sets", type=int, default=96)
    ap.add_argument("--window-s", type=float, default=0.05)
    a = ap.parse_args(argv)

    with open(os.path.join(a.run_dir, "manifest.json")) as fh:
        man = json.load(fh)
    best = min(man["stage_a"].items(), key=lambda kv: kv[1]["rmse"])
    rho = a.rho if a.rho is not None else best[1]["rho"]
    disp = a.dispersion if a.dispersion is not None else best[1]["dispersion"]

    data = T.load()
    cl_rungs, _ = T.closed_loop_rungs(data)

    print(f"recency counterfactual at rho={rho}, dispersion={disp}, "
          f"seed={a.seed}\n")
    print(f"{'policy':>8} {'MB/CHA':>7} {'p_ref no-refresh':>17} "
          f"{'p_ref refreshed':>16} {'protection':>11}")
    result = {"run_dir": a.run_dir, "rho": rho, "dispersion": disp,
              "seed": a.seed, "n_sets": a.n_sets, "window_s": a.window_s,
              "stage_a_winner": best[0], "by_policy": {}}
    for pol, params in POLICIES:
        rows = run(cl_rungs, pol, params, rho, disp, a.seed, a.n_sets,
                   a.window_s)
        result["by_policy"][pol] = rows
        shown = 0
        for r in rows:
            if r["p_ref_reinstalled_hz"] <= 0 and r["p_ref_sf_refreshed_hz"] <= 0:
                continue
            pf = r["protection_factor"]
            print(f"{pol:>8} {r['mb_per_cha']:>7.2f} "
                  f"{r['p_ref_reinstalled_hz']:>17.4g} "
                  f"{r['p_ref_sf_refreshed_hz']:>16.4g} "
                  + (f"{pf:>11.2f}" if pf is not None else f"{'inf':>11}"))
            shown += 1
        if shown:
            print()

    out = os.path.join(a.run_dir, "recency_counterfactual.json")
    with open(out, "w") as fh:
        json.dump(result, fh, indent=2)
        fh.write("\n")
    print(out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
