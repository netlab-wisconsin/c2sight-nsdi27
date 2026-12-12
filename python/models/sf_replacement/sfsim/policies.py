"""Replacement policies for the local-SF set simulator.

Every policy is implemented **vectorised over an ensemble of independent sets**.
The ensemble is a set of NumPy arrays of shape ``(N, L)`` where ``N`` is the
number of simulated directory sets and ``L`` is the number of distinct lines
that map to the set (pressure lines + the victim).  ``present[n, l]`` says
whether line ``l`` currently owns a way in set ``n``; ``meta[n, l]`` is that
entry's per-policy replacement state and is only meaningful where
``present`` is true.

A policy therefore only has to answer three questions:

* ``on_insert``  -- what replacement state does a freshly allocated entry get?
* ``on_hit``     -- how does a re-lookup change that state?
* ``choose``     -- which present entry is evicted when the set is full?

Every ``choose`` returns one line index per set, for the subset of sets that
are actually evicting this step.

The ``agent`` argument that ``on_insert`` receives is 0 for a host/core-owned
entry and 1 for the CXL-device-owned entry.  Only :class:`AgentPriority`
wrappers read it; every other policy is agent-blind by construction, which is
the point -- the plan (doc/opened_issues/sf_replacement_policy_model.md §3.4)
asks whether a *state-free, agent-free* policy can reproduce the measurements
before any device-specific term is allowed in.

Reference for the RRIP family: Jaleel et al., "High Performance Cache
Replacement Using Re-Reference Interval Prediction (RRIP)", ISCA 2010.
"""

from __future__ import annotations

import numpy as np

BIG = np.int64(1) << 40


def _argmin_present(meta: np.ndarray, present: np.ndarray) -> np.ndarray:
    """argmin of ``meta`` restricted to present entries, per row."""
    masked = np.where(present, meta, BIG)
    return masked.argmin(axis=1)


def _argmax_present(meta: np.ndarray, present: np.ndarray) -> np.ndarray:
    """argmax of ``meta`` restricted to present entries, per row."""
    masked = np.where(present, meta, -BIG)
    return masked.argmax(axis=1)


def _sample_present(present: np.ndarray, rng: np.random.Generator) -> np.ndarray:
    """Uniformly sample one present line per row (Gumbel-max on a flat score)."""
    g = rng.random(present.shape)
    return np.where(present, g, -1.0).argmax(axis=1)


def _sample_weighted(logw: np.ndarray, present: np.ndarray,
                     rng: np.random.Generator) -> np.ndarray:
    """Sample one present line per row with weight ``exp(logw)`` (Gumbel-max)."""
    u = rng.random(logw.shape)
    gumbel = -np.log(-np.log(np.clip(u, 1e-300, 1.0)))
    score = np.where(present, logw + gumbel, -np.inf)
    return score.argmax(axis=1)


class Policy:
    """Base class.  ``name`` is what shows up in the results table."""

    name = "base"
    #: does ``on_hit`` need to run?  (False lets the driver skip a whole
    #: scatter per hit step -- FIFO and Random never look at hits.)
    uses_hits = True

    def __init__(self, rng: np.random.Generator, **params):
        self.rng = rng
        self.params = params

    # -- hooks ------------------------------------------------------------
    def on_insert(self, meta, rows, line, now, agent):
        raise NotImplementedError

    def on_hit(self, meta, rows, line, now):
        pass

    def choose(self, meta, present, rows, now):
        raise NotImplementedError

    def describe(self) -> str:
        if not self.params:
            return self.name
        kv = ",".join(f"{k}={v}" for k, v in sorted(self.params.items()))
        return f"{self.name}({kv})"


# ---------------------------------------------------------------------------
# 1. LRU -- meta is the step index of the last CHA-visible touch.
# ---------------------------------------------------------------------------
class LRU(Policy):
    name = "lru"

    def on_insert(self, meta, rows, line, now, agent):
        meta[rows, line] = now

    def on_hit(self, meta, rows, line, now):
        meta[rows, line] = now

    def choose(self, meta, present, rows, now):
        return _argmin_present(meta[rows], present[rows])


# ---------------------------------------------------------------------------
# 2. FIFO -- meta is the step index of insertion; hits do nothing.
# ---------------------------------------------------------------------------
class FIFO(Policy):
    name = "fifo"
    uses_hits = False

    def on_insert(self, meta, rows, line, now, agent):
        meta[rows, line] = now

    def choose(self, meta, present, rows, now):
        return _argmin_present(meta[rows], present[rows])


# ---------------------------------------------------------------------------
# 3. Random -- no state at all.  The null control: recency ratio must be 1.
# ---------------------------------------------------------------------------
class Random(Policy):
    name = "random"
    uses_hits = False

    def on_insert(self, meta, rows, line, now, agent):
        meta[rows, line] = 0

    def choose(self, meta, present, rows, now):
        return _sample_present(present[rows], self.rng)


# ---------------------------------------------------------------------------
# 4. NRU / clock -- 1 reference bit.  meta in {0, 1}.
#    Victim: a random entry among those with ref == 0; if every present entry
#    has ref == 1, clear them all and pick randomly.
# ---------------------------------------------------------------------------
class NRU(Policy):
    name = "nru"

    def __init__(self, rng, insert_ref=0, **params):
        super().__init__(rng, insert_ref=insert_ref, **params)
        self.insert_ref = int(insert_ref)

    def on_insert(self, meta, rows, line, now, agent):
        meta[rows, line] = self.insert_ref

    def on_hit(self, meta, rows, line, now):
        meta[rows, line] = 1

    def choose(self, meta, present, rows, now):
        m = meta[rows]
        p = present[rows]
        cand = p & (m == 0)
        none = ~cand.any(axis=1)
        if none.any():
            # global clear of the reference bits in those sets, then all
            # present entries become candidates.
            sub = rows[none]
            meta[sub] = np.where(present[sub], 0, meta[sub])
            cand[none] = p[none]
        return _sample_present(cand, self.rng)


# ---------------------------------------------------------------------------
# 5/6/7. RRIP family.  meta is the RRPV in [0, 2**M - 1].
#    victim = an entry at RRPV_max; if none, add (RRPV_max - max_present) to
#    every present entry and retry.  Implemented in closed form: find the
#    present entry with the largest RRPV, bump every present entry by the
#    deficit, and evict it.  That is exactly SRRIP-HP's aging loop.
# ---------------------------------------------------------------------------
class RRIP(Policy):
    """SRRIP / BRRIP / DRRIP, selected by ``bimodal``.

    ``m``        : RRPV width in bits (default 2 -> RRPV in 0..3)
    ``insert``   : insertion RRPV for the "long" (SRRIP) policy.  Default
                   2**m - 2, i.e. 2 for m=2.
    ``bimodal``  : probability of using the *distant* insertion RRPV
                   (2**m - 1) instead.  0 = SRRIP, 1-1/32 = BRRIP,
                   anything between = a static DRRIP mixture.
    ``hit_rrpv`` : RRPV written on a hit.  0 = hit-priority (HP).
    """

    name = "rrip"

    def __init__(self, rng, m=2, insert=None, bimodal=0.0, hit_rrpv=0, **params):
        self.m = int(m)
        self.rrpv_max = (1 << self.m) - 1
        self.insert_near = self.rrpv_max - 1 if insert is None else int(insert)
        self.bimodal = float(bimodal)
        self.hit_rrpv = int(hit_rrpv)
        super().__init__(rng, m=self.m, insert=self.insert_near,
                         bimodal=self.bimodal, hit_rrpv=self.hit_rrpv, **params)

    def on_insert(self, meta, rows, line, now, agent):
        if self.bimodal <= 0.0:
            meta[rows, line] = self.insert_near
        else:
            distant = self.rng.random(rows.shape[0]) < self.bimodal
            meta[rows, line] = np.where(distant, self.rrpv_max, self.insert_near)

    def on_hit(self, meta, rows, line, now):
        meta[rows, line] = self.hit_rrpv

    def choose(self, meta, present, rows, now):
        m = meta[rows]
        p = present[rows]
        masked = np.where(p, m, -1)
        vict = masked.argmax(axis=1)
        top = masked.max(axis=1)
        deficit = (self.rrpv_max - top).astype(meta.dtype)
        if np.any(deficit > 0):
            add = np.where(p, deficit[:, None], 0).astype(meta.dtype)
            meta[rows] = np.minimum(m + add, self.rrpv_max)
        return vict


# ---------------------------------------------------------------------------
# 8. Random with an age bias.  Two parameterisations, both supported:
#      mode="power" : weight  proportional to (age + 1) ** alpha
#      mode="exp"   : weight  proportional to exp(alpha * age / age_scale)
#    alpha = 0 degenerates to plain Random; alpha -> inf degenerates to LRU.
# ---------------------------------------------------------------------------
class AgeBiasedRandom(Policy):
    name = "agerand"

    def __init__(self, rng, alpha=1.0, mode="power", age_scale=1.0, **params):
        self.alpha = float(alpha)
        self.mode = str(mode)
        self.age_scale = float(age_scale)
        super().__init__(rng, alpha=self.alpha, mode=self.mode,
                         age_scale=self.age_scale, **params)

    def on_insert(self, meta, rows, line, now, agent):
        meta[rows, line] = now

    def on_hit(self, meta, rows, line, now):
        meta[rows, line] = now

    def choose(self, meta, present, rows, now):
        age = (now - meta[rows]).astype(np.float64)
        np.maximum(age, 0.0, out=age)
        if self.mode == "power":
            logw = self.alpha * np.log1p(age)
        else:
            logw = self.alpha * age / max(self.age_scale, 1e-12)
        return _sample_weighted(logw, present[rows], self.rng)


# ---------------------------------------------------------------------------
# 9. Segmented / protected LRU.  meta packs (segment, timestamp):
#      meta = 2 * timestamp + protected_bit
#    Insertion goes into the probationary segment; a hit promotes into the
#    protected segment, evicting the protected segment's LRU back to
#    probationary when it is over its quota ``p_ways``.
#    Victim: probationary LRU if any, else protected LRU.
# ---------------------------------------------------------------------------
class SegmentedLRU(Policy):
    name = "seglru"

    def __init__(self, rng, p_ways=12, **params):
        self.p_ways = int(p_ways)
        super().__init__(rng, p_ways=self.p_ways, **params)

    def on_insert(self, meta, rows, line, now, agent):
        meta[rows, line] = 2 * now  # probationary (bit0 = 0)

    def on_hit(self, meta, rows, line, now):
        meta[rows, line] = 2 * now + 1  # protected (bit0 = 1)

    def choose(self, meta, present, rows, now):
        m = meta[rows]
        p = present[rows]
        prot = p & ((m & 1) == 1)
        nprot = prot.sum(axis=1)
        # Demote the protected LRU where the protected segment is over quota.
        over = nprot > self.p_ways
        if over.any():
            sub = np.nonzero(over)[0]
            lru_prot = _argmin_present(m[sub], prot[sub])
            meta[rows[sub], lru_prot] &= ~np.int64(1)
            m = meta[rows]
            p = present[rows]
            prot = p & ((m & 1) == 1)
        prob = p & ~prot
        has_prob = prob.any(axis=1)
        cand = np.where(has_prob[:, None], prob, p)
        return _argmin_present(m, cand)


# ---------------------------------------------------------------------------
# 10. Per-agent insertion priority, as a wrapper around any base policy.
#     ``device_penalty`` shifts the DEVICE entry's insertion state toward the
#     evict-next end.  For RRIP that is an RRPV offset; for the recency
#     policies it is an age offset in steps (a device entry is inserted as if
#     it were already ``device_penalty`` steps old).  ``device_hit_penalty``
#     does the same on a re-lookup, which is what distinguishes "the device is
#     inserted badly" from "the device is never promoted".
# ---------------------------------------------------------------------------
class AgentPriority(Policy):
    name = "agentprio"

    def __init__(self, rng, base: Policy, device_penalty=0.0,
                 device_hit_penalty=None, **params):
        self.base = base
        self.device_penalty = float(device_penalty)
        self.device_hit_penalty = (self.device_penalty
                                   if device_hit_penalty is None
                                   else float(device_hit_penalty))
        self.uses_hits = base.uses_hits or self.device_hit_penalty != 0.0
        super().__init__(rng, base=base.describe(),
                         device_penalty=self.device_penalty,
                         device_hit_penalty=self.device_hit_penalty, **params)
        self.name = f"agentprio[{base.name}]"

    def _shift(self, meta, rows, line, penalty):
        if penalty == 0.0:
            return
        if isinstance(self.base, RRIP):
            v = meta[rows, line] + int(round(penalty))
            meta[rows, line] = np.minimum(v, self.base.rrpv_max)
        elif isinstance(self.base, NRU):
            meta[rows, line] = 0
        elif isinstance(self.base, SegmentedLRU):
            meta[rows, line] = meta[rows, line] - 2 * int(round(penalty))
        else:  # LRU / FIFO / AgeBiasedRandom: age it artificially
            meta[rows, line] = meta[rows, line] - int(round(penalty))

    def on_insert(self, meta, rows, line, now, agent):
        self.base.on_insert(meta, rows, line, now, agent)
        if agent == 1:
            self._shift(meta, rows, line, self.device_penalty)

    def on_hit(self, meta, rows, line, now):
        self.base.on_hit(meta, rows, line, now)

    def on_hit_agent(self, meta, rows, line, now, agent):
        self.base.on_hit(meta, rows, line, now)
        if agent == 1:
            self._shift(meta, rows, line, self.device_hit_penalty)

    def choose(self, meta, present, rows, now):
        return self.base.choose(meta, present, rows, now)

    def describe(self) -> str:
        return (f"agentprio[{self.base.describe()}]"
                f"(dev_ins={self.device_penalty:g},"
                f"dev_hit={self.device_hit_penalty:g})")


REGISTRY = {
    "lru": LRU,
    "fifo": FIFO,
    "random": Random,
    "nru": NRU,
    "rrip": RRIP,
    "agerand": AgeBiasedRandom,
    "seglru": SegmentedLRU,
}


def make(name: str, rng: np.random.Generator, **params) -> Policy:
    """Build a policy by name.  ``srrip`` / ``brrip`` are RRIP presets."""
    if name == "srrip":
        return RRIP(rng, bimodal=0.0, **params)
    if name == "brrip":
        params.setdefault("bimodal", 1.0 - 1.0 / 32.0)
        return RRIP(rng, **params)
    if name == "drrip":
        params.setdefault("bimodal", 0.5)
        return RRIP(rng, **params)
    if name not in REGISTRY:
        raise KeyError(f"unknown policy {name!r}; have {sorted(REGISTRY)}"
                       " plus srrip/brrip/drrip")
    return REGISTRY[name](rng, **params)
