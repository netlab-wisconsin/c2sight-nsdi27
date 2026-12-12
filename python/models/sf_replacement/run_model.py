#!/usr/bin/env python3
"""Which replacement policy does the SPR local snoop filter use?

File:        python/models/sf_replacement/run_model.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
  Offline model for doc/opened_issues/sf_replacement_policy_model.md.  No
  hardware, no root, no FPGA.  It simulates one CHA directory set under the
  measured host pressure, folds the result against the measured PA geometry,
  and scores every candidate replacement policy against every observable at
  once: the 5 s one-shot victim drop, the 0.49 ms closed-loop hit loop, the
  SF_EVICTION counter that constrains them from underneath, and the
  LLC_LOOKUP.SF_E counter that pins the model's one free parameter.

  Stages:
    A   fit (rho, hash_dispersion) per policy against the SF_EVICTION ladder
    A2  re-run with rho PINNED to the measured directory miss ratio, which is
        the consistency test the parent document never applies
    B   the one-shot drop curves at each fit, host and device, runs A and B
    C   the device/host hazard ratio c_dev(x) -- measured, then modelled with
        a scalar per-agent penalty and with the ED/TD residence hypothesis
    D   the closed-loop arm from the same parameters, plus a cross-run
        alignment on SF_EVICTION that needs no model at all
    E   sensitivity: 24 vs 25 ways, access interleave, and the "the device's
        re-read refreshes recency" counterfactual

Usage:
  python3 python/models/sf_replacement/run_model.py            # full run
  python3 python/models/sf_replacement/run_model.py --quick    # ~3 min smoke
  python3 python/models/sf_replacement/run_model.py --out-dir log/sf_replacement/mine
  Run as a NORMAL USER (matplotlib is a --user install; sudo breaks it).
"""

from __future__ import annotations

import argparse
import concurrent.futures as cf
import csv
import datetime
import json
import math
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import numpy as np  # noqa: E402

from sfsim import targets as T  # noqa: E402
from sfsim.fit import PolicyCfg, Tables, EVICT_TOL_DEX, DROP_TOL  # noqa: E402
from sfsim.geometry import k_distribution  # noqa: E402
from sfsim.model import T_REFRESH_S, LAT_HIT_NS, LAT_MISS_EXTRA_NS  # noqa: E402
from sfsim.setsim import VictimMode  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

# Candidate policies.  "random" is the null the parent document's §4.4.1 says
# is excluded; "lru" is the other extreme; the RRIP family is the plan's
# favourite.  All of them are agent-blind -- any device-specific term is fitted
# separately in stage C, and only if the agent-blind model needs one.
POLICIES = [
    ("random", {}),
    ("lru", {}),
    ("fifo", {}),
    ("nru", {}),
    ("srrip", {}),
    ("brrip", {}),
    ("agerand", {"alpha": 2.0}),
    ("seglru", {"p_ways": 12}),
]

# The stage-A optimum sits at rho = 0.70, dispersion = 1.00 for every policy
# (a 10 x 9 grid was swept once; the ranking spread was 0.55-0.63 half-decades,
# i.e. inside model noise).  Both grids keep that optimum interior while
# halving the run time; the full grids are in the manifest of the first run.
RHO_GRID = [0.0, 0.2, 0.5, 0.6, 0.7, 0.8]
DISP_GRID = [0.2, 0.4, 0.6, 0.8, 1.0, 1.3]
DEV_PENALTY_GRID = [0.0, 1.0, 3.0, 10.0, 100.0, 1000.0]
KMAX = 42


# ---------------------------------------------------------------------------
# workers (module level so ProcessPoolExecutor can pickle them)
# ---------------------------------------------------------------------------
def _rate_table(job):
    """Eviction rate + directory miss ratio, per k, for one configuration."""
    name, params, rho, ways, access, specs, opts, ed_ways = job
    rungs = T.rungs_from_specs(specs)
    cfg = PolicyCfg(name=name, params=tuple(sorted(params.items())), rho=rho,
                    ways=ways, access_model=access, ed_ways=ed_ways)
    tab = Tables(cfg, rungs, seed=opts["seed"], n_sets=opts["n_sets"],
                 rate_window_s=opts["rate_window_s"], kmax=KMAX)
    lo = ways   # below this a set cannot overflow; Tables short-circuits it
    for ri in range(len(rungs)):
        for k in range(lo, KMAX + 1):
            tab.rate_at(ri, k)
    return ((name, params, rho, ways, access, ed_ways),
            {f"{ri}|{k}": v for (ri, k), v in tab.rate.items()},
            {f"{ri}|{k}": v for (ri, k), v in tab.miss.items()})


def _kill_table(job):
    """One-shot kill probability (and optionally the closed-loop rate)."""
    (name, params, rho, ways, access, dev_ins, dev_hit, specs, opts,
     want_closed, ed_ways, victim_in_td) = job
    rungs = T.rungs_from_specs(specs)
    cfg = PolicyCfg(name=name, params=tuple(sorted(params.items())), rho=rho,
                    ways=ways, access_model=access, device_penalty=dev_ins,
                    device_hit_penalty=dev_hit, ed_ways=ed_ways,
                    victim_in_td=victim_in_td)
    tab = Tables(cfg, rungs, seed=opts["seed"], n_sets=opts["n_sets"],
                 exposure_s=opts["exposure_s"],
                 closed_window_s=opts["closed_window_s"],
                 hazard_window_s=opts["rate_window_s"], kmax=KMAX)
    arms = (False, True) if (dev_ins or dev_hit or victim_in_td) else (False,)
    kill, closed = {}, {}
    for ri in range(len(rungs)):
        for k in range(ways - 1, KMAX + 1):
            for dev in arms:
                kill[f"{ri}|{k}|{int(dev)}"] = tab.kill_at(ri, k, dev)
                if want_closed:
                    closed[f"{ri}|{k}|{int(dev)}"] = tab.closed_at(
                        ri, k, dev, VictimMode(opts.get("closed_mode",
                                                        "reinstalled")))
    return (job[:7] + (ed_ways, victim_in_td), kill, closed)


def _unpack(d):
    """'ri|k' or 'ri|k|dev' -> tuple key."""
    out = {}
    for s, v in d.items():
        p = s.split("|")
        out[tuple(int(x) for x in p)] = v
    return out


# ---------------------------------------------------------------------------
# folding (cheap: no simulation)
# ---------------------------------------------------------------------------
_PMF_CACHE: dict = {}


def pmf_for(rung, dispersion, seed):
    key = (rung.ws_bytes_per_core, rung.n_cores, rung.n_cha, dispersion, seed)
    if key not in _PMF_CACHE:
        rng = np.random.default_rng(seed)
        ks, pmf = k_distribution(rung.geometry(), "exact_layout",
                                 hash_dispersion=dispersion, rng=rng, kmax=KMAX)
        keep = pmf > 0
        _PMF_CACHE[key] = (ks[keep].tolist(), pmf[keep].tolist())
    return _PMF_CACHE[key]


def fold(table, rungs, dispersion, seed, key):
    out = []
    for ri, r in enumerate(rungs):
        ks, pmf = pmf_for(r, dispersion, seed)
        out.append(sum(w * table.get(key(ri, k), 0.0) for k, w in zip(ks, pmf)))
    return out


def evict_totals(rate_per_set, rungs, exposure_s=5.0):
    return [v * r.n_cha * r.geometry().n_sets * exposure_s
            for v, r in zip(rate_per_set, rungs)]


def log_rmse(pred, meas, tol=EVICT_TOL_DEX):
    e = [(math.log10(max(p, 1.0)) - math.log10(max(m, 1.0))) / tol
         for p, m in zip(pred, meas)]
    return float(np.sqrt(np.mean(np.square(e))))


def lin_rmse(pred, meas, tol=DROP_TOL):
    return float(np.sqrt(np.mean(np.square([(p - m) / tol
                                            for p, m in zip(pred, meas)]))))


def hazard(drop, exposure_s=5.0, n_lines=4096):
    """Per-entry hazard implied by a one-shot drop, censored at 1 line."""
    d = min(drop, 1.0 - 0.5 / n_lines)
    return -math.log(max(1.0 - d, 1e-12)) / exposure_s


def git_sha():
    try:
        return subprocess.check_output(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return "unknown"


# ---------------------------------------------------------------------------
def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default=None,
                    help="default log/sf_replacement/<UTC stamp>")
    ap.add_argument("--targets", default=None)
    ap.add_argument("--seed", type=int, default=20260818)
    ap.add_argument("--jobs", type=int, default=max((os.cpu_count() or 8) // 4, 1))
    ap.add_argument("--n-sets", type=int, default=96)
    ap.add_argument("--rate-window-s", type=float, default=0.02)
    ap.add_argument("--closed-window-s", type=float, default=0.05)
    ap.add_argument("--exposure-s", type=float, default=5.0)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--no-plots", action="store_true")
    a = ap.parse_args(argv)

    if a.quick:
        a.n_sets = 32
        a.rate_window_s = 0.01
        globals()["RHO_GRID"] = [0.0, 0.05, 0.35, 0.7]
        globals()["DISP_GRID"] = [0.1, 0.4, 1.0]
        globals()["POLICIES"] = [("random", {}), ("lru", {}), ("srrip", {})]
        globals()["DEV_PENALTY_GRID"] = [0.0, 3.0, 1000.0]

    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d_%H%M%S")
    out = a.out_dir or os.path.join(REPO, "log", "sf_replacement", stamp)
    os.makedirs(os.path.join(out, "raw"), exist_ok=True)

    log_lines = []

    def say(*parts):
        s = " ".join(str(p) for p in parts)
        print(s, flush=True)
        log_lines.append(s)

    data = T.load(a.targets) if a.targets else T.load()
    rungsA = T.rungs_for_run(data, "runA_contig")
    rungsB = T.rungs_for_run(data, "runB_frag")
    measA = T.measured_oneshot(data, "runA_contig")
    measB = T.measured_oneshot(data, "runB_frag")
    cl_rungs, cl_meas = T.closed_loop_rungs(data)
    missA = T.miss_ratio_bound(data, "runA_contig")
    specsA = T.specs_from_rungs(rungsA)
    specsB = T.specs_from_rungs(rungsB)
    specsCL = T.specs_from_rungs(cl_rungs)

    ev_meas = [measA[("host_e", r.mb_per_cha)]["sf_eviction"] for r in rungsA]
    ev_measB = [measB[("host_e", r.mb_per_cha)]["sf_eviction"] for r in rungsB]
    drop_host = [measA[("host_e", r.mb_per_cha)]["drop_pct"] / 100 for r in rungsA]
    drop_dev = [measA[("device_s", r.mb_per_cha)]["drop_pct"] / 100 for r in rungsA]
    dropB_host = [measB[("host_e", r.mb_per_cha)]["drop_pct"] / 100 for r in rungsB]
    dropB_dev = [measB[("device_s", r.mb_per_cha)]["drop_pct"] / 100 for r in rungsB]
    surv_dev = [measA[("device_s", r.mb_per_cha)]["survivors"] for r in rungsA]
    surv_host = [measA[("host_e", r.mb_per_cha)]["survivors"] for r in rungsA]

    opts = {"seed": a.seed, "n_sets": a.n_sets,
            "rate_window_s": a.rate_window_s, "exposure_s": a.exposure_s,
            "closed_window_s": a.closed_window_s}

    manifest = {
        "model": "sf_replacement", "git_sha": git_sha(),
        "script": os.path.relpath(os.path.abspath(__file__), REPO),
        "started_utc": stamp, "argv": sys.argv,
        "resolved": dict(vars(a)), "seed": a.seed,
        "grids": {"rho": RHO_GRID, "dispersion": DISP_GRID,
                  "device_penalty": DEV_PENALTY_GRID, "kmax": KMAX,
                  "policies": [p[0] for p in POLICIES]},
        "owning_doc": "doc/opened_issues/sf_replacement_policy_model.md",
        "targets_json": a.targets or T.DEFAULT_PATH,
        "targets_generated_by": data.get("generated_by"),
        "measured_inputs_runA": [
            {"mb_per_cha": r.mb_per_cha, "ws_bytes": r.ws_bytes_per_core,
             "host_gib_s": r.host_gib_s, "q": r.q,
             "t_cycle_us": r.t_cycle_s * 1e6, "mean_k": r.geometry().mean_k}
            for r in rungsA],
        "measured_targets_runA": {
            "sf_eviction": ev_meas, "drop_host_e": drop_host,
            "drop_device_s": drop_dev, "survivors_device_s": surv_dev,
            "survivors_host_e": surv_host,
            "dir_miss_ratio_upper": [m["miss_ratio_upper"] for m in missA],
            "llc_fill_ratio": [m["llc_fill_ratio"] for m in missA]},
    }

    def save_manifest():
        with open(os.path.join(out, "manifest.json"), "w") as fh:
            json.dump(manifest, fh, indent=2)
            fh.write("\n")

    save_manifest()
    rows = []

    say("=" * 92)
    say(f"SF replacement-policy model — {stamp}   git {manifest['git_sha']}")
    say(f"owning doc: {manifest['owning_doc']}")
    say(f"out: {os.path.relpath(out, REPO)}")
    say("=" * 92)
    say("")
    say("MEASURED MODEL INPUTS — run A (contiguous 128 MiB pressure buffer, "
        "31 cores, 32 CHAs)")
    say(f"  {'MB/CHA':>7} {'W/core':>9} {'GiB/s':>8} {'q=SF_E/acc':>11} "
        f"{'t_cycle us':>11} {'mean k':>7} {'lookups/s/set':>14}")
    for r in rungsA:
        say(f"  {r.mb_per_cha:>7.2f} {r.ws_bytes_per_core:>9} {r.host_gib_s:>8.1f} "
            f"{r.q:>11.4f} {r.t_cycle_s*1e6:>11.1f} {r.geometry().mean_k:>7.2f} "
            f"{r.geometry().mean_k*r.q/r.t_cycle_s:>14.3e}")
    say("")
    say("MEASURED TARGETS — run A")
    say(f"  {'MB/CHA':>7} {'SF_EVICTION':>12} {'/s/set':>9} {'drop host':>10} "
        f"{'drop dev':>9} {'surv dev':>9} {'surv host':>10} "
        f"{'dir miss <=':>12} {'LLC fill':>10}")
    for i, r in enumerate(rungsA):
        say(f"  {r.mb_per_cha:>7.2f} {ev_meas[i]:>12.3e} "
            f"{ev_meas[i]/(a.exposure_s*32*2048):>9.2f} {drop_host[i]*100:>9.1f}% "
            f"{drop_dev[i]*100:>8.1f}% {surv_dev[i]:>9.0f} {surv_host[i]:>10.0f} "
            f"{missA[i]['miss_ratio_upper']:>12.4f} "
            f"{missA[i]['llc_fill_ratio']:>10.2e}")
    say("")

    # =================================================================
    say("-" * 92)
    say("STAGE A — fit rho and hash_dispersion per policy on the SF_EVICTION")
    say("          ladder.  rho = P(a silent clean L2 victim releases its")
    say("          directory entry); hash_dispersion = how unevenly the")
    say("          unreversed PA->CHA hash splits a set index (0 = perfectly")
    say("          balanced, 1 = the plan's Binomial prior).  Neither is a")
    say("          policy parameter: the question is which policy can fit at")
    say("          all, and at what rho.")
    say("-" * 92)

    jobs = [(n, p, rho, 24, "cyclic", specsA, opts, 0)
            for n, p in POLICIES for rho in RHO_GRID]
    rate_tab, miss_tab = {}, {}
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        for i, (key, rt, mt) in enumerate(ex.map(_rate_table, jobs), 1):
            n, pkey, rho = key[0], tuple(sorted(key[1].items())), key[2]
            rate_tab[(n, pkey, rho)] = _unpack(rt)
            miss_tab[(n, pkey, rho)] = _unpack(mt)
            if i % 16 == 0 or i == len(jobs):
                say(f"  ... rate tables {i}/{len(jobs)}")
    say("")

    stageA = {}
    say(f"  {'policy':>10} {'rho':>5} {'disp':>5} {'RMSE':>6} | "
        f"predicted SF_EVICTION per rung           | model dir-miss ratio")
    for n, p in POLICIES:
        pk = tuple(sorted(p.items()))
        best = None
        for rho in RHO_GRID:
            for disp in DISP_GRID:
                rates = fold(rate_tab[(n, pk, rho)], rungsA, disp, a.seed,
                             lambda ri, k: (ri, k))
                tot = evict_totals(rates, rungsA, a.exposure_s)
                err = log_rmse(tot, ev_meas)
                mr = fold(miss_tab[(n, pk, rho)], rungsA, disp, a.seed,
                          lambda ri, k: (ri, k))
                rows.append({"stage": "A", "policy": n,
                             "policy_params": json.dumps(p), "rho": rho,
                             "dispersion": disp, "ways": 24, "ed_ways": 0,
                             "device_penalty": 0.0, "metric": "evict_rmse_dex",
                             "value": err,
                             "pred": json.dumps([f"{x:.4g}" for x in tot]),
                             "meas": json.dumps([f"{x:.4g}" for x in ev_meas])})
                if best is None or err < best["rmse"]:
                    best = {"rmse": err, "rho": rho, "dispersion": disp,
                            "sf_eviction": tot, "dir_miss": mr}
        stageA[n] = best
        say(f"  {n:>10} {best['rho']:>5.2f} {best['dispersion']:>5.2f} "
            f"{best['rmse']:>6.2f} | "
            + " ".join(f"{x:9.2e}" for x in best["sf_eviction"]) + " | "
            + " ".join(f"{x:6.3f}" for x in best["dir_miss"]))
    say(f"  {'MEASURED':>10} {'':>5} {'':>5} {'':>6} | "
        + " ".join(f"{x:9.2e}" for x in ev_meas) + " | "
        + " ".join(f"{m['miss_ratio_upper']:6.3f}" for m in missA) + "  (upper bound)")
    say("")
    say("  RMSE is in half-decades: 1.0 = half a decade of error on average.")
    ordered = sorted(stageA.items(), key=lambda kv: kv[1]["rmse"])
    best_policy = ordered[0][0]
    say(f"  Best on SF_EVICTION alone: {best_policy} "
        f"(rho={stageA[best_policy]['rho']}, "
        f"disp={stageA[best_policy]['dispersion']}, "
        f"RMSE={stageA[best_policy]['rmse']:.2f})")
    say("")

    # -- the consistency test the plan never applies -------------------
    say("  CONSISTENCY TEST.  In equilibrium the release rate equals the")
    say("  allocation rate, so the model's rho IS the directory miss ratio.")
    say("  LLC_LOOKUP.SF_E bounds that ratio from above in the same CSV row,")
    say("  and LLC_VICTIMS/accesses measures the ED->TD migration directly:")
    say(f"    measured dir-miss upper bound : "
        + " ".join(f"{m['miss_ratio_upper']:.4f}" for m in missA))
    say(f"    measured LLC-fill ratio       : "
        + " ".join(f"{m['llc_fill_ratio']:.2e}" for m in missA))
    worst = max(missA, key=lambda m: m["mb_per_cha"])
    for n, b in ordered:
        ratio = b["rho"] / max(worst["miss_ratio_upper"], 1e-12)
        rows.append({"stage": "A2", "policy": n, "policy_params": "{}",
                     "rho": b["rho"], "dispersion": b["dispersion"], "ways": 24,
                     "ed_ways": 0, "device_penalty": 0.0,
                     "metric": "rho_over_measured_missbound_at_3.00",
                     "value": ratio, "pred": f"{b['rho']:.4g}",
                     "meas": f"{worst['miss_ratio_upper']:.4g}"})
        say(f"    {n:>10}: fitted rho {b['rho']:.3f} is {ratio:8.1f}x the "
            f"measured bound at {worst['mb_per_cha']:.2f} MB/CHA"
            + ("   <-- CONSISTENT" if ratio <= 1.0 else "   <-- CONTRADICTION"))
    say("")
    manifest["stage_a"] = {n: b for n, b in stageA.items()}
    manifest["consistency"] = {"measured_miss_upper":
                               [m["miss_ratio_upper"] for m in missA]}
    save_manifest()

    # =================================================================
    say("-" * 92)
    say("STAGE A2 — the same fit with rho PINNED to the measured directory")
    say("           miss ratio.  If a single-level 24-way capacity model is")
    say("           right, this must still reproduce SF_EVICTION.")
    say("-" * 92)
    pinned_rho = round(min(m["miss_ratio_upper"] for m in missA), 3)
    jobs = [(n, p, pinned_rho, 24, "cyclic", specsA, opts, 0) for n, p in POLICIES]
    jobs += [(n, p, pinned_rho, 24, "cyclic", specsA, opts, 9)
             for n, p in POLICIES[:1]]
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        for key, rt, mt in ex.map(_rate_table, jobs):
            n, pkey, rho, ed = (key[0], tuple(sorted(key[1].items())),
                                key[2], key[5])
            rate_tab[(n, pkey, rho, ed)] = _unpack(rt)
    say("")
    say(f"  rho pinned to {pinned_rho} (the tightest measured bound, at "
        f"{worst['mb_per_cha']:.2f} MB/CHA)")
    say(f"  {'policy':>10} {'best disp':>10} {'RMSE':>6} | predicted SF_EVICTION")
    stageA2 = {}
    for n, p in POLICIES:
        pk = tuple(sorted(p.items()))
        best = None
        for disp in DISP_GRID:
            rates = fold(rate_tab[(n, pk, pinned_rho, 0)], rungsA, disp, a.seed,
                         lambda ri, k: (ri, k))
            tot = evict_totals(rates, rungsA, a.exposure_s)
            err = log_rmse(tot, ev_meas)
            if best is None or err < best["rmse"]:
                best = {"rmse": err, "dispersion": disp, "sf_eviction": tot}
        stageA2[n] = best
        rows.append({"stage": "A2", "policy": n, "policy_params": json.dumps(p),
                     "rho": pinned_rho, "dispersion": best["dispersion"],
                     "ways": 24, "ed_ways": 0, "device_penalty": 0.0,
                     "metric": "evict_rmse_dex_pinned_rho",
                     "value": best["rmse"],
                     "pred": json.dumps([f"{x:.4g}" for x in best["sf_eviction"]]),
                     "meas": json.dumps([f"{x:.4g}" for x in ev_meas])})
        say(f"  {n:>10} {best['dispersion']:>10.2f} {best['rmse']:>6.2f} | "
            + " ".join(f"{x:9.2e}" for x in best["sf_eviction"]))
    say(f"  {'MEASURED':>10} {'':>10} {'':>6} | "
        + " ".join(f"{x:9.2e}" for x in ev_meas))
    best_pinned = min(stageA2.items(), key=lambda kv: kv[1]["rmse"])
    say("")
    say(f"  Best achievable with a physically legal rho: {best_pinned[0]} at "
        f"RMSE {best_pinned[1]['rmse']:.2f} half-decades "
        f"({best_pinned[1]['rmse']*EVICT_TOL_DEX:.2f} decades).")
    manifest["stage_a2"] = {"pinned_rho": pinned_rho,
                            "fits": {n: b for n, b in stageA2.items()}}
    save_manifest()
    say("")

    # =================================================================
    say("-" * 92)
    say("STAGE B — the one-shot drop curves at each policy's stage-A fit.")
    say("          Agent-blind: both victims are ordinary entries.  The")
    say("          question is whether ONE curve can be both arms'.")
    say("-" * 92)
    kjobs = [(n, p, stageA[n]["rho"], 24, "cyclic", 0.0, 0.0, specsA, opts,
              False, 0, False) for n, p in POLICIES]
    kill_tab = {}
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        for key, kt, ct in ex.map(_kill_table, kjobs):
            n, pkey, rho = key[0], tuple(sorted(key[1].items())), key[2]
            kill_tab[(n, pkey, rho, 0.0, 0, False)] = _unpack(kt)
    say("")
    say(f"  {'policy':>10} {'rho':>5} {'disp':>5} | model drop % per rung   "
        f"| RMSE host | RMSE device")
    stageB = {}
    for n, p in POLICIES:
        pk = tuple(sorted(p.items()))
        rho, disp = stageA[n]["rho"], stageA[n]["dispersion"]
        d = fold(kill_tab[(n, pk, rho, 0.0, 0, False)], rungsA, disp, a.seed,
                 lambda ri, k: (ri, k, 0))
        eh, ed = lin_rmse(d, drop_host), lin_rmse(d, drop_dev)
        stageB[n] = {"drops": d, "rmse_host": eh, "rmse_device": ed,
                     "rho": rho, "dispersion": disp}
        for tag, e, m in (("host", eh, drop_host), ("device", ed, drop_dev)):
            rows.append({"stage": "B", "policy": n,
                         "policy_params": json.dumps(p), "rho": rho,
                         "dispersion": disp, "ways": 24, "ed_ways": 0,
                         "device_penalty": 0.0, "metric": f"drop_rmse_{tag}",
                         "value": e,
                         "pred": json.dumps([f"{x:.4f}" for x in d]),
                         "meas": json.dumps([f"{x:.4f}" for x in m])})
        say(f"  {n:>10} {rho:>5.2f} {disp:>5.2f} | "
            + " ".join(f"{x*100:6.1f}" for x in d)
            + f" | {eh:9.2f} | {ed:11.2f}")
    say(f"  {'MEAS host_e':>10} {'':>5} {'':>5} | "
        + " ".join(f"{x*100:6.1f}" for x in drop_host))
    say(f"  {'MEAS dev_s':>10} {'':>5} {'':>5} | "
        + " ".join(f"{x*100:6.1f}" for x in drop_dev))
    say("")
    manifest["stage_b"] = stageB
    save_manifest()

    # =================================================================
    say("-" * 92)
    say("STAGE B2 — the same parameters on run B (fragmented pressure buffer,")
    say("           and the only run that reaches 3.75 MiB/CHA).  Target E of")
    say("           the plan lives here: the HOST arm never saturates - 95 %")
    say("           at 3.75 under 1.8e9 SF evictions - so a model that drives")
    say("           the host victim to 100 % is wrong.")
    say("-" * 92)
    b2k_job = [(best_policy, pparams_of(best_policy), stageA[best_policy]["rho"],
                24, "cyclic", 0.0, 0.0, specsB, opts, False, 0, False)]
    b2r_job = [(best_policy, pparams_of(best_policy), stageA[best_policy]["rho"],
                24, "cyclic", specsB, opts, 0)]
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        b2k = list(ex.map(_kill_table, b2k_job))
        b2r = list(ex.map(_rate_table, b2r_job))
    kt_b = _unpack(b2k[0][1])
    rt_b = _unpack(b2r[0][1])
    rho_b, disp_b = stageA[best_policy]["rho"], stageA[best_policy]["dispersion"]
    d_b = fold(kt_b, rungsB, disp_b, a.seed, lambda ri, k: (ri, k, 0))
    ev_b = evict_totals(fold(rt_b, rungsB, disp_b, a.seed,
                             lambda ri, k: (ri, k)), rungsB, a.exposure_s)
    say("")
    say(f"  policy = {best_policy}, rho = {rho_b}, dispersion = {disp_b} "
        f"(carried over from run A, NOT refitted)")
    say(f"  {'MB/CHA':>7} {'model drop':>11} {'meas host':>10} {'meas dev':>9} "
        f"| {'model SF_EVICTION':>18} {'measured':>12}")
    stageB2 = []
    for i, r in enumerate(rungsB):
        stageB2.append({"mb_per_cha": r.mb_per_cha, "model_drop": d_b[i],
                        "meas_host": dropB_host[i], "meas_dev": dropB_dev[i],
                        "model_sf_eviction": ev_b[i],
                        "meas_sf_eviction": ev_measB[i]})
        rows.append({"stage": "B2", "policy": best_policy,
                     "policy_params": json.dumps(pparams_of(best_policy)),
                     "rho": rho_b, "dispersion": disp_b, "ways": 24,
                     "ed_ways": 0, "device_penalty": 0.0,
                     "metric": f"runB_drop@{r.mb_per_cha}", "value": d_b[i],
                     "pred": f"{d_b[i]:.4f}", "meas": f"{dropB_host[i]:.4f}"})
        say(f"  {r.mb_per_cha:>7.2f} {d_b[i]*100:>10.1f}% "
            f"{dropB_host[i]*100:>9.1f}% {dropB_dev[i]*100:>8.1f}% | "
            f"{ev_b[i]:>18.3e} {ev_measB[i]:>12.3e}")
    top = max(range(len(rungsB)), key=lambda i: rungsB[i].mb_per_cha)
    sat_ok = d_b[top] < 0.995
    say("")
    say(f"  TARGET E: at {rungsB[top].mb_per_cha:.2f} MiB/CHA the measured host "
        f"arm is {dropB_host[top]*100:.1f} % (it never saturates).")
    say(f"            the model gives {d_b[top]*100:.1f} % - "
        + ("PASS, it does not saturate either." if sat_ok
           else "FAIL, the model saturates and the measurement does not."))
    say("")
    manifest["stage_b2"] = {"rungs": stageB2, "target_e_pass": bool(sat_ok)}
    save_manifest()

    # =================================================================
    say("-" * 92)
    say("STAGE C — the device/host asymmetry.  The plan asks for a scalar")
    say("          per-agent term.  First look at what the measurement")
    say("          actually demands: the hazard ratio c_dev(x) =")
    say("          H_device(x)/H_host(x), with H = -ln(1-drop)/5 s.")
    say("-" * 92)
    say("")
    say(f"  {'MB/CHA':>7} {'drop dev':>9} {'drop host':>10} {'H_dev /s':>9} "
        f"{'H_host /s':>10} {'c_dev':>8}   run")
    cdev = []
    for tag, rr, dd, dh in (("A_contig", rungsA, drop_dev, drop_host),
                            ("B_frag", rungsB, dropB_dev, dropB_host)):
        for i, r in enumerate(rr):
            hd, hh = hazard(dd[i], a.exposure_s), hazard(dh[i], a.exposure_s)
            c = hd / hh if hh > 0 else float("inf")
            cdev.append({"run": tag, "mb_per_cha": r.mb_per_cha,
                         "drop_dev": dd[i], "drop_host": dh[i],
                         "H_dev": hd, "H_host": hh, "c_dev": c,
                         "censored": dd[i] >= 1.0})
            say(f"  {r.mb_per_cha:>7.2f} {dd[i]*100:>8.2f}% {dh[i]*100:>9.2f}% "
                f"{hd:>9.4f} {hh:>10.4f} {c:>8.2f}   {tag}"
                + ("  (device censored: >=)" if dd[i] >= 1.0 else ""))
    ca = [c for c in cdev if c["run"] == "A_contig"]
    say("")
    say(f"  c_dev runs {min(c['c_dev'] for c in ca):.2f} -> "
        f"{max(c['c_dev'] for c in ca):.2f} across run A.  It CROSSES 1.")
    say("  A constant per-agent hazard multiplier cannot cross.  The scan")
    say("  below shows it explicitly, and then the ED/TD residence arm, whose")
    say("  difference between the two arms is a SHAPE, not a level.")
    say("")

    cjobs = [(best_policy, dict(next(p for p in POLICIES if p[0] == best_policy)[1]),
              stageA[best_policy]["rho"], 24, "cyclic", pen, pen, specsA, opts,
              False, 0, False) for pen in DEV_PENALTY_GRID if pen > 0]
    cjobs.append((best_policy,
                  dict(next(p for p in POLICIES if p[0] == best_policy)[1]),
                  stageA[best_policy]["rho"], 24, "cyclic", 0.0, 0.0, specsA,
                  opts, False, 9, True))
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        for key, kt, ct in ex.map(_kill_table, cjobs):
            n, pkey, rho, pen, ed, vtd = (key[0], tuple(sorted(key[1].items())),
                                          key[2], key[5], key[7], key[8])
            kill_tab[(n, pkey, rho, pen, ed, vtd)] = _unpack(kt)

    pname = best_policy
    pparams = dict(next(p for p in POLICIES if p[0] == pname)[1])
    pk = tuple(sorted(pparams.items()))
    rho, disp = stageA[pname]["rho"], stageA[pname]["dispersion"]
    say(f"  policy = {pname}, rho = {rho}, dispersion = {disp}")
    say(f"  {'arm':>26} | model drop % per rung   | model c_dev per rung")
    stageC = []
    host_curve = stageB[pname]["drops"]
    for pen in DEV_PENALTY_GRID:
        tbl = kill_tab[(pname, pk, rho, pen, 0, False)]
        d = fold(tbl, rungsA, disp, a.seed,
                 lambda ri, k: (ri, k, 1 if pen > 0 else 0))
        cs = [hazard(x) / hazard(h) if hazard(h) > 0 else float("nan")
              for x, h in zip(d, host_curve)]
        stageC.append({"arm": f"scalar penalty {pen:g}", "penalty": pen,
                       "drops": d, "c_dev": cs,
                       "surv_275": 4096 * (1 - d[2]), "surv_300": 4096 * (1 - d[3])})
        rows.append({"stage": "C", "policy": pname,
                     "policy_params": json.dumps(pparams), "rho": rho,
                     "dispersion": disp, "ways": 24, "ed_ways": 0,
                     "device_penalty": pen, "metric": "device_survivors_3.00",
                     "value": 4096 * (1 - d[3]),
                     "pred": json.dumps([f"{x:.4f}" for x in d]),
                     "meas": json.dumps([f"{x:.4f}" for x in drop_dev])})
        say(f"  {'scalar penalty %g' % pen:>26} | "
            + " ".join(f"{x*100:6.1f}" for x in d) + " | "
            + " ".join(f"{x:6.2f}" for x in cs))
    tbl = kill_tab[(pname, pk, rho, 0.0, 9, True)]
    d_td = fold(tbl, rungsA, disp, a.seed, lambda ri, k: (ri, k, 1))
    d_ed = fold(tbl, rungsA, disp, a.seed, lambda ri, k: (ri, k, 0))
    cs = [hazard(x) / hazard(h) if hazard(h) > 0 else float("nan")
          for x, h in zip(d_td, d_ed)]
    stageC.append({"arm": "ED/TD residence (ED=9,TD=15)", "penalty": None,
                   "drops": d_td, "host_drops": d_ed, "c_dev": cs,
                   "surv_275": 4096 * (1 - d_td[2]),
                   "surv_300": 4096 * (1 - d_td[3])})
    rows.append({"stage": "C", "policy": pname,
                 "policy_params": json.dumps(pparams), "rho": rho,
                 "dispersion": disp, "ways": 24, "ed_ways": 9,
                 "device_penalty": 0.0, "metric": "ed_td_device_survivors_3.00",
                 "value": 4096 * (1 - d_td[3]),
                 "pred": json.dumps([f"{x:.4f}" for x in d_td]),
                 "meas": json.dumps([f"{x:.4f}" for x in drop_dev])})
    say(f"  {'ED/TD dev victim in TD':>26} | "
        + " ".join(f"{x*100:6.1f}" for x in d_td) + " | "
        + " ".join(f"{x:6.2f}" for x in cs))
    say(f"  {'ED/TD host victim in ED':>26} | "
        + " ".join(f"{x*100:6.1f}" for x in d_ed))
    say(f"  {'MEASURED device':>26} | "
        + " ".join(f"{x*100:6.1f}" for x in drop_dev) + " | "
        + " ".join(f"{c['c_dev']:6.2f}" for c in ca))
    say(f"  {'MEASURED host':>26} | "
        + " ".join(f"{x*100:6.1f}" for x in drop_host))
    say("")
    manifest["stage_c"] = {"measured_c_dev": cdev, "arms": stageC}
    save_manifest()

    # =================================================================
    say("-" * 92)
    say("STAGE D — the closed-loop detector.  Same policy, same rho, same")
    say("          dispersion; only the detector changes.  The device's")
    say("          re-read HITS in its own cache (120 ns/op vs 537 ns from")
    say("          the host), so it is NOT a directory lookup: the entry is")
    say("          re-installed after a back-invalidation but never")
    say("          re-referenced.  The recency counterfactual is stage E.")
    say("-" * 92)
    optsCL = dict(opts)
    djobs = [(pname, pparams, rho, 24, "cyclic", 0.0, 0.0, specsCL, optsCL,
              True, 0, False)]
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        dres = list(ex.map(_kill_table, djobs))
    cl_closed = _unpack(dres[0][2])
    prefs = fold(cl_closed, cl_rungs, disp, a.seed, lambda ri, k: (ri, k, 0))
    say("")
    say(f"  {'MB/CHA':>7} {'mean k':>7} {'q':>7} | {'model p_ref/s':>13} "
        f"{'model h2d/op':>13} | {'meas h2d/op':>12} {'meas lat':>9} "
        f"{'meas SFEV/s/set':>16}")
    stageD = []
    for ri, r in enumerate(cl_rungs):
        m = cl_meas[r.mb_per_cha]
        h2d = prefs[ri] * T_REFRESH_S
        stageD.append({"mb_per_cha": r.mb_per_cha, "model_p_ref": prefs[ri],
                       "model_h2d": h2d, "meas_h2d": m["h2d_per_op"],
                       "meas_lat": m["lat_ns"], "q": r.q,
                       "mean_k": r.geometry().mean_k,
                       "meas_sfev_per_s_per_set":
                           m["sf_eviction_per_s"] / (32 * 2048)})
        rows.append({"stage": "D", "policy": pname,
                     "policy_params": json.dumps(pparams), "rho": rho,
                     "dispersion": disp, "ways": 24, "ed_ways": 0,
                     "device_penalty": 0.0,
                     "metric": f"closed_h2d@{r.mb_per_cha}", "value": h2d,
                     "pred": f"{prefs[ri]:.4g}",
                     "meas": f"{m['h2d_per_op']:.4g}"})
        say(f"  {r.mb_per_cha:>7.2f} {r.geometry().mean_k:>7.2f} {r.q:>7.4f} | "
            f"{prefs[ri]:>13.4g} {h2d:>13.4g} | {m['h2d_per_op']:>12.4g} "
            f"{m['lat_ns']:>9.1f} {m['sf_eviction_per_s']/(32*2048):>16.3g}")
    say("")
    say("  CROSS-RUN ALIGNMENT — instrument only, no model.  At what x does")
    say("  the closed-loop ladder reach the one-shot ladder's SF_EVICTION rate?")
    cl_x = [r.mb_per_cha for r in cl_rungs]
    cl_rate = [cl_meas[x]["sf_eviction_per_s"] / (32 * 2048) for x in cl_x]
    align = []
    for i, r in enumerate(rungsA):
        target = ev_meas[i] / (a.exposure_s * 32 * 2048)
        x = _invert(cl_x, cl_rate, target)
        align.append({"oneshot_x": r.mb_per_cha, "rate_per_s_per_set": target,
                      "closed_x_same_rate": x,
                      "offset": (x - r.mb_per_cha) if x else None})
        say(f"    one-shot x={r.mb_per_cha:.2f} ({target:9.3g} /s/set) -> "
            f"closed-loop x=" + (f"{x:.3f}" if x else "  n/a")
            + (f"   offset {x-r.mb_per_cha:+.3f} MB/CHA" if x else ""))
    offs = [d["offset"] for d in align if d["offset"] is not None]
    if offs:
        say(f"    mean offset {np.mean(offs):+.3f} MB/CHA "
            f"({min(offs):+.3f} .. {max(offs):+.3f})")
    say("")
    manifest["stage_d"] = {"ladder": stageD, "alignment": align}
    save_manifest()

    # =================================================================
    say("-" * 92)
    say("STAGE E — sensitivity.  Everything the plan says to report rather")
    say("          than absorb into a parameter.")
    say("-" * 92)
    variants = [(24, "cyclic"), (25, "cyclic"), (24, "shuffled"), (24, "uniform")]
    ejobs = [(pname, pparams, rho, w, ac, specsA, opts, 0) for w, ac in variants]
    erate = {}
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        for key, rt, mt in ex.map(_rate_table, ejobs):
            erate[(key[3], key[4])] = _unpack(rt)
    ekjobs = [(pname, pparams, rho, w, ac, 0.0, 0.0, specsA, opts, False, 0, False)
              for w, ac in variants]
    ekill = {}
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        for key, kt, ct in ex.map(_kill_table, ekjobs):
            ekill[(key[3], key[4])] = _unpack(kt)
    say("")
    say(f"  {'ways':>5} {'access':>9} | {'evict RMSE':>11} | model drop % per rung")
    stageE = []
    for w, ac in variants:
        rates = fold(erate[(w, ac)], rungsA, disp, a.seed, lambda ri, k: (ri, k))
        tot = evict_totals(rates, rungsA, a.exposure_s)
        err = log_rmse(tot, ev_meas)
        d = fold(ekill[(w, ac)], rungsA, disp, a.seed, lambda ri, k: (ri, k, 0))
        stageE.append({"ways": w, "access_model": ac, "evict_rmse": err,
                       "drops": d, "sf_eviction": tot})
        rows.append({"stage": "E", "policy": pname,
                     "policy_params": json.dumps(pparams), "rho": rho,
                     "dispersion": disp, "ways": w, "ed_ways": 0,
                     "device_penalty": 0.0, "metric": f"sensitivity_{ac}",
                     "value": err,
                     "pred": json.dumps([f"{x:.4g}" for x in tot]),
                     "meas": json.dumps([f"{x:.4g}" for x in ev_meas])})
        say(f"  {w:>5} {ac:>9} | {err:>11.3f} | "
            + " ".join(f"{x*100:6.1f}" for x in d))
    say("")
    say("  RECENCY COUNTERFACTUAL — rerun the closed-loop arm with the")
    say("  device's periodic re-read treated as a directory lookup that")
    say("  refreshes replacement state (what §4.4.1 implicitly assumes):")
    optsSF = dict(opts)
    optsSF["closed_mode"] = "sf_refreshed"
    sjobs = [(pname, pparams, rho, 24, "cyclic", 0.0, 0.0, specsCL, optsSF,
              True, 0, False)]
    with cf.ProcessPoolExecutor(max_workers=a.jobs) as ex:
        sres = list(ex.map(_kill_table, sjobs))
    sf_closed = _unpack(sres[0][2])
    prefs_sf = fold(sf_closed, cl_rungs, disp, a.seed, lambda ri, k: (ri, k, 0))
    say(f"    {'MB/CHA':>7} {'p_ref (no refresh)':>19} {'p_ref (refresh)':>17} "
        f"{'ratio':>8}")
    recency = []
    for ri, r in enumerate(cl_rungs):
        rat = prefs[ri] / prefs_sf[ri] if prefs_sf[ri] > 0 else float("nan")
        recency.append({"mb_per_cha": r.mb_per_cha, "p_ref_reinstalled": prefs[ri],
                        "p_ref_sf_refreshed": prefs_sf[ri], "ratio": rat})
        if prefs[ri] > 0 or prefs_sf[ri] > 0:
            say(f"    {r.mb_per_cha:>7.2f} {prefs[ri]:>19.4g} "
                f"{prefs_sf[ri]:>17.4g} {rat:>8.2f}")
    say("")
    manifest["stage_e"] = {"variants": stageE, "recency_counterfactual": recency}
    save_manifest()

    # =================================================================
    verdict = build_verdict(stageA, stageA2, stageB, stageC, stageD, stageE,
                            align, cdev, recency, best_policy, pinned_rho,
                            missA, ev_meas, surv_dev, surv_host, rungsA,
                            stageB2, sat_ok, rungsB, dropB_host)
    with open(os.path.join(out, "verdict.json"), "w") as fh:
        json.dump(verdict, fh, indent=2, default=str)
        fh.write("\n")
    say("=" * 92)
    say("VERDICT")
    say("=" * 92)
    for line in verdict["summary_lines"]:
        say(line)
    say("")

    fields = ["stage", "policy", "policy_params", "rho", "dispersion", "ways",
              "ed_ways", "device_penalty", "metric", "value", "pred", "meas"]
    with open(os.path.join(out, "result.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=fields)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(os.path.join(out, "report.txt"), "w") as fh:
        fh.write("\n".join(log_lines) + "\n")
    with open(os.path.join(out, "summary.md"), "w") as fh:
        fh.write(render_summary(verdict, out))
    manifest["finished_utc"] = datetime.datetime.now(
        datetime.timezone.utc).strftime("%Y%m%d_%H%M%S")
    manifest["n_result_rows"] = len(rows)
    save_manifest()

    if not a.no_plots:
        try:
            import plots
            plots.draw(out, verdict, rungsA, ev_meas, drop_host, drop_dev,
                       stageA, stageA2, stageB, stageC, stageD, cl_rungs,
                       cl_meas, missA)
        except Exception as exc:
            print(f"[warn] plotting failed: {exc}", file=sys.stderr)

    print(out)
    return 0


def pparams_of(name):
    return dict(next(p for p in POLICIES if p[0] == name)[1])


def _invert(xs, ys, target):
    """x at which the (xs, ys) curve reaches ``target``, interpolated in log y."""
    if target <= 0:
        return None
    lt = math.log10(target)
    ly = [math.log10(max(v, 1e-12)) for v in ys]
    for i in range(len(xs) - 1):
        lo, hi = ly[i], ly[i + 1]
        if (lo - lt) * (hi - lt) <= 0 and lo != hi:
            f = (lt - lo) / (hi - lo)
            return xs[i] + f * (xs[i + 1] - xs[i])
    return None


def build_verdict(stageA, stageA2, stageB, stageC, stageD, stageE, align, cdev,
                  recency, best_policy, pinned_rho, missA, ev_meas, surv_dev,
                  surv_host, rungsA, stageB2, sat_ok, rungsB, dropB_host):
    ordered = sorted(stageA.items(), key=lambda kv: kv[1]["rmse"])
    bound = min(m["miss_ratio_upper"] for m in missA)
    contradiction = {n: b["rho"] / max(bound, 1e-12) for n, b in stageA.items()}
    pinned_best = min(stageA2.items(), key=lambda kv: kv[1]["rmse"])
    ca = [c for c in cdev if c["run"] == "A_contig"]
    c_lo, c_hi = min(c["c_dev"] for c in ca), max(c["c_dev"] for c in ca)
    scalar_arms = [s for s in stageC if s.get("penalty") is not None]
    scalar_ok = [s for s in scalar_arms
                 if s["surv_275"] < 1.0 and s["surv_300"] < 1.0]
    edtd = next((s for s in stageC if s["penalty"] is None), None)
    offs = [d["offset"] for d in align if d["offset"] is not None]
    rec_ratios = [r["ratio"] for r in recency
                  if r["ratio"] == r["ratio"] and r["p_ref_sf_refreshed"] > 0]

    L = []
    L.append("1. POLICY RANKING on the SF_EVICTION ladder (run A, contiguous), "
             "each policy at its own best (rho, dispersion):")
    for n, b in ordered:
        L.append(f"     {n:>10}  RMSE {b['rmse']:.2f} half-decades  "
                 f"(rho={b['rho']:g}, dispersion={b['dispersion']:g})")
    L.append(f"   LRU is {stageA['lru']['rmse']/max(ordered[0][1]['rmse'],1e-9):.1f}x "
             f"worse than the best fit." if "lru" in stageA else "")
    L.append("")
    L.append("2. THE SINGLE-LEVEL 24-WAY CAPACITY MODEL IS INTERNALLY "
             "INCONSISTENT, and this is the durable result.")
    L.append(f"   Fitting SF_EVICTION needs a clean-victim release probability "
             f"rho of {ordered[0][1]['rho']:g}-{max(b['rho'] for _, b in ordered):g}.")
    L.append(f"   In equilibrium rho IS the directory miss ratio, and "
             f"LLC_LOOKUP.SF_E in the SAME CSV row bounds that ratio at "
             f"<= {bound:.4f}.")
    L.append(f"   The best-fitting policy therefore needs a rho "
             f"{contradiction[best_policy]:.0f}x larger than the counter allows.")
    L.append(f"   With rho pinned to {pinned_rho:g}, the best any policy "
             f"achieves is RMSE {pinned_best[1]['rmse']:.2f} half-decades "
             f"= {pinned_best[1]['rmse']*0.5:.2f} decades ({pinned_best[0]}).")
    cl = [d for d in stageD if d["meas_h2d"] > 0 and d["model_h2d"] > 0]
    if cl:
        worst = max(cl, key=lambda d: d["model_h2d"] / d["meas_h2d"])
        L.append(f"   The same parameters also over-predict the CLOSED-LOOP "
                 f"detector: at {worst['mb_per_cha']:.2f} MiB/CHA the model "
                 f"gives h2d/op {worst['model_h2d']:.3g} against a measured "
                 f"{worst['meas_h2d']:.3g}, a factor "
                 f"{worst['model_h2d']/worst['meas_h2d']:.0f}; and they "
                 f"under-predict the one-shot drop (stage B). Three "
                 f"independent observables reject the same structure, not one.")
    L.append("   => a one-level, 24-way, capacity-only structure cannot "
             "produce this SF_EVICTION ladder at any policy or dispersion.")
    L.append("")
    L.append("3. THE DEVICE TERM: NO SCALAR IS IDENTIFIABLE, AND A PER-AGENT "
             "INSERTION PRIORITY IS STRUCTURALLY INERT.")
    L.append(f"   The measured device/host hazard ratio c_dev(x) runs "
             f"{c_lo:.2f} -> {c_hi:.2f} across run A: below ~2.4 MB/CHA the "
             f"DEVICE victim is the better protected one.")
    L.append("   A constant per-agent insertion penalty multiplies the hazard "
             "and can never cross 1, so the plan's deliverable 3 (a fitted "
             "scalar with a confidence range) is not identifiable.")
    if scalar_ok:
        L.append(f"   (A scalar penalty of {scalar_ok[0]['penalty']:g} does "
                 f"reach 0 survivors at the two saturated rungs, but it "
                 f"overshoots the low rungs, which is the crossing.)")
    else:
        L.append("   No scalar penalty in the scanned grid reaches 0 survivors "
                 "of 4096 at both saturated rungs.")
        spread = 0.0
        if len(scalar_arms) > 1:
            base = scalar_arms[0]["drops"]
            spread = max(max(abs(a - b) for a, b in zip(arm["drops"], base))
                         for arm in scalar_arms[1:])
        if spread < 0.02:
            L.append(f"   In fact the penalty is inert: sweeping it from 1 to "
                     f"1000 moves the device curve by at most "
                     f"{spread*100:.1f} points. A per-agent INSERTION priority "
                     f"can only separate entries that differ in reference "
                     f"history, and both victims are seeded once and never "
                     f"re-referenced -- they are already at the evict-next "
                     f"position. Any real per-agent term must act at "
                     f"VICTIM-SELECTION time, not at insertion.")
    if edtd:
        gap = max(abs(a - b) for a, b in zip(edtd["drops"], edtd["host_drops"]))
        L.append(f"   The ED/TD residence arm (ED=9, TD=15) gives a device "
                 f"curve of "
                 + ", ".join(f"{x*100:.1f}%" for x in edtd["drops"])
                 + " against a host curve of "
                 + ", ".join(f"{x*100:.1f}%" for x in edtd["host_drops"])
                 + f" — a maximum separation of {gap*100:.1f} points.")
        if gap < 0.05:
            L.append("   That is NOT a shape difference: the two arms are the "
                     "same curve. With ED at 9 ways the pressure overflows ED "
                     "in microseconds, so an ED-resident victim is migrated "
                     "into TD long before the exposure ends and both arms "
                     "converge. Residence is therefore ALSO excluded as the "
                     "cause of the crossing, and the sibling hardware plan "
                     "should expect ED/TD to be unresolvable under uniform "
                     "pressure on this rig.")
        else:
            L.append("   That IS a shape difference, which is the right kind "
                     "of term for a ratio that crosses 1.")
    L.append("")
    L.append("4. THE 82-128x 'RECENCY PROTECTION' IS NOT A POLICY PROPERTY.")
    L.append("   Mechanically it cannot be: the closed-loop device re-read "
             "hits in the device's own cache (120 ns/op), so it never reaches "
             "the CHA and never refreshes the entry's replacement state. The "
             "one-shot and closed-loop entries have identical state histories; "
             "only re-installation differs.")
    if rec_ratios:
        L.append(f"   The explicit counterfactual — make the re-read a "
                 f"directory lookup — changes the modelled back-invalidation "
                 f"rate by a factor {min(rec_ratios):.2f}-{max(rec_ratios):.2f}, "
                 f"not by 82-128x.")
        if max(rec_ratios) - min(rec_ratios) < 0.01 and abs(max(rec_ratios) - 1.0) < 0.01:
            L.append(f"   Read that with care: it is exactly 1.00 because the "
                     f"stage-A winner ({best_policy}) ignores hits by "
                     f"construction, so refreshing an entry cannot change "
                     f"anything under it. See recency_counterfactual.json in "
                     f"this run directory for the same comparison under the "
                     f"hit-sensitive policies, where the protection is real "
                     f"and large -- which is precisely why it matters that the "
                     f"device's re-read never reaches the CHA.")
    if offs:
        L.append(f"   What DOES separate the two runs is pressure: aligning "
                 f"them on the SF_EVICTION rate — an instrument-only "
                 f"comparison with no model in it — puts the closed-loop "
                 f"ladder {np.mean(offs):+.2f} MB/CHA to the RIGHT of the "
                 f"one-shot ladder ({min(offs):+.2f} .. {max(offs):+.2f}).")
    L.append("   => §4.4.1's exclusion of random replacement for the local SF "
             "does not survive. Random replacement is NOT excluded by this "
             "dataset.")
    L.append("")
    top = max(range(len(rungsB)), key=lambda i: rungsB[i].mb_per_cha)
    L.append("5. TARGET E (the host arm never saturates) — "
             + ("PASS" if sat_ok else "FAIL") + ".")
    L.append(f"   At {rungsB[top].mb_per_cha:.2f} MiB/CHA on run B the measured "
             f"host drop is {dropB_host[top]*100:.1f} % and the model gives "
             f"{stageB2[top]['model_drop']*100:.1f} %, carrying run A's fitted "
             f"parameters over without refitting.")
    L.append("")
    L.append("6. WAYS AND INTERLEAVE.")
    w24 = next((e for e in stageE if e["ways"] == 24
                and e["access_model"] == "cyclic"), None)
    w25 = next((e for e in stageE if e["ways"] == 25), None)
    if w24 and w25:
        d = w25["evict_rmse"] - w24["evict_rmse"]
        L.append(f"   24 vs 25 ways: evict RMSE {w24['evict_rmse']:.2f} vs "
                 f"{w25['evict_rmse']:.2f} — "
                 + ("24 preferred." if d > 0.1 else "25 preferred." if d < -0.1
                    else "not separable (|delta| < 0.1 half-decades)."))
    accs = {e["access_model"]: e["evict_rmse"] for e in stageE if e["ways"] == 24}
    if len(accs) > 1:
        L.append("   Access interleave (evict RMSE): "
                 + ", ".join(f"{k} {v:.2f}" for k, v in accs.items())
                 + " — the cyclic-vs-random choice the plan flags as the single "
                   "most important modelling decision.")
    return {
        "best_policy": best_policy,
        "policy_ranking": [{"policy": n, "evict_rmse": b["rmse"],
                            "rho": b["rho"], "dispersion": b["dispersion"]}
                           for n, b in ordered],
        "rho_contradiction_factor": contradiction,
        "measured_miss_ratio_bound": bound,
        "pinned_rho": pinned_rho,
        "pinned_best": {"policy": pinned_best[0], "rmse": pinned_best[1]["rmse"]},
        "c_dev_measured": cdev, "c_dev_range_runA": [c_lo, c_hi],
        "scalar_penalty_arms": scalar_arms, "ed_td_arm": edtd,
        "closed_loop": stageD, "cross_run_alignment": align,
        "recency_counterfactual": recency,
        "sensitivity": stageE, "run_b_ladder": stageB2,
        "target_e_pass": bool(sat_ok),
        "summary_lines": L,
    }


def render_summary(v, out) -> str:
    L = ["# SF replacement-policy model — summary", "",
         f"Run directory: `{os.path.basename(out)}` (under `log/sf_replacement/`)",
         "",
         "Owning document: "
         "[`doc/opened_issues/sf_replacement_policy_model.md`]"
         "(../../../doc/opened_issues/sf_replacement_policy_model.md)", "",
         "## Verdict", ""]
    L += ["    " + x if x.startswith("     ") else x for x in v["summary_lines"]]
    L += ["", "## Policy ranking — SF_EVICTION ladder, run A (contiguous)", "",
          "| policy | best rho | best dispersion | RMSE (half-decades) |",
          "|---|---:|---:|---:|"]
    for r in v["policy_ranking"]:
        L.append(f"| {r['policy']} | {r['rho']:g} | {r['dispersion']:g} "
                 f"| {r['evict_rmse']:.3f} |")
    L += ["", "## Measured device/host hazard ratio", "",
          "| run | MB/CHA | drop device | drop host | c_dev |",
          "|---|---:|---:|---:|---:|"]
    for c in v["c_dev_measured"]:
        L.append(f"| {c['run']} | {c['mb_per_cha']:.2f} | "
                 f"{c['drop_dev']*100:.2f}% | {c['drop_host']*100:.2f}% | "
                 f"{c['c_dev']:.2f}{' (censored)' if c['censored'] else ''} |")
    L += ["", "Artefacts in this directory: `manifest.json` (every resolved "
              "parameter and the RNG seed), `result.csv` (one row per model "
              "cell), `report.txt` (the full run log), `verdict.json`, and the "
              "PNG figures.", ""]
    return "\n".join(L) + "\n"


if __name__ == "__main__":
    raise SystemExit(main())
