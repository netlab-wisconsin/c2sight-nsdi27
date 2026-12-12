"""Fitting the set model to both detectors at once.

The expensive part of the model is the per-set simulation, and it depends on
``(policy, rho, ways, rung, k)`` -- **not** on the k distribution.  So the
whole thing factorises:

1. :class:`Tables` simulates each ``k`` once and stores three numbers:
   the steady-state eviction rate, the probability the one-shot victim dies in
   5 s, and the closed-loop victim's re-eviction rate.
2. :func:`predict` folds those tables against a k distribution.  Changing
   ``hash_dispersion`` is then a re-weighting, not a re-simulation, which is
   what makes a grid search affordable without scipy.

Scoring
-------

The three observables live on wildly different scales, so each gets the error
metric its measurement noise deserves:

* **SF_EVICTION** spans 4e4 to 2e9 -- scored in log10, tolerance 0.5 decades
  (the rep-to-rep spread at a fixed rung reaches 50 % and the variant-to-variant
  spread reaches 51 %, so anything tighter is fitting noise).
* **drop** is a fraction in [0, 1] -- scored in absolute points, tolerance
  0.05 (the measured rep spread is 1-4 points, but the 0.29-0.42 MB/CHA layout
  term dwarfs that).
* **survivors** at the saturated rungs is scored separately as a hard
  constraint, because "exactly 0 of 4096" and "776-1507 of 4096" are the two
  sharpest facts in the dataset and a mean-squared error would smear them.
"""

from __future__ import annotations

import math
import os
from dataclasses import dataclass, asdict

import numpy as np

from .geometry import k_distribution
from .model import Rung, T_REFRESH_S, LAT_HIT_NS, LAT_MISS_EXTRA_NS
from .setsim import SetSpec, VictimMode, simulate

EVICT_TOL_DEX = 0.5      # decades
DROP_TOL = 0.05          # absolute fraction


@dataclass(frozen=True)
class PolicyCfg:
    name: str
    params: tuple = ()          # sorted (key, value) pairs
    rho: float = 0.0
    ways: int = 24
    access_model: str = "cyclic"
    device_penalty: float = 0.0
    device_hit_penalty: float = 0.0
    ed_ways: int = 0
    victim_in_td: bool = False

    @property
    def pdict(self) -> dict:
        return dict(self.params)

    def label(self) -> str:
        p = ",".join(f"{k}={v}" for k, v in self.params)
        s = f"{self.name}({p})" if p else self.name
        if self.device_penalty or self.device_hit_penalty:
            s += f"+dev({self.device_penalty:g}/{self.device_hit_penalty:g})"
        return f"{s} rho={self.rho:g} W={self.ways} {self.access_model}"


class Tables:
    """Per-k simulation results for one policy configuration and one ladder."""

    def __init__(self, cfg: PolicyCfg, rungs: list[Rung], seed: int = 20260818,
                 n_sets: int = 96, exposure_s: float = 5.0,
                 rate_window_s: float = 0.03, closed_window_s: float = 0.05,
                 hazard_window_s: float = 0.03, kmax: int = 48):
        self.cfg = cfg
        self.rungs = rungs
        self.seed = seed
        self.n_sets = n_sets
        self.exposure_s = exposure_s
        self.rate_window_s = rate_window_s
        self.closed_window_s = closed_window_s
        self.hazard_window_s = hazard_window_s
        self.kmax = kmax
        self.rate: dict[tuple[int, int], float] = {}
        self.miss: dict[tuple[int, int], float] = {}
        self.kill: dict[tuple[int, int, bool], float] = {}
        self.hazard: dict[tuple[int, int, bool], float] = {}
        self.closed: dict[tuple[int, int, bool, str], float] = {}

    # -- helpers ---------------------------------------------------------
    def _spec(self, ri: int, k: int, victim: VictimMode, dev: bool) -> SetSpec:
        r = self.rungs[ri]
        return SetSpec(k=k, ways=self.cfg.ways, q=r.q, t_cycle_s=r.t_cycle_s,
                       t_refresh_s=T_REFRESH_S,
                       access_model=self.cfg.access_model, victim=victim,
                       victim_is_device=dev, notify_prob=self.cfg.rho,
                       ed_ways=self.cfg.ed_ways,
                       victim_in_td=(self.cfg.victim_in_td and dev))

    def _pp(self, dev: bool) -> dict:
        pp = dict(self.cfg.pdict)
        if dev and (self.cfg.device_penalty or self.cfg.device_hit_penalty):
            pp["device_penalty"] = self.cfg.device_penalty
            pp["device_hit_penalty"] = self.cfg.device_hit_penalty
        return pp

    # -- the three tables ------------------------------------------------
    def rate_at(self, ri: int, k: int) -> float:
        """Steady-state SF evictions per second in a victim-free set."""
        key = (ri, k)
        if key not in self.rate:
            if k <= self.cfg.ways:
                # Exact, and it holds for every rho: only k distinct lines map
                # here, so occupancy can never reach ways + 1 and nothing is
                # ever evicted.  A release only makes the set emptier.  In that
                # regime every release is refilled by the next touch, so the
                # equilibrium directory miss ratio is exactly rho.
                self.rate[key] = 0.0
                self.miss[key] = self.cfg.rho
            else:
                rng = np.random.default_rng(self.seed + 104729 * k + 7 * ri)
                res = simulate(self._spec(ri, k, VictimMode.NONE, False),
                               self.n_sets, self.rate_window_s,
                               self.cfg.name, self._pp(False), rng)
                self.rate[key] = res.evict_rate_per_set
                self.miss[key] = res.miss_ratio
        return self.rate[key]

    def miss_at(self, ri: int, k: int) -> float:
        """Directory miss ratio -- the quantity LLC_LOOKUP.SF_E bounds."""
        self.rate_at(ri, k)
        return self.miss.get((ri, k), 0.0)

    def kill_at(self, ri: int, k: int, dev: bool) -> float:
        """P(the one-shot victim's entry is evicted at least once in 5 s).

        Measured as a stationary hazard (``VictimMode.IMMORTAL``) and pushed
        through ``1 - exp(-h T)``, which is ~250x cheaper than watching a
        first-passage event for 5 s of model time and has far better
        statistics.  ``exact_kill_at`` runs the direct version; the two agree
        to a few points (``test_sf_model.py``).
        """
        if k + 1 <= self.cfg.ways:
            return 0.0
        key = (ri, k, dev)
        if key not in self.kill:
            rng = np.random.default_rng(self.seed + 7919 * k + 13 * ri + int(dev))
            spec = self._spec(ri, k, VictimMode.IMMORTAL, dev)
            # Adaptive ENSEMBLE, not an adaptive window.  A hazard of 0.28/s
            # over a 0.02 s window and 96 sets is 0.5 expected events, so a
            # fixed short run reads ZERO for exactly the marginal k values that
            # carry the fit.  Both knobs buy events, but they cost differently:
            # the simulator advances all sets in lockstep with NumPy, so more
            # sets is nearly free per step, while a longer window costs steps
            # linearly -- and the step count is already k/t_cycle, which is
            # ~2e6 for a 5 s window at the top of the k range.  So escalate the
            # set count, and only fall back to a longer window once the arrays
            # are large enough that widening them stops paying.
            MIN_EVENTS = 10
            MAX_SETS = 12288
            n = self.n_sets
            window = self.hazard_window_s
            events, set_seconds = 0, 0.0
            for _ in range(5):
                res = simulate(spec, n, window, self.cfg.name,
                               self._pp(dev), rng)
                events += res.victim_evictions
                set_seconds += res.n_sets * res.seconds
                if events >= MIN_EVENTS:
                    break
                if n < MAX_SETS:
                    n = min(n * 8, MAX_SETS)
                elif window < 8 * self.hazard_window_s:
                    window *= 8.0
                else:
                    break
            h = events / set_seconds if set_seconds > 0 else 0.0
            self.kill[key] = 1.0 - math.exp(-h * self.exposure_s)
            self.hazard[key] = h
        return self.kill[key]

    def exact_kill_at(self, ri: int, k: int, dev: bool) -> float:
        """The direct 5 s first-passage version, for validation only."""
        if k + 1 <= self.cfg.ways:
            return 0.0
        rng = np.random.default_rng(self.seed + 7919 * k + 13 * ri + int(dev))
        res = simulate(self._spec(ri, k, VictimMode.STALE, dev),
                       self.n_sets, self.exposure_s,
                       self.cfg.name, self._pp(dev), rng)
        return res.dead_frac

    def closed_at(self, ri: int, k: int, dev: bool,
                  mode: VictimMode = VictimMode.REINSTALLED) -> float:
        """Steady-state back-invalidation rate of a re-installed victim."""
        if k + 1 <= self.cfg.ways:
            return 0.0
        key = (ri, k, dev, mode.value)
        if key not in self.closed:
            rng = np.random.default_rng(self.seed + 15485863 * k + 17 * ri)
            res = simulate(self._spec(ri, k, mode, dev),
                           max(self.n_sets // 2, 48), self.closed_window_s,
                           self.cfg.name, self._pp(dev), rng)
            self.closed[key] = res.victim_evict_rate
        return self.closed[key]

    def warm(self, dev_arms=(False, True), want_closed: bool = False,
             kmin: int | None = None):
        """Fill every table entry the folds can ask for."""
        lo = self.cfg.ways - 1 if kmin is None else kmin
        for ri in range(len(self.rungs)):
            for k in range(lo, self.kmax + 1):
                self.rate_at(ri, k)
                for dev in dev_arms:
                    self.kill_at(ri, k, dev)
                    if want_closed:
                        self.closed_at(ri, k, dev)


def predict(tab: Tables, ri: int, dispersion: float, dev: bool,
            rng: np.random.Generator, want_closed: bool = False,
            exposure_s: float = 5.0) -> dict:
    """Fold the per-k tables against the k distribution for one rung."""
    r = tab.rungs[ri]
    geo = r.geometry()
    ks, pmf = k_distribution(geo, "exact_layout", hash_dispersion=dispersion,
                             rng=rng, kmax=tab.kmax)
    keep = pmf > 0
    ks, pmf = ks[keep], pmf[keep]

    drop = sum(w * tab.kill_at(ri, int(k), dev) for k, w in zip(ks, pmf))
    ev = sum(w * tab.rate_at(ri, int(k)) for k, w in zip(ks, pmf))
    out = {
        "mb_per_cha": r.mb_per_cha,
        "mean_k": geo.mean_k,
        "sd_k": float(np.sqrt(((ks - geo.mean_k) ** 2 * pmf).sum())),
        "drop": drop,
        "survivors_of_4096": 4096.0 * (1.0 - drop),
        "evict_per_set_hz": ev,
        "sf_eviction_total": ev * r.n_cha * geo.n_sets * exposure_s,
    }
    if want_closed:
        pref = sum(w * tab.closed_at(ri, int(k), dev) for k, w in zip(ks, pmf))
        out["p_refreshed_hz"] = pref
        out["h2d_per_op"] = pref * T_REFRESH_S
        out["lat_ns"] = LAT_HIT_NS + pref * T_REFRESH_S * LAT_MISS_EXTRA_NS
    return out


def _log10(x: float, floor: float = 1.0) -> float:
    return math.log10(max(x, floor))


def score(preds: list[dict], meas: list[dict]) -> dict:
    """Per-target and total error.  Lower is better; 1.0 = one tolerance."""
    ev_err, drop_err = [], []
    for p, m in zip(preds, meas):
        if m.get("sf_eviction") is not None:
            ev_err.append((_log10(p["sf_eviction_total"]) -
                           _log10(m["sf_eviction"])) / EVICT_TOL_DEX)
        if m.get("drop") is not None:
            drop_err.append((p["drop"] - m["drop"]) / DROP_TOL)
    ev = float(np.sqrt(np.mean(np.square(ev_err)))) if ev_err else float("nan")
    dr = float(np.sqrt(np.mean(np.square(drop_err)))) if drop_err else float("nan")
    parts = [x for x in (ev, dr) if not math.isnan(x)]
    return {"evict_rmse": ev, "drop_rmse": dr,
            "total": float(np.sqrt(np.mean(np.square(parts)))) if parts else float("nan")}
