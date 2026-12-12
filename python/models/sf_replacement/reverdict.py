#!/usr/bin/env python3
"""Rebuild a run's verdict.json and summary.md from its manifest.

File:        python/models/sf_replacement/reverdict.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
  run_model.py writes every stage's numbers into manifest.json as it goes, so
  the verdict is a pure function of the manifest.  When the *wording* or the
  *scoring* of the verdict is corrected, the run does not have to be repeated:
  point this at the run directory and it regenerates verdict.json and
  summary.md from the numbers already recorded.

  This exists because a model run costs hours and a verdict sentence costs
  seconds, and because re-running to fix prose would silently change every
  number underneath it (the RNG stream depends on the call order).
Usage:
  python3 python/models/sf_replacement/reverdict.py log/sf_replacement/<stamp>
  Run as a NORMAL USER.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from dataclasses import dataclass

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from run_model import build_verdict, render_summary  # noqa: E402


@dataclass
class _Rung:
    """Only ``mb_per_cha`` is read by the verdict builder."""
    mb_per_cha: float


def rebuild(run_dir: str) -> dict:
    with open(os.path.join(run_dir, "manifest.json")) as fh:
        man = json.load(fh)

    stageA = man["stage_a"]
    stageA2 = man["stage_a2"]["fits"]
    pinned_rho = man["stage_a2"]["pinned_rho"]
    stageB = man["stage_b"]
    stageB2 = man["stage_b2"]["rungs"]
    sat_ok = man["stage_b2"]["target_e_pass"]
    stageC = man["stage_c"]["arms"]
    cdev = man["stage_c"]["measured_c_dev"]
    stageD = man["stage_d"]["ladder"]
    align = man["stage_d"]["alignment"]
    stageE = man["stage_e"]["variants"]
    recency = man["stage_e"]["recency_counterfactual"]

    tgt = man["measured_targets_runA"]
    inputs = man["measured_inputs_runA"]
    missA = [{"mb_per_cha": r["mb_per_cha"], "miss_ratio_upper": m}
             for r, m in zip(inputs, tgt["dir_miss_ratio_upper"])]
    rungsA = [_Rung(r["mb_per_cha"]) for r in inputs]
    rungsB = [_Rung(r["mb_per_cha"]) for r in stageB2]
    dropB_host = [r["meas_host"] for r in stageB2]
    best_policy = min(stageA.items(), key=lambda kv: kv[1]["rmse"])[0]

    return build_verdict(stageA, stageA2, stageB, stageC, stageD, stageE,
                         align, cdev, recency, best_policy, pinned_rho, missA,
                         tgt["sf_eviction"], tgt["survivors_device_s"],
                         tgt["survivors_host_e"], rungsA, stageB2, sat_ok,
                         rungsB, dropB_host)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    a = ap.parse_args(argv)

    verdict = rebuild(a.run_dir)
    with open(os.path.join(a.run_dir, "verdict.json"), "w") as fh:
        json.dump(verdict, fh, indent=2, default=str)
        fh.write("\n")
    with open(os.path.join(a.run_dir, "summary.md"), "w") as fh:
        fh.write(render_summary(verdict, a.run_dir))
    for line in verdict["summary_lines"]:
        print(line)
    print()
    print(os.path.join(a.run_dir, "verdict.json"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
