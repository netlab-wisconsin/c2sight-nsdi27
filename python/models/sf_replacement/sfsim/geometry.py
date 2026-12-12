"""How many pressure lines land on one (CHA, set) pair.

This is the model's occupancy input, and the plan
(doc/opened_issues/sf_replacement_policy_model.md §3.1) asks for it as
``k ~ Binomial(lines_per_CHA, 1/2048)``.  That is only one of four possible
answers, and the choice matters more than any policy parameter, so all four
are implemented and the driver reports the spread:

``poisson`` / ``binomial``
    The plan's assumption: every pressure line picks its (CHA, set) pair
    independently and uniformly.  ``Var[k] = E[k]``, i.e. sigma ~ 4.9 at
    E[k] = 24.

``exact_uniform``
    The other extreme.  The set index is PA[16:6], which is *inside* a 2 MiB
    page offset, so for a **contiguous** pressure buffer the number of lines
    per set index is fixed by arithmetic, not by chance
    (parent doc §4.5).  If the PA->CHA hash is a balanced XOR of address bits,
    each (CHA, set) pair receives an equal share and ``k`` is essentially
    deterministic.

``exact_layout``  (the default, and the one the driver fits)
    Enumerate the real physical addresses the probe walks -- per-core base
    ``pa_base + p * 4228 KiB``, first ``W`` bytes, set index PA[16:6] -- and
    get the per-set-index line count EXACTLY.  Only the PA->CHA hash is
    unknown, so it is the only thing sampled, with one parameter
    ``hash_dispersion``: 0 = a perfectly balancing hash (k is deterministic),
    1 = the hash is an independent uniform draw per line (which reproduces the
    Binomial prior above).  §4.5's ~0.4 MB/CHA layout term is exactly this
    parameter, so the driver fits it and reports it rather than hiding it.

``imbalanced``
    ``exact_uniform`` times a per-CHA load factor with coefficient of
    variation ``cv``.  This is the *one* knob that stands in for the unreversed
    hash, and §4.5 says it is worth ~0.4 MB/CHA of apparent capacity, so the
    driver fits it and reports it rather than hiding it.

All four take the same measured inputs: the pressure working set per core, the
core count, the CHA count and the set count.
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np

LINE_BYTES = 64
SETS_PER_CHA = 2048          # SF/LLC set index = PA[16:6]
SET_INDEX_SPAN = SETS_PER_CHA * LINE_BYTES   # 128 KiB


@dataclass
class Geometry:
    """The measured shape of one rung of host pressure."""
    ws_bytes_per_core: int       # host_ws_bytes from the manifest
    n_cores: int = 31            # pressure cores (the holder's pair is excluded)
    n_cha: int = 32              # SNC off on mnode3
    n_sets: int = SETS_PER_CHA
    pa_base: int = 146723045376  # manifest host_pressure_pa_base (run A)
    slice_bytes: int = 4228 * 1024   # per-core slice = --host-max-ws-per-core
    chunk_bytes: int = 0         # 0 or >= range => contiguous
    victim_lines: int = 4096

    @property
    def pressure_lines(self) -> int:
        return self.n_cores * (self.ws_bytes_per_core // LINE_BYTES)

    @property
    def lines_per_cha(self) -> float:
        return self.pressure_lines / self.n_cha

    @property
    def mean_k(self) -> float:
        """Mean pressure lines per (CHA, set) = the x axis in ways."""
        return self.lines_per_cha / self.n_sets

    @property
    def mb_per_cha(self) -> float:
        """The parent document's x axis: W_core * n_cores / n_cha.

        The document writes "MB/CHA" but its own ladder (3172K per core ->
        3.00) is binary: 3172 KiB * 31 / 32 = 3.00 MiB.  Keep the binary unit
        so the model's x axis is byte-identical to the measurement's.
        """
        return self.ws_bytes_per_core * self.n_cores / self.n_cha / (1 << 20)

    @property
    def ways_equivalent(self) -> float:
        """mean_k expressed the way the parent doc does: 8 ways per MB/CHA."""
        return self.mean_k


def set_index_counts(geo: "Geometry") -> np.ndarray:
    """Exact number of pressure lines per SF **set index**, from the real PAs.

    This is deterministic arithmetic, not sampling.  The probe gives physical
    core ``p`` the base ``pa_base + p * slice_bytes`` and walks the first
    ``W`` bytes of it (sf_knee_lifetime_clst_probe.c:613, 1999-2001), so the
    per-core windows are ``slice_bytes`` apart and never move as W sweeps.
    With ``slice_bytes`` = 4228 KiB and the set-index period 128 KiB,
    ``4329472 mod 131072 = 4096``, i.e. **each core's window starts exactly 64
    set indices after the previous core's**.  That staggering is a property of
    the ladder constants; it is why the per-set-index load is nearly flat and
    why the plan's Binomial(N, 1/2048) is the wrong prior.
    """
    n_lines = geo.ws_bytes_per_core // LINE_BYTES
    counts = np.zeros(geo.n_sets, dtype=np.int64)
    for p in range(geo.n_cores):
        base_line = (geo.pa_base + p * geo.slice_bytes) // LINE_BYTES
        first = base_line % geo.n_sets
        full, rem = divmod(n_lines, geo.n_sets)
        counts += full
        if rem:
            idx = (first + np.arange(rem)) % geo.n_sets
            np.add.at(counts, idx, 1)
    return counts


def k_distribution(geo: "Geometry", model: str = "exact_layout",
                   hash_dispersion: float = 1.0, cv: float = 0.0,
                   kmax: int | None = None,
                   rng: np.random.Generator | None = None,
                   n_draw: int = 400_000,
                   ) -> tuple[np.ndarray, np.ndarray]:
    """Return ``(k_values, probability)`` over (CHA, set) pairs.

    The probabilities are over *pairs that hold a victim line*.  The victim
    window is 256 KiB contiguous, so it covers every set index exactly twice
    and is spread over CHAs by the same unreversed hash; the victim adds at
    most one entry, so the conditional distribution of the pressure count is
    the unconditional one and no reweighting is needed.
    """
    rng = rng or np.random.default_rng(0)
    lam = geo.mean_k
    if kmax is None:
        kmax = int(lam + 14 * max(np.sqrt(lam), 1.0)) + 10
    ks = np.arange(0, kmax + 1)

    if model in ("poisson", "binomial"):
        # The plan's prior: every line picks its (CHA, set) pair independently.
        from math import lgamma, log
        n = int(round(geo.lines_per_cha))
        p = 1.0 / geo.n_sets
        logp = np.array([lgamma(n + 1) - lgamma(kk + 1) - lgamma(n - kk + 1)
                         + kk * log(p) + (n - kk) * log(1 - p) for kk in ks])
        pmf = np.exp(logp - logp.max())
        pmf /= pmf.sum()
        return ks, pmf

    if model == "exact_uniform":
        lo, hi = int(np.floor(lam)), int(np.ceil(lam))
        pmf = np.zeros_like(ks, dtype=float)
        if lo == hi:
            pmf[lo] = 1.0
        else:
            pmf[hi] = lam - lo
            pmf[lo] = hi - lam
        return ks, pmf

    if model == "exact_layout":
        # Exact per-set-index counts, then split over CHAs by a hash whose
        # dispersion is the one free parameter (0 = perfectly balanced hash,
        # 1 = the hash is an independent uniform draw per line).
        n_s = set_index_counts(geo)
        reps = max(int(np.ceil(n_draw / (geo.n_sets * geo.n_cha))), 1)
        base = np.repeat(n_s, geo.n_cha * reps).astype(np.float64)
        mean = base / geo.n_cha
        if hash_dispersion <= 0.0:
            draw = mean
        else:
            rand = rng.binomial(np.repeat(n_s, geo.n_cha * reps),
                                1.0 / geo.n_cha).astype(np.float64)
            draw = mean + hash_dispersion * (rand - mean)
        if cv > 0.0:
            # optional extra per-CHA load imbalance on top of the hash
            f = rng.lognormal(-0.5 * np.log(1 + cv * cv),
                              np.sqrt(np.log(1 + cv * cv)), size=draw.size)
            draw = draw * f
        lo = np.floor(draw)
        draw = (lo + (rng.random(draw.size) < (draw - lo))).astype(np.int64)
        draw = np.clip(draw, 0, kmax)
        pmf = np.bincount(draw, minlength=kmax + 1).astype(float)
        pmf /= pmf.sum()
        return ks, pmf

    if model == "imbalanced":
        return k_distribution(geo, "exact_layout", hash_dispersion=0.0, cv=cv,
                              kmax=kmax, rng=rng, n_draw=n_draw)

    raise KeyError(f"unknown k-distribution model {model!r}")


def summarize(geo: Geometry, model: str = "exact_layout", **kw) -> dict:
    ks, pmf = k_distribution(geo, model, **kw)
    mean = float((ks * pmf).sum())
    var = float((ks * ks * pmf).sum() - mean * mean)
    return {
        "model": model,
        "mean_k": mean,
        "sd_k": float(np.sqrt(max(var, 0.0))),
        "p_k_ge_24": float(pmf[24:].sum()),
        "p_k_ge_23": float(pmf[23:].sum()),
        "mb_per_cha": geo.mb_per_cha,
    }
