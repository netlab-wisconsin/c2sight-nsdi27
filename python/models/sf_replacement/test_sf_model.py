#!/usr/bin/env python3
"""Offline tests for the SF replacement-policy model.

File:        python/models/sf_replacement/test_sf_model.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
  No hardware, no root, no FPGA.  Collected automatically by `make check`
  (`python3 -m pytest python -q`), which runs with no PYTHONPATH, so this file
  inserts its own directory on sys.path.

  The model is pure computation, so these tests ARE its correctness gate.  The
  two that matter most are the ones the verdict leans on:
    * random replacement must give a stale-vs-refreshed ratio of 1 (the parent
      document's §4.4.1 exclusion argument is exactly this claim), and
    * a set whose contents fit in its ways must never evict, so any predicted
      eviction traces to over-subscription and not to a simulator artefact.
Usage:
  python3 -m pytest python/models/sf_replacement/test_sf_model.py -q
"""

from __future__ import annotations

import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import numpy as np  # noqa: E402

from sfsim.geometry import Geometry, k_distribution, set_index_counts  # noqa: E402
from sfsim.setsim import SetSpec, VictimMode, simulate  # noqa: E402
from sfsim.model import Rung, T_REFRESH_S  # noqa: E402

RUNG_3_00 = dict(ways=24, q=0.9822, t_cycle_s=224.4e-6)


# ---------------------------------------------------------------------------
# geometry
# ---------------------------------------------------------------------------
def test_mb_per_cha_matches_the_measured_ladder():
    """W x 31/32 must land on the exact 0.25 MiB rungs the probe was run at."""
    for ws, want in ((2437120, 2.25), (2707456, 2.50),
                     (2977792, 2.75), (3248128, 3.00)):
        got = Geometry(ws_bytes_per_core=ws).mb_per_cha
        assert abs(got - want) < 0.01, (ws, got, want)


def test_mean_k_is_eight_ways_per_mb():
    """The x axis is also the occupancy axis: 24 ways at 3.00 MiB/CHA."""
    for ws in (2437120, 2707456, 2977792, 3248128):
        g = Geometry(ws_bytes_per_core=ws)
        assert abs(g.mean_k - 8.0 * g.mb_per_cha) < 0.02


def test_set_index_counts_are_near_deterministic_and_total_correctly():
    g = Geometry(ws_bytes_per_core=3248128)
    n = set_index_counts(g)
    assert n.sum() == g.pressure_lines
    assert n.max() - n.min() <= 1        # the 64-set stagger keeps it flat
    assert abs(n.mean() / g.n_cha - g.mean_k) < 1e-9


def test_hash_dispersion_one_reproduces_the_plans_binomial():
    """dispersion = 1 must recover Binomial(N, 1/2048), sd ~ sqrt(mean)."""
    g = Geometry(ws_bytes_per_core=3248128)
    ks, pmf = k_distribution(g, "exact_layout", hash_dispersion=1.0,
                             rng=np.random.default_rng(1))
    mean = float((ks * pmf).sum())
    sd = math.sqrt(float((ks * ks * pmf).sum() - mean * mean))
    assert abs(mean - 24.0) < 0.2
    assert abs(sd - math.sqrt(24.0)) < 0.6


def test_hash_dispersion_zero_is_deterministic():
    g = Geometry(ws_bytes_per_core=3248128)
    ks, pmf = k_distribution(g, "exact_layout", hash_dispersion=0.0,
                             rng=np.random.default_rng(1))
    mean = float((ks * pmf).sum())
    sd = math.sqrt(float((ks * ks * pmf).sum() - mean * mean))
    assert sd < 0.3, sd
    assert abs(mean - 24.0) < 0.2


# ---------------------------------------------------------------------------
# the set simulator
# ---------------------------------------------------------------------------
def test_a_set_that_fits_never_evicts():
    """k + 1 <= ways with no releases: the victim is immortal, by arithmetic."""
    spec = SetSpec(k=20, victim=VictimMode.STALE, notify_prob=0.0, **RUNG_3_00)
    res = simulate(spec, 64, 0.05, "random", {}, np.random.default_rng(0))
    assert res.evictions == 0
    assert res.dead_frac == 0.0


def test_over_subscribed_set_kills_the_stale_victim():
    spec = SetSpec(k=26, victim=VictimMode.STALE, notify_prob=0.0, **RUNG_3_00)
    res = simulate(spec, 64, 0.05, "random", {}, np.random.default_rng(0))
    assert res.evictions > 0
    assert res.dead_frac > 0.9


def test_lru_kills_a_stale_victim_faster_than_random():
    """A stale entry sits at the LRU position, so LRU must find it first."""
    out = {}
    for pol in ("lru", "random"):
        spec = SetSpec(k=25, victim=VictimMode.STALE, notify_prob=0.0,
                       **RUNG_3_00)
        res = simulate(spec, 128, 0.002, pol, {}, np.random.default_rng(3),
                       stop_when_all_dead=False)
        out[pol] = res.dead_frac
    assert out["lru"] >= out["random"], out


def test_random_replacement_has_no_recency_memory():
    """The plan's §4.4.1 exclusion rests on this: under random replacement a
    never-re-referenced entry and a re-referenced one must die at the same
    rate.  ``SF_REFRESHED`` is the arm that DOES re-reference."""
    rates = {}
    for mode in (VictimMode.REINSTALLED, VictimMode.SF_REFRESHED):
        spec = SetSpec(k=27, victim=mode, notify_prob=0.0,
                       t_refresh_s=T_REFRESH_S, **RUNG_3_00)
        res = simulate(spec, 96, 0.02, "random", {}, np.random.default_rng(5))
        rates[mode] = res.victim_evict_rate
    ratio = rates[VictimMode.REINSTALLED] / max(
        rates[VictimMode.SF_REFRESHED], 1e-12)
    assert 0.5 < ratio < 2.0, rates


def test_lru_does_protect_a_refreshed_entry():
    """The same comparison under LRU must NOT be 1 -- otherwise the test above
    is measuring nothing."""
    rates = {}
    for mode in (VictimMode.REINSTALLED, VictimMode.SF_REFRESHED):
        spec = SetSpec(k=27, victim=mode, notify_prob=0.0,
                       t_refresh_s=T_REFRESH_S, **RUNG_3_00)
        res = simulate(spec, 96, 0.02, "lru", {}, np.random.default_rng(5))
        rates[mode] = res.victim_evict_rate
    assert rates[VictimMode.SF_REFRESHED] < rates[VictimMode.REINSTALLED]


def test_release_probability_monotonically_suppresses_evictions():
    """rho is the model's one free parameter; it must act in one direction."""
    prev = None
    for rho in (0.0, 0.2, 0.4, 0.6):
        spec = SetSpec(k=27, victim=VictimMode.NONE, notify_prob=rho,
                       **RUNG_3_00)
        res = simulate(spec, 64, 0.01, "random", {}, np.random.default_rng(7))
        r = res.evict_rate_per_set
        if prev is not None:
            assert r <= prev * 1.05, (rho, r, prev)
        prev = r


def test_two_level_only_kills_on_a_td_conflict():
    """ED=24, TD=0 would be a single level; ED=9/TD=15 must still need the set
    to be over-subscribed in TOTAL before anything dies."""
    spec = SetSpec(k=20, ed_ways=9, victim=VictimMode.STALE, notify_prob=0.0,
                   **RUNG_3_00)
    res = simulate(spec, 64, 0.05, "random", {}, np.random.default_rng(0))
    assert res.evictions == 0
    spec = SetSpec(k=28, ed_ways=9, victim=VictimMode.STALE, notify_prob=0.0,
                   **RUNG_3_00)
    res = simulate(spec, 64, 0.05, "random", {}, np.random.default_rng(0))
    assert res.evictions > 0


def test_every_policy_runs_and_conserves_occupancy():
    for pol, params in (("lru", {}), ("fifo", {}), ("random", {}),
                        ("nru", {}), ("srrip", {}), ("brrip", {}),
                        ("agerand", {"alpha": 2.0}), ("seglru", {"p_ways": 12})):
        spec = SetSpec(k=26, victim=VictimMode.STALE, notify_prob=0.1,
                       **RUNG_3_00)
        res = simulate(spec, 32, 0.004, pol, params, np.random.default_rng(11))
        assert res.lookups > 0, pol
        assert 0.0 <= res.dead_frac <= 1.0, pol
        assert res.evictions <= res.misses, pol


# ---------------------------------------------------------------------------
# detector transfer functions
# ---------------------------------------------------------------------------
def test_rung_derives_t_cycle_from_measured_bandwidth():
    r = Rung(mb_per_cha=3.00, ws_bytes_per_core=3248128, host_gib_s=417.88,
             q=0.98)
    assert abs(r.t_cycle_s * 1e6 - 224.4) < 1.0


def test_hazard_inverts_the_drop():
    from run_model import hazard
    for drop in (0.05, 0.325, 0.709, 0.754):
        h = hazard(drop, 5.0)
        assert abs((1 - math.exp(-h * 5.0)) - drop) < 1e-9


def test_hazard_is_censored_not_infinite_at_full_drop():
    from run_model import hazard
    h = hazard(1.0, 5.0, n_lines=4096)
    assert math.isfinite(h)
    assert 1.5 < h < 2.0     # ln(8192)/5 = 1.80


# ---------------------------------------------------------------------------
# the hazard shortcut must agree with the thing it replaces
# ---------------------------------------------------------------------------
def test_hazard_shortcut_matches_the_direct_first_passage():
    """kill_at() measures a stationary hazard over a short window and applies
    1 - exp(-h T).  exact_kill_at() watches the real 5 s first passage.  If
    these disagree, every drop curve in the run is wrong."""
    from sfsim.fit import PolicyCfg, Tables
    from sfsim.model import Rung
    rungs = [Rung(mb_per_cha=3.00, ws_bytes_per_core=3248128,
                  host_gib_s=417.88, q=0.9822)]
    for pol in ("random", "lru"):
        tab = Tables(PolicyCfg(name=pol, rho=0.5, ways=24), rungs, n_sets=48,
                     hazard_window_s=0.02, exposure_s=5.0, kmax=30)
        for k in (25, 26):
            fast = tab.kill_at(0, k, False)
            slow = tab.exact_kill_at(0, k, False)
            assert abs(fast - slow) < 0.12, (pol, k, fast, slow)


def test_immortal_victim_is_never_removed():
    """The IMMORTAL arm counts the events but must leave occupancy alone, or
    the hazard it measures is not stationary."""
    spec = SetSpec(k=26, victim=VictimMode.IMMORTAL, notify_prob=0.0,
                   **RUNG_3_00)
    res = simulate(spec, 32, 0.01, "lru", {}, np.random.default_rng(2))
    assert res.victim_evictions > 0
    # under LRU a stale victim is picked on essentially every eviction
    assert res.victim_evictions >= 0.5 * res.evictions
