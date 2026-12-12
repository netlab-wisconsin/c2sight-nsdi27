"""Two-tenant contention model for one CHA's directory slice.

WHAT THIS IS FOR.  Two experiments in this project measure "when does the host
directory start dropping the lines it tracks", and they disagree: the passive
one-shot victim dies at ~3.25 MB/CHA, the device's closed-loop hit rate does not
move until ~3.5 and does not wall out until ~3.9.  This module says why, with no
free parameters, by writing down the ONE physical quantity both experiments see
and the TWO different transfer functions they see it through.

THE ONE QUANTITY.  ``e`` = the per-entry eviction hazard, in 1/s: the rate at
which the directory drops any one entry it is currently holding.  Under random
replacement over a full structure of ``C`` entries fed by a total allocation
rate ``Lambda``, ``e = Lambda / C``.  Everything below is a function of ``e``.

THE TWO TRANSFER FUNCTIONS.

* **Passive detector** (``a1``, and the one-shot probe).  Seed one line, apply
  pressure for ``T_exposure`` seconds, then look.  A dropped line stays dropped,
  so the detector integrates over the whole window::

      drop = 1 - exp(-e * T_exposure)

  With ``T_exposure`` = 5 s it reports half its lines dead at ``e`` = ln2/5 =
  0.139 /s.

* **Self-healing detector** (``host_ws_knee``).  The device walks its own
  ``n_lines`` window in a loop.  A line the host dropped is re-fetched the next
  time the loop reaches it, so the damage is repaired every loop period and the
  detector can only ever report the *instantaneous* miss fraction::

      f = 1 - exp(-e * T_loop(f))

  ``T_loop`` itself depends on ``f`` — a hit costs ``t_hit``, a miss costs
  ``t_hit + dt_miss`` — so this is a fixed point, and the dependence is positive
  feedback (more misses -> slower loop -> longer exposure per line -> more
  misses).  Because ``T_loop`` is ~0.5 ms against the passive detector's 5 s,
  this detector is ~10 000x less sensitive to the same ``e``.

That ratio, and nothing else, is the disagreement.  ``e`` is steep enough in the
working set (measured: ~x1400 per 0.25 MB/CHA) that 10 000x of sensitivity costs
well under one rung on the x axis.

WHAT "CONTENTION" ADDS.  The device is not purely a victim: every line it
re-fetches is an allocation into the same structure, so it takes capacity back.
:func:`contest` quantifies that — occupancy share, allocation share, and how
much of the structure the device would have to hold before it mattered.  On the
measured configuration the answer is that it does not: see the module's driver
output.  The framing is still worth carrying because the shares scale linearly
with the device's cached footprint, and this device was configured with a
256 KiB window.

NOTHING HERE FITS ANYTHING.  ``e`` is inverted out of each experiment's own
measurement through its own transfer function; the only cross-experiment knob is
a single x-offset, reported rather than absorbed (the two runs used different
pressure-buffer layouts, worth ~0.4 MB/CHA on its own -- parent doc 4.5).
"""

from __future__ import annotations

import math
from dataclasses import dataclass

# ---------------------------------------------------------------------------
# Structure geometry.  Values from local_sf_capacity_cross_rig.md section 3.
# ---------------------------------------------------------------------------

WAYS = 24
SETS = 2048
N_CHA = 32
LINE_BYTES = 64

#: Entries in one CHA's directory slice.  24 x 2048 = 49152 = 3.0 MB of tracked
#: data.  Whether the 24 is ED alone or ED+TD is a modelling choice inherited
#: from [Y19] -- see ed_td_two_trackers.md section 7.  The 3.0 MB is measured.
C_ENTRIES = WAYS * SETS


def lines_per_cha(mb_per_cha: float) -> float:
    """Directory entries a working set of @mb_per_cha occupies in one CHA."""
    return mb_per_cha * (1 << 20) / LINE_BYTES


# ---------------------------------------------------------------------------
# Detector A: the passive, integrating one-shot probe.
# ---------------------------------------------------------------------------


def passive_drop(e_hz: float, t_exposure_s: float) -> float:
    """Fraction of never-re-touched victims lost after @t_exposure_s."""
    if e_hz <= 0:
        return 0.0
    return -math.expm1(-e_hz * t_exposure_s)


def passive_invert(drop: float, t_exposure_s: float, n_victims: int) -> float | None:
    """Hazard implied by a measured one-shot @drop.

    Returns ``None`` when the detector is saturated -- a drop of exactly 1.0 on
    @n_victims lines only bounds the hazard from below, and the caller must
    treat it as a floor (``saturation_floor``) rather than a value.
    """
    if drop <= 0.0:
        return 0.0
    if drop >= 1.0 - 1.0 / n_victims:
        return None
    return -math.log1p(-drop) / t_exposure_s


def saturation_floor(t_exposure_s: float, n_victims: int) -> float:
    """Smallest hazard consistent with "every one of @n_victims died"."""
    return math.log(n_victims) / t_exposure_s


# ---------------------------------------------------------------------------
# Detector B: the self-healing device loop.
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class DeviceLoop:
    """The device's cyclic re-read of its own window.

    n_lines:    lines in the device's window (4096 for a 256 KiB window)
    t_hit_s:    seconds per op when the line is still in the device cache
    dt_miss_s:  extra seconds when it is not (host round trip)
    """

    n_lines: int = 4096
    t_hit_s: float = 120e-9
    dt_miss_s: float = 417e-9

    def loop_period_s(self, miss_frac: float) -> float:
        return self.n_lines * (self.t_hit_s + miss_frac * self.dt_miss_s)

    def latency_ns(self, miss_frac: float) -> float:
        return (self.t_hit_s + miss_frac * self.dt_miss_s) * 1e9

    def miss_frac(self, e_hz: float, tol: float = 1e-14, iters: int = 200) -> float:
        """Solve ``f = 1 - exp(-e * T_loop(f))`` for the miss fraction.

        Fixed-point iteration from ``f = 0``.  The map is monotone increasing and
        bounded in [0, 1], so it converges from below; ``iters`` is a guard, not
        a tuning knob.
        """
        if e_hz <= 0:
            return 0.0
        f = 0.0
        for _ in range(iters):
            nxt = -math.expm1(-e_hz * self.loop_period_s(f))
            if abs(nxt - f) < tol:
                return nxt
            f = nxt
        return f

    def miss_frac_no_feedback(self, e_hz: float) -> float:
        """The same reading with the loop period frozen at its all-hit value.

        The difference against :meth:`miss_frac` is the size of the loop-slowdown
        feedback, which is the only feedback internal to this detector.
        """
        if e_hz <= 0:
            return 0.0
        return -math.expm1(-e_hz * self.loop_period_s(0.0))

    def invert(self, miss_frac: float) -> float | None:
        """Hazard implied by a measured miss fraction.  ``None`` if saturated."""
        if miss_frac <= 0.0:
            return 0.0
        if miss_frac >= 1.0:
            return None
        return -math.log1p(-miss_frac) / self.loop_period_s(miss_frac)

    def threshold_hazard(self, miss_frac: float) -> float | None:
        """Hazard at which this detector reads @miss_frac.  Alias of invert."""
        return self.invert(miss_frac)


# ---------------------------------------------------------------------------
# The contest: who actually occupies the structure, and who churns it.
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Contest:
    mb_per_cha: float
    e_hz: float
    device_miss_frac: float
    #: total allocations/s into one CHA's slice, = e * C under random replacement
    total_alloc_hz: float
    #: the device's own contribution to that
    device_alloc_hz: float
    #: entries the device holds, out of C_ENTRIES
    device_entries: float
    host_entries: float

    @property
    def device_capacity_share(self) -> float:
        return self.device_entries / C_ENTRIES

    @property
    def device_alloc_share(self) -> float:
        if self.total_alloc_hz <= 0:
            return 0.0
        return self.device_alloc_hz / self.total_alloc_hz

    @property
    def host_demand_ratio(self) -> float:
        """Host entries wanted per entry available.  >1 means over capacity."""
        return self.host_entries / C_ENTRIES


def contest(
    mb_per_cha: float,
    e_hz: float,
    loop: DeviceLoop,
    n_cha: int = N_CHA,
) -> Contest:
    """Book-keep the two tenants at one working-set point.

    The device's allocation rate is its *miss* rate: a re-read that hits in the
    device's own cache never reaches the host, so it is not an allocation and
    does not refresh anything (sf_replacement_policy_model.md section 7.5).
    """
    f = loop.miss_frac(e_hz)
    dev_entries_per_cha = loop.n_lines / n_cha
    t_loop = loop.loop_period_s(f)
    device_alloc_hz = dev_entries_per_cha * f / t_loop if t_loop > 0 else 0.0
    return Contest(
        mb_per_cha=mb_per_cha,
        e_hz=e_hz,
        device_miss_frac=f,
        total_alloc_hz=e_hz * C_ENTRIES,
        device_alloc_hz=device_alloc_hz,
        device_entries=dev_entries_per_cha,
        host_entries=lines_per_cha(mb_per_cha),
    )


def footprint_for_share(share: float, n_cha: int = N_CHA) -> float:
    """Device cached footprint, in MB, needed to occupy @share of the directory.

    The whole socket's directory is ``n_cha`` x 3.0 MB, so this is linear and is
    the answer to "when would the device's own occupancy start to matter".
    """
    return share * n_cha * C_ENTRIES * LINE_BYTES / (1 << 20)
