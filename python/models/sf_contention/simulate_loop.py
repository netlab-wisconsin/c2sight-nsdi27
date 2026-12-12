#!/usr/bin/env python3
"""Discrete-event simulation of the device's serialized RdShared hit loop.

WHAT IS SIMULATED, AND WHAT IS NOT.  The simulated object is the DETECTOR —
the device loop exactly as ``host_ws_knee_probe`` runs it: 4096 lines walked in
order, one op in flight, a hit costs 120 ns, a lost line costs 537 ns and is
re-installed by that very access.  The host directory itself is NOT simulated;
its effect enters as one number per rung, the per-entry eviction hazard ``e``
(1/s).  This split is deliberate: a mechanistic single-level model of the
directory is EXCLUDED by hardware counters (sf_replacement_policy_model.md
section 7.3 — fitting the eviction ladder needs a directory miss ratio 39x
above what LLC_LOOKUP.SF_E allows), so a from-scratch structure simulation
would draw a knowingly wrong line.  What the mechanism claim actually says is
"the figure's shape is the LOOP's arithmetic, not the structure's" — and that
is exactly the part this file simulates.

Two drive modes, two different claims:

``--drive h2d`` (the figure overlay)
    Per rung, ``e`` is inverted from the H2D hardware counter of the SAME run
    the figure plots (`h2d_lat_per_op`, the CXL.cache H2D request channel — a
    count, not a latency).  The simulation then produces the rung's mean
    LATENCY.  That is a real test with no fitted parameter: the model is only
    told how often lines die, and it must predict the whole latency curve —
    including the non-monotone 2.75 bump — from loop arithmetic alone.  What
    it cannot test is where the hazard comes from.

``--drive passive`` (the cross-experiment check)
    Per rung, ``e`` comes from the one-shot fine ladder
    (`log/sf_ed_td/fine_ed_20260818_064615`), a DIFFERENT experiment with no
    device loop in it.  The simulation predicts this figure's miss rate and
    latency with no input from this figure at all.  Coverage ends where the
    one-shot detector saturates (drop = 4096/4096, i.e. e >= ln(4096)/5 s =
    1.66/s, at ~3.38 MB/core): beyond that the independent instrument can only
    bound the hazard from below, so rows there carry ``e_is_floor = 1`` and
    the predicted miss rate is a lower bound.

MECHANICS.  Per lap, line ``i``'s death probability is ``1 - exp(-e * dt_i)``
where ``dt_i`` is the time since ITS last visit — exactly one loop period,
which itself depends on how many lines died last lap (a dead lap is slower, so
entries age more: the loop-slowdown feedback).  The lap loop carries that
coupling; within a lap the deaths are independent Bernoulli draws (numpy).
Seeded and deterministic.  The analytic fixed point in ``contention.py`` is
the infinite-lap limit of the same process; the driver asserts the simulation
agrees with it to Monte-Carlo precision, so neither can drift from the other.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import contention as K  # noqa: E402
import measured as M  # noqa: E402

T_EXPOSURE_S = 5.0
N_VICTIMS = 4096

#: The figure's own run (v6 data): 13 rungs, 1.0-4.0 MiB/core, 32 cores.
FIGURE_CSV = "doc/writing/plots/mod_sf/knee/data/host_ws_knee.csv"


# ---------------------------------------------------------------------------


def simulate(e_hz: float, loop: K.DeviceLoop, laps: int, warmup: int,
             rng: np.random.Generator) -> tuple[float, float]:
    """Return (miss_frac, mean_latency_ns) of the steady-state loop at @e_hz."""
    if e_hz <= 0.0:
        return 0.0, loop.t_hit_s * 1e9
    n = loop.n_lines
    # Every line's age at its next visit is one loop period; start from the
    # all-hit period and let the feedback build up over the warmup laps.
    dt = loop.loop_period_s(0.0)
    misses = 0
    ops = 0
    time_s = 0.0
    for lap in range(laps):
        p = -math.expm1(-e_hz * dt)
        dead = int(rng.binomial(n, p))
        lap_time = n * loop.t_hit_s + dead * loop.dt_miss_s
        if lap >= warmup:
            misses += dead
            ops += n
            time_s += lap_time
        dt = lap_time
    miss_frac = misses / ops
    mean_lat_ns = time_s / ops * 1e9
    return miss_frac, mean_lat_ns


# ---------------------------------------------------------------------------


def rungs_h2d() -> list[dict]:
    """The figure's rungs with hazard inverted from its own H2D counter."""
    loop = None  # placeholder; inversion needs the loop, done by caller
    path = os.path.join(M.REPO, FIGURE_CSV)
    out = []
    with open(path) as fh:
        for r in csv.DictReader(fh):
            if r["valid"] != "1":
                continue
            out.append(dict(
                mb_per_core=float(r["host_ws_mib"]),
                measured_miss=float(r["h2d_lat_per_op_mean"]),
                measured_lat_ns=float(r["latency_ns_mean"]),
            ))
    return out


def rungs_passive(loop: K.DeviceLoop) -> list[dict]:
    """The one-shot fine ladder's rungs with the hazard each drop implies."""
    out = []
    for x, drop, n in M.passive_drop_curve():
        e = K.passive_invert(drop, T_EXPOSURE_S, N_VICTIMS)
        floor = e is None
        out.append(dict(
            mb_per_core=x,
            e_hz=(K.saturation_floor(T_EXPOSURE_S, N_VICTIMS) if floor else e),
            e_is_floor=int(floor),
            oneshot_drop=drop,
            n_cells=n,
        ))
    return out


# ---------------------------------------------------------------------------


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--drive", choices=("h2d", "passive"), default="h2d")
    ap.add_argument("--laps", type=int, default=20000)
    ap.add_argument("--warmup", type=int, default=200)
    ap.add_argument("--seed", type=int, default=20260818)
    ap.add_argument("--out", default=None, help="output CSV path")
    args = ap.parse_args()

    loop = K.DeviceLoop()
    rng = np.random.default_rng(args.seed)
    rows = []

    if args.drive == "h2d":
        for r in rungs_h2d():
            e = loop.invert(r["measured_miss"])
            if e is None:
                continue
            sim_miss, sim_lat = simulate(e, loop, args.laps, args.warmup, rng)
            ana = loop.miss_frac(e)
            # The simulation and the analytic fixed point are the same physics;
            # if they disagree beyond MC noise, one of them is wrong.
            if ana > 1e-6:
                assert abs(sim_miss - ana) / ana < 0.15, \
                    f"MC {sim_miss:.3e} vs analytic {ana:.3e} at e={e:.3g}"
            rows.append(dict(
                drive="h2d", mb_per_core=r["mb_per_core"], e_hz=e, e_is_floor=0,
                sim_miss_frac=sim_miss, sim_latency_ns=sim_lat,
                measured_miss_frac=r["measured_miss"],
                measured_latency_ns=r["measured_lat_ns"],
            ))
    else:
        for r in rungs_passive(loop):
            sim_miss, sim_lat = simulate(r["e_hz"], loop, args.laps,
                                         args.warmup, rng)
            rows.append(dict(
                drive="passive", mb_per_core=r["mb_per_core"],
                e_hz=r["e_hz"], e_is_floor=r["e_is_floor"],
                sim_miss_frac=sim_miss, sim_latency_ns=sim_lat,
                oneshot_drop=r["oneshot_drop"], n_cells=r["n_cells"],
            ))

    cols = sorted({k for r in rows for k in r})
    out = args.out
    if out:
        with open(out, "w", newline="") as fh:
            wr = csv.DictWriter(fh, fieldnames=cols)
            wr.writeheader()
            wr.writerows(rows)
        meta = dict(
            generated_by="python/models/sf_contention/simulate_loop.py",
            drive=args.drive, laps=args.laps, warmup=args.warmup,
            seed=args.seed,
            loop=dict(n_lines=loop.n_lines, t_hit_ns=loop.t_hit_s * 1e9,
                      dt_miss_ns=loop.dt_miss_s * 1e9),
            inputs=(FIGURE_CSV if args.drive == "h2d"
                    else M.PASSIVE_RUN + "/result.csv"),
        )
        with open(os.path.splitext(out)[0] + "_provenance.json", "w") as fh:
            json.dump(meta, fh, indent=2)
        print(f"wrote {out}")
    for r in rows:
        print({k: (f"{v:.6g}" if isinstance(v, float) else v)
               for k, v in r.items()})
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
