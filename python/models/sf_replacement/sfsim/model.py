"""From per-set physics to the two detectors' observables.

The simulator in :mod:`sfsim.setsim` answers "what happens in ONE set with k
pressure lines".  This module does the two things on top of it that the plan
(doc/opened_issues/sf_replacement_policy_model.md §3.5) insists on:

1. average over the k distribution (:mod:`sfsim.geometry`), and
2. push the result through **both** detector transfer functions, so a
   parameter set is scored against the 5 s one-shot arm and the 0.49 ms
   closed-loop arm at the same time.

Detector transfer functions
---------------------------

one-shot drop
    ``drop = P(the entry is evicted at least once in T = 5 s)``.  The entry is
    never re-installed, so the first eviction is absorbing and the simulator
    reports this directly as ``dead_frac``.

closed-loop
    ``h2d_per_op = p_refreshed * t_refresh`` where ``p_refreshed`` is the
    per-entry back-invalidation rate and ``t_refresh`` = 4096 x 120 ns.
    ``lat_ns = 120 + miss_per_op * 417`` (parent §4.1 Confirmation 1).

SF_EVICTION
    ``evictions_total = <per-set eviction rate> * n_cha * n_sets * T``.  This
    target is NOT in the plan and is added here because it is the strongest
    constraint available: it spans 4.3e4 -> 1.8e9 over the same four rungs and
    is measured by an independent hardware counter.
"""

from __future__ import annotations

import math
from dataclasses import dataclass, asdict

import numpy as np

from .geometry import Geometry, k_distribution
from .setsim import SetSpec, VictimMode, simulate

T_REFRESH_S = 4096 * 120e-9      # 491.52 us: one device pass over the window
LAT_HIT_NS = 120.0
LAT_MISS_EXTRA_NS = 417.0


@dataclass
class Rung:
    """One point on the pressure ladder, entirely from measured numbers."""
    mb_per_cha: float
    ws_bytes_per_core: int
    host_gib_s: float            # aggregate achieved bandwidth
    q: float                     # SF_E lookups / completed lines
    n_cores: int = 31
    n_cha: int = 32

    @property
    def t_cycle_s(self) -> float:
        """Per-core scan period = W_core / (bandwidth / n_cores)."""
        per_core = self.host_gib_s * (1 << 30) / self.n_cores
        return self.ws_bytes_per_core / per_core

    def geometry(self, **kw) -> Geometry:
        return Geometry(ws_bytes_per_core=self.ws_bytes_per_core,
                        n_cores=self.n_cores, n_cha=self.n_cha, **kw)


@dataclass
class ModelParams:
    policy: str = "lru"
    policy_params: dict = None
    ways: int = 24
    k_model: str = "poisson"
    cv: float = 0.0
    access_model: str = "cyclic"
    device_penalty: float = 0.0
    device_hit_penalty: float = 0.0
    n_sets: int = 512
    exposure_s: float = 5.0
    rate_window_s: float = 0.02
    closed_window_s: float = 0.05
    pmf_floor: float = 1e-4
    seed: int = 20260818

    def __post_init__(self):
        if self.policy_params is None:
            self.policy_params = {}

    def key(self) -> str:
        d = asdict(self)
        d["policy_params"] = sorted(self.policy_params.items())
        return repr(sorted(d.items()))


class ModelRunner:
    """Caches per-k simulations, which is where all the CPU time goes."""

    def __init__(self, params: ModelParams):
        self.p = params
        self._cache: dict = {}

    # ---- one k ---------------------------------------------------------
    def _spec(self, k: int, rung: Rung, victim: VictimMode,
              is_device: bool) -> SetSpec:
        return SetSpec(k=k, ways=self.p.ways, q=rung.q,
                       t_cycle_s=rung.t_cycle_s, t_refresh_s=T_REFRESH_S,
                       access_model=self.p.access_model,
                       victim=victim, victim_is_device=is_device)

    def _pol_params(self, is_device: bool) -> dict:
        pp = dict(self.p.policy_params)
        if is_device and (self.p.device_penalty or self.p.device_hit_penalty):
            pp["device_penalty"] = self.p.device_penalty
            pp["device_hit_penalty"] = self.p.device_hit_penalty
        return pp

    def kill_prob(self, k: int, rung: Rung, is_device: bool) -> float:
        key = ("kill", k, is_device, round(rung.q, 6), round(rung.t_cycle_s, 12))
        if key in self._cache:
            return self._cache[key]
        # A set that cannot overflow can never evict: k pressure lines plus the
        # victim need k + 1 <= ways.  Short-circuit, it is exact.
        if k + 1 <= self.p.ways:
            self._cache[key] = 0.0
            return 0.0
        spec = self._spec(k, rung, VictimMode.STALE, is_device)
        rng = np.random.default_rng(self.p.seed + 7919 * k + (1 if is_device else 0))
        res = simulate(spec, self.p.n_sets, self.p.exposure_s,
                       self.p.policy, self._pol_params(is_device), rng)
        self._cache[key] = res.dead_frac
        return res.dead_frac

    def evict_rate(self, k: int, rung: Rung) -> float:
        key = ("rate", k, round(rung.q, 6), round(rung.t_cycle_s, 12))
        if key in self._cache:
            return self._cache[key]
        if k <= self.p.ways:
            self._cache[key] = 0.0
            return 0.0
        spec = self._spec(k, rung, VictimMode.NONE, False)
        rng = np.random.default_rng(self.p.seed + 104729 * k)
        res = simulate(spec, max(self.p.n_sets // 4, 64), self.p.rate_window_s,
                       self.p.policy, self._pol_params(False), rng)
        self._cache[key] = res.evict_rate_per_set
        return res.evict_rate_per_set

    def closed_rate(self, k: int, rung: Rung, is_device: bool,
                    mode: VictimMode = VictimMode.REINSTALLED) -> float:
        key = ("closed", k, is_device, mode.value,
               round(rung.q, 6), round(rung.t_cycle_s, 12))
        if key in self._cache:
            return self._cache[key]
        if k + 1 <= self.p.ways:
            self._cache[key] = 0.0
            return 0.0
        spec = self._spec(k, rung, mode, is_device)
        rng = np.random.default_rng(self.p.seed + 15485863 * k)
        res = simulate(spec, max(self.p.n_sets // 4, 64), self.p.closed_window_s,
                       self.p.policy, self._pol_params(is_device), rng)
        self._cache[key] = res.victim_evict_rate
        return res.victim_evict_rate

    # ---- one rung ------------------------------------------------------
    def rung_observables(self, rung: Rung, is_device: bool,
                         closed_mode: VictimMode = VictimMode.REINSTALLED,
                         want_closed: bool = True) -> dict:
        geo = rung.geometry()
        rng = np.random.default_rng(self.p.seed)
        ks, pmf = k_distribution(geo, self.p.k_model, cv=self.p.cv, rng=rng)
        keep = pmf > self.p.pmf_floor
        ks, pmf = ks[keep], pmf[keep]
        pmf = pmf / pmf.sum()

        drop = 0.0
        ev = 0.0
        pref = 0.0
        for k, w in zip(ks.tolist(), pmf.tolist()):
            drop += w * self.kill_prob(int(k), rung, is_device)
            ev += w * self.evict_rate(int(k), rung)
            if want_closed:
                pref += w * self.closed_rate(int(k), rung, is_device, closed_mode)

        h2d = pref * T_REFRESH_S
        return {
            "mb_per_cha": rung.mb_per_cha,
            "mean_k": geo.mean_k,
            "t_cycle_us": rung.t_cycle_s * 1e6,
            "set_lookup_rate_hz": geo.mean_k * rung.q / rung.t_cycle_s,
            "drop": drop,
            "drop_pct": 100.0 * drop,
            "survivors_of_4096": 4096.0 * (1.0 - drop),
            "sf_eviction_total": ev * rung.n_cha * geo.n_sets * self.p.exposure_s,
            "p_refreshed_hz": pref,
            "h2d_per_op": h2d,
            "lat_ns": LAT_HIT_NS + h2d * LAT_MISS_EXTRA_NS,
            "p_stale_hz": (-math.log(max(1.0 - drop, 1e-12)) / self.p.exposure_s),
        }

    def ladder(self, rungs: list[Rung], is_device: bool, **kw) -> list[dict]:
        return [self.rung_observables(r, is_device, **kw) for r in rungs]
