"""Load the two experiments' frozen measurements. No hand-typed numbers.

Both loaders read a probe's own ``result.csv`` and return
``[(mb_per_cha, value), ...]`` sorted by x, medianed over reps.

WHICH RUNS, AND WHY THESE.

* Passive detector -> ``log/sf_ed_td/fine_ed_20260818_064615``.  This is the only
  one-shot run with (a) the HW prefetchers off, so the host-side probe can
  actually see a dead line (sf_ed_td_discrimination.md section 9), (b) one
  PA-contiguous 1 GiB pressure buffer, so it carries no fragmentation term
  (parent section 4.5), and (c) 0.063 MB/CHA rung spacing through the cliff.
  Its four SF-tracked variants agree to 0.05 %, so any of them is the curve;
  the loader medians over whichever are asked for.

* Self-healing detector -> ``log/sf_cliff_two_sided/20260817_195532/D_host_ws_knee_chapmon``.
  ``h2d_per_op`` is a hardware counter on the CXL.cache H2D request channel, so
  it is NOT derived from the latency it is used to explain.  Only the
  ``mode == lat`` / ``arm == co`` rows are the serialized hit loop.

X AXIS.  ``mb_per_cha = host_ws_bytes / 1 MiB * pressure_cores / n_cha``.  The
two runs used different core counts (29 vs 32), which is why this is computed
per run rather than assumed.
"""

from __future__ import annotations

import csv
import os
import statistics as st

MIB = 1 << 20
N_CHA = 32

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))

PASSIVE_RUN = "log/sf_ed_td/fine_ed_20260818_064615"
CLOSED_RUN = "log/sf_cliff_two_sided/20260817_195532/D_host_ws_knee_chapmon"

#: The four variants the fine ladder found to be SF/ED-tracked and to cross
#: within 0.05 % of each other.  host_llc is deliberately NOT here: it is
#: LLC/TD-tracked and has its own, much earlier cliff.
SF_TRACKED_VARIANTS = ("device_s", "device_e", "host_e", "host_m")


def _rows(run_rel: str) -> list[dict]:
    path = os.path.join(REPO, run_rel, "result.csv")
    with open(path) as fh:
        return list(csv.DictReader(fh))


def passive_drop_curve(
    run_rel: str = PASSIVE_RUN,
    variants: tuple[str, ...] = SF_TRACKED_VARIANTS,
) -> list[tuple[float, float, int]]:
    """One-shot drop vs MB/CHA.  Returns (x, drop, n_cells) per rung."""
    rows = _rows(run_rel)
    by_x: dict[float, list[float]] = {}
    for r in rows:
        if r["variant"] not in variants:
            continue
        if r.get("valid") not in (None, "", "1"):
            continue
        w = int(r["host_ws_bytes"])
        if w == 0:
            continue
        cores = float(r.get("pressure_pairs") or N_CHA)
        x = round(w / MIB * cores / N_CHA, 4)
        by_x.setdefault(x, []).append(1.0 - float(r["probe_hit_rate"]))
    return [(x, st.median(v), len(v)) for x, v in sorted(by_x.items())]


def closed_loop_curve(
    run_rel: str = CLOSED_RUN,
) -> list[tuple[float, float, float, int]]:
    """Device miss/op and latency vs MB/CHA.  Returns (x, miss_per_op, lat_ns, n)."""
    rows = _rows(run_rel)
    by_x: dict[float, list[tuple[float, float]]] = {}
    for r in rows:
        if r.get("mode") != "lat" or r.get("arm") != "co" or r.get("rc") != "0":
            continue
        h2d = r.get("h2d_per_op", "")
        if h2d == "":
            continue
        cores = float(r.get("host_physical_cores") or N_CHA)
        x = round(int(r["host_ws_bytes"]) / MIB * cores / N_CHA, 4)
        by_x.setdefault(x, []).append((float(h2d), float(r["latency_ns_avg"])))
    out = []
    for x, vals in sorted(by_x.items()):
        out.append(
            (x, st.median(v[0] for v in vals), st.median(v[1] for v in vals), len(vals))
        )
    return out


def run_provenance(run_rel: str) -> dict:
    """The few manifest keys a reader needs to judge a run's comparability."""
    import json

    path = os.path.join(REPO, run_rel, "manifest.json")
    try:
        with open(path) as fh:
            m = json.load(fh)
    except OSError:
        return {"dir": run_rel, "manifest": "unreadable"}
    keys = (
        "pressure_pairs",
        "host_physical_cores",
        "host_pressure_chunk_bytes",
        "host_page_size_bytes",
        "victim_window_bytes",
        "git_sha",
    )
    out = {"dir": run_rel}
    out.update({k: m.get(k) for k in keys})
    argv = m.get("argv") or []
    out["prefetchers_off"] = "--no-prefetch" in argv
    out["contiguous_range"] = "--host-contiguous-range" in argv
    return out
