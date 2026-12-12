"""Ensemble simulator for ONE local-SF directory set.

The model
========

One CHA owns 2048 directory sets of ``ways`` entries each (24 x 2048 x 64 B =
3.00 MB/CHA, doc/opened_issues/local_sf_capacity_cross_rig.md §3).  A set is
completely described by:

* ``k``  -- how many distinct *pressure* lines map to it.  Each of the 31
  pressure cores cyclically re-reads its own private working set, so a line
  that maps to this set is re-touched once per ``t_cycle``.  Because a single
  core contributes well under one line per (CHA, set) pair, the k lines belong
  to ~k different cores with independent phases: the arrival process at one
  set is k periodic streams at a common period and fixed random offsets.  That
  is a fixed cyclic order, which is why ``access_model="cyclic"`` is the
  default and the other two are only sensitivity arms.
* ``q``  -- the fraction of core accesses that actually reach the CHA (i.e.
  miss the 2 MiB L2).  Measured per rung as
  ``LLC_LOOKUP.SF_E / host_completed_lines``, not fitted.  An access that hits
  in L2 is invisible to the directory and therefore does NOT refresh the
  entry's replacement state.
* one victim entry, in one of three modes (see ``VictimMode``).

Time
====

One simulation *step* is one scheduled touch of one pressure line in this set,
so ``dt = t_cycle / k`` seconds and the set's touch rate is ``k / t_cycle``.
A step reaches the directory with probability ``q``.

The clean-victim notification, and why it is the model's one free parameter
==========================================================================

Every directory-visible access is an L2 fill, and every L2 fill in a
steady-state cyclic scan is paired with an L2 *silent clean victim*.  Whether
that victim's directory entry is released is the whole question behind the
parent document's §4.2 ("passive accumulation"), and it is not observable
directly.  ``notify_prob`` (rho) is that probability:

* rho = 1 -- the directory tracks exactly the L2-resident set.  Occupancy sits
  at 31 cores x 2 MiB / 32 CHAs / 2048 sets = 15.5 entries and the set only
  overflows on a fluctuation.
* rho = 0 -- nothing is ever released, occupancy climbs to ``min(k, ways)``,
  and any set with k > ways thrashes at ~1e4 evictions/s.

The measured SF_EVICTION rate is ~50 evictions/s per set at the 2.75 and 3.00
rungs, i.e. **200x below the rho = 0 thrash rate and far above the rho = 1
floor**, so rho is what the ladder actually measures.  It is the correctly
posed version of the plan's §6 blind spot ("fraction of pressure accesses that
allocate an SF entry"): the allocation fraction is not free, it is set by the
measured L2 miss ratio ``q``; what is free is the *release* fraction.

Which entry the notification releases: core c's L2 fill at set index s evicts
one of core c's ~n_c lines at that index, and only ~1/32 of those hash to this
CHA -- but by symmetry this set receives notifications from every core at the
same total rate as it receives insertions.  So the model releases a uniformly
chosen present *pressure* entry.  The victim entry is never released this way:
the device holds its copy in the DCOH (no L2), and the host victim's holder
core is parked for the whole exposure.

The victim's refresh is NOT a directory event
=============================================

In the closed-loop (hit-loop) detector the device re-reads its own 4096 lines
every ``t_refresh`` = 4096 x 120 ns = 491.5 us.  Those re-reads **hit in the
device's own cache** (measured: 120 ns/op, versus 537 ns when the line has to
come from the host), so they generate no D2H request and no directory lookup.
The refreshed victim's directory entry therefore has exactly the same
replacement state history as the one-shot victim's: allocated once, never
re-referenced.  The only difference between the two detectors is that the
refreshed entry is **re-installed** after each back-invalidation, while the
one-shot entry's first eviction is absorbing.

Two levels: ED and TD
=====================

Setting ``ed_ways > 0`` switches the set to the Yan et al. structure
(``[Y19]``, parent §3.2): **ED** tracks lines that are in a private cache but
not in the LLC, **TD** tracks LLC-resident lines and is co-located with the
LLC tag array.  The asymmetry is the whole point:

* an **ED conflict migrates** -- the loser moves ED -> TD and its line is
  pushed L2 -> LLC.  It is not killed and it is not a back-invalidation.
* a **TD conflict kills** -- the loser leaves the whole hierarchy.

So a private-E victim (host arm) can only die after the pressure has pushed it
through both levels, while an LLC-resident victim (``victim_in_td``, the
residence hypothesis for the device arm) is exposed to TD conflicts directly.
That is a *shape* difference between the two arms, which is what the measured
device/host hazard ratio needs -- it runs from about 0.2 at 2.25 MB/CHA to
above 5.9 at 3.00, so it crosses, and no constant per-agent term can cross.

Measuring the one-shot drop without simulating 5 seconds
========================================================

The one-shot arm asks for ``P(the entry is evicted at least once in 5 s)``.
Simulating that directly costs 5 s / (t_cycle / k) ~ 5e5 steps per set, almost
all of it spent watching a set that has already answered.

``VictimMode.IMMORTAL`` gets the same number ~250x cheaper and, being an event
rate rather than one first-passage event per set, with far better statistics.
The victim entry is never actually removed: when the policy picks it the event
is **counted** and the policy re-draws among the other present entries, so the
set stays at capacity and the process stays stationary.  Its replacement
metadata is left untouched, which is the point -- a stale LRU entry stays at
the LRU position and is picked again and again, exactly as a real stale entry
would be picked the first time.

The hazard is stationary after warm-up, so

    drop(T) = 1 - exp(-h * T),    h = victim eviction events per second

and ``test_sf_model.py`` checks that against a direct 5 s STALE simulation.

``VictimMode.SF_REFRESHED`` exists as an explicit counterfactual: it refreshes
the entry's replacement state on every device pass, which is what the parent
document's "recency protection" reading implicitly assumes.  Running both is
how the model separates the two.
"""

from __future__ import annotations

import enum
from dataclasses import dataclass, field

import numpy as np

from . import policies as pol


class VictimMode(enum.Enum):
    NONE = "none"                    # no victim: pure pressure, for eviction rate
    STALE = "stale"                  # one-shot arm: install once, death is final
    REINSTALLED = "reinstalled"      # closed-loop arm: re-install after death,
                                     # but NO directory-visible re-reference
    SF_REFRESHED = "sf_refreshed"    # counterfactual: the re-read IS a lookup
    IMMORTAL = "immortal"            # measure the STALE victim's hazard without
                                     # letting it die -- see the module docstring


@dataclass
class SetSpec:
    """Everything that defines one (CHA, set) under one rung of pressure."""
    k: int                       # distinct pressure lines mapping here
    ways: int = 24
    q: float = 1.0               # P(core access reaches the CHA)
    t_cycle_s: float = 224e-6    # per-core scan period
    t_refresh_s: float = 491.5e-6
    access_model: str = "cyclic"  # cyclic | shuffled | uniform
    victim: VictimMode = VictimMode.STALE
    victim_is_device: bool = False
    notify_prob: float = 1.0     # rho: P(a silent clean L2 victim frees its
                                 # SF entry).  See the module docstring.
    notify_before: bool = True   # the L2 evicts before it fills
    ed_ways: int = 0             # >0 selects the two-level ED/TD structure:
                                 # ED = ed_ways, TD = ways - ed_ways
    victim_in_td: bool = False   # start the victim entry in TD (the residence
                                 # hypothesis for the device arm)

    @property
    def dt_s(self) -> float:
        return self.t_cycle_s / max(self.k, 1)

    def steps_for(self, seconds: float) -> int:
        return int(round(seconds / self.dt_s))


@dataclass
class SetResult:
    spec: SetSpec
    n_sets: int
    steps: int
    seconds: float
    lookups: int = 0             # directory-visible accesses simulated
    misses: int = 0              # -> allocations
    evictions: int = 0           # allocations that displaced a valid entry
    victim_evictions: int = 0    # how often the victim entry was displaced
    dead_frac: float = 0.0       # fraction of sets whose STALE victim died
    death_steps: np.ndarray = field(default_factory=lambda: np.empty(0))

    @property
    def evict_rate_per_set(self) -> float:
        return self.evictions / (self.n_sets * self.seconds) if self.seconds else 0.0

    @property
    def victim_evict_rate(self) -> float:
        return self.victim_evictions / (self.n_sets * self.seconds) if self.seconds else 0.0

    @property
    def miss_ratio(self) -> float:
        return self.misses / self.lookups if self.lookups else 0.0


def _redraw(policy, meta, cand, rows, vict, victim_line, step):
    """Re-pick for the rows whose pick landed on an IMMORTAL victim entry.

    The event has already been counted; the set still has to free a way, so it
    frees one of the OTHER present entries instead.  Occupancy therefore stays
    at capacity and the hazard stays stationary.
    """
    hit = vict == victim_line
    if not hit.any():
        return vict
    sub = rows[hit]
    masked = cand.copy()
    masked[sub, victim_line] = False
    alt = policy.choose(meta, masked, sub, step)
    vict = vict.copy()
    vict[hit] = alt
    return vict


def cand_mask(present, in_td, want_td):
    """Full-shaped candidate mask restricted to one level.

    The policies take a candidate mask shaped exactly like ``present`` and do
    their own row selection, so this stays full-shaped.
    """
    return present & (in_td if want_td else ~in_td)


def _record_kill(vict, victim_line, rows, has_victim, spec, box, death_step,
                 idx, next_install, step, refresh_steps, rng):
    """Book-keeping when an eviction happens to land on the victim entry."""
    if not has_victim:
        return
    killed = vict == victim_line
    if not killed.any():
        return
    box[0] += int(killed.sum())
    kr = rows[killed]
    if spec.victim is VictimMode.STALE:
        death_step[idx[kr]] = step
    elif spec.victim is VictimMode.IMMORTAL:
        pass                      # counted only; the caller restores it
    else:
        next_install[kr] = step + rng.integers(1, refresh_steps + 1,
                                               size=kr.size)


def _notify(present, occ, rows, accessed, k, rho, rng):
    """Release one uniformly chosen present PRESSURE entry, w.p. ``rho``.

    Models the silent clean L2 victim that pairs with the fill being served.
    ``accessed`` is excluded so a fill can never release the line it is
    installing.  The victim entry (line index >= k) is never a candidate --
    the device has no L2, and the host victim's holder core is parked.
    """
    fire = rng.random(rows.size) < rho if rho < 1.0 else np.ones(rows.size, bool)
    rows = rows[fire]
    if rows.size == 0:
        return
    acc = accessed[fire]
    cand = present[rows, :k].copy()
    # never release the line this access is about to install / just hit
    inrange = acc < k
    cand[np.arange(rows.size)[inrange], acc[inrange]] = False
    any_c = cand.any(axis=1)
    if not any_c.any():
        return
    rows = rows[any_c]
    cand = cand[any_c]
    g = rng.random(cand.shape)
    pick = np.where(cand, g, -1.0).argmax(axis=1)
    present[rows, pick] = False
    occ[rows] -= 1
    return rows, pick


def _make_schedule(n_sets: int, k: int, model: str,
                   rng: np.random.Generator) -> np.ndarray:
    """Per-set touch order for one round.  Shape (n_sets, k)."""
    if model == "uniform":
        return None  # sampled fresh every step
    order = np.argsort(rng.random((n_sets, k)), axis=1).astype(np.int32)
    return order


def simulate(spec: SetSpec, n_sets: int, seconds: float,
             policy_name: str, policy_params: dict | None = None,
             rng: np.random.Generator | None = None,
             max_steps: int = 4_000_000,
             stop_when_all_dead: bool = True) -> SetResult:
    """Run ``n_sets`` independent copies of one set in lockstep."""
    rng = rng or np.random.default_rng(0)
    policy_params = dict(policy_params or {})
    dev_ins = policy_params.pop("device_penalty", 0.0)
    dev_hit = policy_params.pop("device_hit_penalty", None)
    base = pol.make(policy_name, rng, **policy_params)
    if dev_ins or dev_hit:
        policy = pol.AgentPriority(rng, base, device_penalty=dev_ins,
                                   device_hit_penalty=dev_hit)
    else:
        policy = base

    k = spec.k
    has_victim = spec.victim is not VictimMode.NONE
    n_lines = k + (1 if has_victim else 0)
    victim_line = k  # index of the victim line, when present

    total_steps = min(spec.steps_for(seconds), max_steps)
    if total_steps <= 0:
        return SetResult(spec, n_sets, 0, 0.0)

    present = np.zeros((n_sets, n_lines), dtype=bool)
    meta = np.zeros((n_sets, n_lines), dtype=np.int64)
    occ = np.zeros(n_sets, dtype=np.int32)
    two_level = spec.ed_ways > 0
    td_ways = spec.ways - spec.ed_ways if two_level else 0
    in_td = np.zeros((n_sets, n_lines), dtype=bool)
    occ_ed = np.zeros(n_sets, dtype=np.int32)
    occ_td = np.zeros(n_sets, dtype=np.int32)

    # The victim is installed before the pressure starts (the probe seeds the
    # victim window, then releases the pressure workers).
    if has_victim:
        present[:, victim_line] = True
        meta[:, victim_line] = 0
        occ += 1
        if two_level and spec.victim_in_td:
            in_td[:, victim_line] = True
            occ_td += 1
        elif two_level:
            occ_ed += 1
        rows_all = np.arange(n_sets)
        policy.on_insert(meta, rows_all, np.full(n_sets, victim_line), 0,
                         1 if spec.victim_is_device else 0)

    order = _make_schedule(n_sets, k, spec.access_model, rng)
    death_step = np.full(n_sets, -1, dtype=np.int64)
    idx = np.arange(n_sets)                      # original index of active rows

    # Re-install schedule for the closed-loop arm: the device's next pass over
    # this line lands at a uniformly random offset inside t_refresh.
    refresh_steps = max(int(round(spec.t_refresh_s / spec.dt_s)), 1)
    next_install = np.zeros(n_sets, dtype=np.int64)

    lookups = misses = evictions = 0
    victim_evictions_box = [0]
    immortal = spec.victim is VictimMode.IMMORTAL
    ways = spec.ways

    for step in range(1, total_steps + 1):
        n_act = present.shape[0]
        if n_act == 0:
            break

        # ---- pick this step's line -------------------------------------
        if spec.access_model == "uniform":
            line = rng.integers(0, k, size=n_act).astype(np.int32)
        elif spec.access_model == "shuffled":
            slot = (step - 1) % k
            if slot == 0:
                order = np.argsort(rng.random((n_act, k)), axis=1).astype(np.int32)
            line = order[:, slot]
        else:  # cyclic
            line = order[:, (step - 1) % k]

        # ---- L2 filter: does it reach the directory? -------------------
        if spec.q >= 1.0:
            visible = np.ones(n_act, dtype=bool)
        else:
            visible = rng.random(n_act) < spec.q
        rows = np.nonzero(visible)[0]
        if rows.size:
            ln = line[rows]
            lookups += rows.size
            # Every directory-visible access IS an L2 fill, and every fill in a
            # steady-state cyclic scan evicts one clean L2 line.  That victim's
            # entry is released with probability rho.  It is an INDEPENDENT
            # stream, not a 1:1 partner of this access's own allocation: the
            # notification belongs to a different fill and to a line that is
            # usually homed on a different CHA.
            if spec.notify_prob > 0.0:
                nres = _notify(present, occ, rows, ln, k, spec.notify_prob, rng)
                if two_level and nres is not None:
                    nrows, npick = nres
                    was_td = in_td[nrows, npick]
                    in_td[nrows, npick] = False
                    occ_td[nrows] -= was_td.astype(np.int32)
                    occ_ed[nrows] -= (~was_td).astype(np.int32)
            hit = present[rows, ln]
            hrows, hln = rows[hit], ln[hit]
            mrows, mln = rows[~hit], ln[~hit]

            if hrows.size and policy.uses_hits:
                policy.on_hit(meta, hrows, hln, step)

            if mrows.size:
                misses += mrows.size
                if two_level:
                    # ED conflict migrates ED -> TD; only a TD conflict kills.
                    ed_full = occ_ed[mrows] >= spec.ed_ways
                    erows = mrows[ed_full]
                    if erows.size:
                        mig = policy.choose(meta,
                                            cand_mask(present, in_td, False),
                                            erows, step)
                        in_td[erows, mig] = True
                        occ_ed[erows] -= 1
                        occ_td[erows] += 1
                        td_full = occ_td[erows] > td_ways
                        trows = erows[td_full]
                        if trows.size:
                            tdm = cand_mask(present, in_td, True)
                            vict = policy.choose(meta, tdm, trows, step)
                            _record_kill(vict, victim_line, trows, has_victim,
                                         spec, victim_evictions_box, death_step,
                                         idx, next_install, step, refresh_steps,
                                         rng)
                            if immortal:
                                vict = _redraw(policy, meta, tdm, trows, vict,
                                               victim_line, step)
                            present[trows, vict] = False
                            in_td[trows, vict] = False
                            evictions += trows.size
                            occ[trows] -= 1
                            occ_td[trows] -= 1
                    present[mrows, mln] = True
                    occ[mrows] += 1
                    occ_ed[mrows] += 1
                    policy.on_insert(meta, mrows, mln, step, 0)
                else:
                    full = occ[mrows] >= ways
                    frows, fln = mrows[full], mln[full]
                    if frows.size:
                        vict = policy.choose(meta, present, frows, step)
                        _record_kill(vict, victim_line, frows, has_victim,
                                     spec, victim_evictions_box, death_step,
                                     idx, next_install, step, refresh_steps,
                                     rng)
                        if immortal:
                            vict = _redraw(policy, meta, present, frows, vict,
                                           victim_line, step)
                        present[frows, vict] = False
                        evictions += frows.size
                        occ[frows] -= 1
                    present[mrows, mln] = True
                    occ[mrows] += 1
                    policy.on_insert(meta, mrows, mln, step, 0)

        # ---- closed-loop re-install ------------------------------------
        if has_victim and spec.victim in (VictimMode.REINSTALLED,
                                          VictimMode.SF_REFRESHED):
            due = (~present[:, victim_line]) & (next_install <= step)
            if two_level:
                # a re-installed device line comes back where it started
                pass
            drows = np.nonzero(due)[0]
            if drows.size:
                full = occ[drows] >= ways
                frows = drows[full]
                if frows.size:
                    vict = policy.choose(meta, present, frows, step)
                    present[frows, vict] = False
                    evictions += frows.size
                    occ[frows] -= 1
                present[drows, victim_line] = True
                occ[drows] += 1
                if two_level:
                    if spec.victim_in_td:
                        in_td[drows, victim_line] = True
                        occ_td[drows] += 1
                    else:
                        occ_ed[drows] += 1
                policy.on_insert(meta, drows,
                                 np.full(drows.size, victim_line), step,
                                 1 if spec.victim_is_device else 0)
            if spec.victim is VictimMode.SF_REFRESHED:
                # counterfactual: the device's periodic re-read is a directory
                # lookup, so it refreshes replacement state.
                if step % refresh_steps == 0:
                    live = np.nonzero(present[:, victim_line])[0]
                    if live.size:
                        vln = np.full(live.size, victim_line)
                        agent = 1 if spec.victim_is_device else 0
                        if hasattr(policy, "on_hit_agent"):
                            policy.on_hit_agent(meta, live, vln, step, agent)
                        else:
                            policy.on_hit(meta, live, vln, step)

        # ---- compaction: drop sets whose stale victim is already dead ---
        if (spec.victim is VictimMode.STALE and stop_when_all_dead
                and step % 4096 == 0):
            live = present[:, victim_line]
            if not live.any():
                break
            if live.mean() < 0.6:
                keep = np.nonzero(live)[0]
                present = present[keep].copy()
                meta = meta[keep].copy()
                occ = occ[keep].copy()
                in_td = in_td[keep].copy()
                occ_ed = occ_ed[keep].copy()
                occ_td = occ_td[keep].copy()
                idx = idx[keep]
                if order is not None:
                    order = order[keep].copy()
                next_install = next_install[keep]

    victim_evictions = victim_evictions_box[0]
    seconds_run = step * spec.dt_s
    dead = death_step >= 0
    return SetResult(
        spec=spec, n_sets=n_sets, steps=step, seconds=seconds_run,
        lookups=lookups, misses=misses, evictions=evictions,
        victim_evictions=victim_evictions,
        dead_frac=float(dead.mean()) if has_victim else 0.0,
        death_steps=death_step[dead],
    )
