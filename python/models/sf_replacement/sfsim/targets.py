"""Load the frozen measurement targets and turn them into model inputs.

``data/validation_targets.json`` is produced by ``data/extract_targets.py``
straight out of the run directories under ``log/``; nothing here re-types a
number by hand.  This module only reshapes it:

* ``rungs_for_run``  -> the :class:`sfsim.model.Rung` list (the model's
  *inputs*: working set, achieved bandwidth, and the measured L2-miss fraction
  ``q``).
* ``measured_oneshot`` / ``measured_closed`` -> the model's *targets*.

``q`` -- the fraction of core accesses that reach the CHA
--------------------------------------------------------

``q = LLC_LOOKUP.SF_E / (host_gib_s * 2**30 * T / 64)``.  It is a measured
quantity, not a fit.  Two caveats, both small here:

* the numerator misses CHA-visible accesses that do *not* hit the SF in E
  (SF misses, and S-state hits).  ``LLC_LOOKUP.SF_S`` is 2.4e6 against 3.4e10
  for E, and SF_EVICTION is 4e4, so the correction is under 0.01 %.
* ``host_gib_s`` is the probe's own completed-line counter over the same
  window, so numerator and denominator share the window.
"""

from __future__ import annotations

import json
import os

from .model import Rung

LINE_BYTES = 64
GIB = 1 << 30

DEFAULT_PATH = os.path.join(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))), "data", "validation_targets.json")


def load(path: str = DEFAULT_PATH) -> dict:
    with open(path) as fh:
        return json.load(fh)


def _q_from(sf_lookup_e: float, host_gib_s: float, seconds: float) -> float:
    accesses = host_gib_s * GIB * seconds / LINE_BYTES
    if accesses <= 0:
        return 1.0
    return min(max(sf_lookup_e / accesses, 0.0), 1.0)


def rungs_for_run(data: dict, run_key: str, n_cores: int | None = None,
                  arm: str = "all") -> list[Rung]:
    """Build the model input ladder for a one-shot run."""
    if n_cores is None:
        n_cores = data["constants"]["oneshot_pressure_cores"]
    ctx = data["pressure_context"][run_key]["by_rung"]
    out = []
    for key in sorted(ctx, key=float):
        c = ctx[key]
        cells = [r for r in data["cells"][run_key]
                 if r["rung_mb_per_cha"] == key and r.get("valid", 1)]
        if arm != "all":
            cells = [r for r in cells if r["victim_arm"] == arm] or cells
        if not cells:
            continue
        sf_e = sum(r["cha_exp_sf_lookup_e"] for r in cells) / len(cells)
        gib = sum(r["host_gib_s"] for r in cells) / len(cells)
        secs = sum(r["exposure_s"] for r in cells) / len(cells)
        out.append(Rung(mb_per_cha=float(key),
                        ws_bytes_per_core=int(c["host_ws_bytes"]),
                        host_gib_s=gib,
                        q=_q_from(sf_e, gib, secs),
                        n_cores=n_cores,
                        n_cha=data["constants"]["n_cha"]))
    return out


def measured_oneshot(data: dict, run_key: str) -> dict:
    """(variant, rung) -> measured drop / survivors / SF_EVICTION."""
    out = {}
    A = data["targets"]["A_oneshot_drop_pct"][run_key]["by_variant"]
    ctx = data["pressure_context"][run_key]["by_rung"]
    for variant, by_rung in A.items():
        for key, v in by_rung.items():
            cells = [r for r in data["cells"][run_key]
                     if r["rung_mb_per_cha"] == key and r["variant"] == variant
                     and r.get("valid", 1)]
            surv = [r["survivors"] for r in cells]
            out[(variant, float(key))] = {
                "drop_pct": v["drop_pct_mean"],
                "drop_pct_min": v["drop_pct_min"],
                "drop_pct_max": v["drop_pct_max"],
                "survivors": sum(surv) / len(surv) if surv else None,
                "survivors_per_rep": surv,
                "seed_lines": cells[0]["seed_lines"] if cells else 4096,
                "sf_eviction": ctx[key]["cha_exp_sf_evict_mean_all"],
                "llc_victims": ctx[key]["cha_exp_llc_victims_mean_all"],
                "mb_per_cha_exact": v["mb_per_cha_exact"],
            }
    return out


def closed_loop_rungs(data: dict) -> tuple[list[Rung], dict]:
    """The hit-loop ladder: model inputs and measured targets together.

    The closed-loop probe drives **32** pressure cores (its x axis is
    ``host_ws_bytes / 1 MiB`` directly), and its CHA window is the device's own
    op window, not a 5 s exposure -- so its SF_EVICTION counts are NOT
    comparable to the one-shot run's without dividing by that window.  The
    window length per cell is ``device_wall_seconds``.
    """
    n_cores = data["constants"]["closed_loop_pressure_cores"]
    by_rung = data["targets"]["C_closed_loop"]["by_rung"]
    cells = data["cells"]["closed_loop_D"]
    rungs, meas = [], {}
    for key in sorted(by_rung, key=float):
        s = by_rung[key]["summary"]
        lat_cells = [r for r in cells
                     if r["rung_mb_per_cha"] == key and r.get("mode") == "lat"]
        if not lat_cells:
            continue
        gib = sum(r["host_gib_s"] for r in lat_cells) / len(lat_cells)
        win = sum(r["device_wall_seconds"] for r in lat_cells) / len(lat_cells)
        sf_e = s["cha_sf_lookup_e"]
        ws = int(lat_cells[0]["host_ws_bytes"])
        rungs.append(Rung(mb_per_cha=float(key), ws_bytes_per_core=ws,
                          host_gib_s=gib, q=_q_from(sf_e, gib, win),
                          n_cores=n_cores, n_cha=data["constants"]["n_cha"]))
        meas[float(key)] = {
            "lat_ns": s["lat_ns"],
            "h2d_per_op": s["h2d_per_op"],
            "p_refreshed_hz": s["p_refreshed_per_s"],
            "sf_eviction": s["cha_sf_evict"],
            "sf_eviction_per_s": s["cha_sf_evict"] / win if win else 0.0,
            "llc_victims": s["cha_llc_victims"],
            "window_s": win,
            "sf_lookup_e_per_s": sf_e / win if win else 0.0,
        }
    return rungs, meas


# ---------------------------------------------------------------------------
# Rung <-> plain-dict, so a Rung can cross a multiprocessing boundary.
# ---------------------------------------------------------------------------
def specs_from_rungs(rungs: list[Rung]) -> list[dict]:
    return [{"mb_per_cha": r.mb_per_cha,
             "ws_bytes_per_core": r.ws_bytes_per_core,
             "host_gib_s": r.host_gib_s, "q": r.q,
             "n_cores": r.n_cores, "n_cha": r.n_cha} for r in rungs]


def rungs_from_specs(specs: list[dict]) -> list[Rung]:
    return [Rung(**s) for s in specs]


def miss_ratio_bound(data: dict, run_key: str) -> list[dict]:
    """Upper bound on the directory MISS ratio, per rung, from the counters.

    ``LLC_LOOKUP.SF_E`` counts CHA lookups that hit the snoop filter in E.
    Every pressure access either hits in L2 (invisible to the CHA), hits the
    SF, or misses it.  So

        miss_ratio <= 1 - SF_E / accesses

    and at the top rungs, where the 2 MiB L2 cannot hold the 3.1 MiB per-core
    working set and the L2 hit rate collapses, that bound is tight.  This is
    the constraint the parent document never applies, and it is what pins the
    model's clean-victim release probability ``rho``: in equilibrium the
    release rate equals the allocation rate, so ``rho == miss_ratio``.

    ``LLC_VICTIMS / accesses`` is reported next to it because an ED->TD
    migration is exactly an LLC fill, so it is the closest direct measurement
    of the release rate itself.
    """
    ctx = data["pressure_context"][run_key]["by_rung"]
    out = []
    for key in sorted(ctx, key=float):
        c = ctx[key]
        cells = [r for r in data["cells"][run_key]
                 if r["rung_mb_per_cha"] == key and r.get("valid", 1)]
        if not cells:
            continue
        sf_e = sum(r["cha_exp_sf_lookup_e"] for r in cells) / len(cells)
        llcv = sum(r["cha_exp_llc_victims"] for r in cells) / len(cells)
        gib = sum(r["host_gib_s"] for r in cells) / len(cells)
        secs = sum(r["exposure_s"] for r in cells) / len(cells)
        acc = gib * GIB * secs / LINE_BYTES
        out.append({
            "mb_per_cha": float(key),
            "accesses": acc,
            "sf_lookup_e": sf_e,
            "llc_victims": llcv,
            "miss_ratio_upper": max(0.0, 1.0 - sf_e / acc),
            "llc_fill_ratio": llcv / acc,
            "accesses_per_s_per_set": acc / secs / (32 * 2048),
            "sf_e_per_s_per_set": sf_e / secs / (32 * 2048),
            "llc_victims_per_s_per_set": llcv / secs / (32 * 2048),
        })
    return out
