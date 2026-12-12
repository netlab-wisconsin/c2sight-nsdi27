#!/usr/bin/env python3
"""Analyze the local-SF CHA-distribution validation run.

Input: a run root ($RUN) containing up to four arm subdirs

    node2_main/ node2_clflush/ node3_main/ node3_clflush/

each an exp_* out-dir from `bin/re_local_sf_capacity --mode cha-dist`
(one (--node, --ctrl) pair per invocation), holding
csv/cha_dist_node<N>.csv with the spec §7.1 columns:

    node,ctrl,N_E_MiB,rep,cha,event,delta,private_drop_pct,private_p50_ns,private_p90_ns

The question (specs/local_sf_cha_distribution.md): does node-2-allocated
private-E pressure under SNC land on a SUBSET of socket-1's CHAs (the SNC
cluster — "does SNC split the SF?") or spread over most of the socket?

Only CSVs and PT lines are parsed, never human tables. The analyzer
merges the arms into csv/cha_dist.csv, computes per-event noise floors
from the N_E=0 + clflush controls, then per-(node, N_E, event) summary
statistics (active_cha, n_cha_90pct, hhi, gini, top_cha_frac,
top_half_frac), draws the four figures, and writes the spec §8 verdict
(snc_cluster | socket_spread | skewed_inconclusive) into verdict.json
with the §9 schema at the TOP level (this run dir belongs to cha-dist
alone, unlike the multi-suite re-verification runs).

The primary event is SF_EVICTION and the primary region is
N_E = 48/52/56 MiB (at/above the ~48 MiB cliff); everything else is
auxiliary. Per spec §11: CHAs are never classified by id ranges, and
top_half_frac is always computed over the delta-sorted order.

Usage:
    python3 python/re/analyze_local_sf_cha_dist.py $RUN
"""
from __future__ import annotations

import json
import re
import shutil
import sys
from collections import defaultdict
from pathlib import Path

from analyze_local_sf_capacity import knee_crossings, x_intercept_fit
from re_common import parse_pt, pt_lines_in, read_csv

SUITE = "local_sf"
MODE = "cha_dist"

EVENTS = ["SF_EVICTION", "LLC_VICTIMS", "LLC_LOOKUP.SF_E", "LLC_LOOKUP.SF_S"]
PRIMARY = "SF_EVICTION"
PRIMARY_STEPS = (48, 52, 56)

ARM_RE = re.compile(r"node(\d+)_(main|clflush)")

# ---------------------------------------------------------------------------
# pure statistics (unit-testable on synthetic deltas)
# ---------------------------------------------------------------------------


def noise_floor(control_deltas: list[float]) -> float:
    """The spec §7 rule: active iff delta > max(100, median + 5*MAD).

    @control_deltas are the per-CHA deltas from the controls (N_E=0 main
    rows plus every clflush row). Empty -> 100.0.
    """
    if not control_deltas:
        return 100.0
    xs = sorted(control_deltas)
    n = len(xs)
    med = xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])
    devs = sorted(abs(x - med) for x in xs)
    mad = devs[n // 2] if n % 2 else 0.5 * (devs[n // 2 - 1] + devs[n // 2])
    return max(100.0, med + 5.0 * mad)


def gini(vals: list[float]) -> float:
    """Gini inequality coefficient over the whole distribution (zeros
    included — they are part of the inequality). Empty or zero-total -> 0."""
    n = len(vals)
    total = sum(vals)
    if n == 0 or total <= 0:
        return 0.0
    xs = sorted(vals)
    # 1 - sum((2i - n - 1) * x_i) / (n * total), 1-indexed i
    acc = 0.0
    for i, x in enumerate(xs):
        acc += (2.0 * (i + 1) - n - 1.0) * x
    return max(0.0, 1.0 - acc / (n * total))


def distribution_stats(deltas: dict[int, float], floor: float,
                       n_active_socket: int) -> dict:
    """The spec §7.2 statistics for one (node, N_E, event).

    @deltas maps cha id -> mean-over-reps delta; CHAs absent from the map
    are not part of the socket. Sorting is always by delta, never by id
    (spec §11). Returns empty stats when total == 0.
    """
    cha_ids = sorted(deltas)
    vals = [float(deltas[c]) for c in cha_ids]
    total = sum(vals)
    if total <= 0:
        return {"total": 0.0, "active_cha": 0, "n_cha_90pct": 0,
                "hhi": 0.0, "gini": 0.0, "top_cha_frac": 0.0,
                "top_half_frac": 0.0, "hot_cha_ids": []}
    order = sorted(cha_ids, key=lambda c: deltas[c], reverse=True)
    active = [c for c in order if deltas[c] > floor]

    cum = 0.0
    n_cha_90pct = len(order)
    for k, c in enumerate(order):
        cum += deltas[c]
        if cum >= 0.90 * total:
            n_cha_90pct = k + 1
            break

    k = -(-n_active_socket // 2)  # ceil(n_active / 2)
    top_half = sum(deltas[c] for c in order[:k])

    hhi = sum((d / total) ** 2 for d in vals)
    return {
        "total": total,
        "active_cha": len(active),
        "n_cha_90pct": n_cha_90pct,
        "hhi": hhi,
        "gini": gini(vals),
        "top_cha_frac": deltas[order[0]] / total,
        "top_half_frac": top_half / total,
        "hot_cha_ids": active,
    }


def jaccard(a: set, b: set) -> float:
    if not a and not b:
        return 1.0
    return len(a & b) / len(a | b) if (a | b) else 1.0


# ---------------------------------------------------------------------------
# row plumbing
# ---------------------------------------------------------------------------


def _find_arms(run: Path) -> dict[tuple[int, str], Path]:
    arms: dict[tuple[int, str], Path] = {}
    if not run.is_dir():
        return arms
    for p in sorted(run.iterdir()):
        m = ARM_RE.match(p.name)
        if m and p.is_dir():
            arms[(int(m.group(1)), m.group(2))] = p
    return arms


def _rows_for(run: Path) -> list[dict]:
    rows: list[dict] = []
    for (node, ctrl), sub in _find_arms(run).items():
        for r in read_csv(sub / "csv" / f"cha_dist_node{node}.csv"):
            r["node"] = int(r["node"])
            r["ctrl"] = ctrl
            rows.append(r)
    return rows


def _cell_key(r: dict) -> tuple:
    return (int(r["node"]), str(r["ctrl"]), round(float(r["N_E_MiB"]), 2))


def _mean_per_cha(rows: list[dict]) -> dict[int, float]:
    """cha id -> mean delta over the given rows (already one event)."""
    acc: dict[int, list[float]] = defaultdict(list)
    for r in rows:
        acc[int(r["cha"])].append(float(r["delta"]))
    return {c: sum(v) / len(v) for c, v in acc.items()}


def _rows_where(rows: list[dict], node: int | None = None,
                ctrl: str | None = None, event: str | None = None,
                steps: tuple = ()) -> list[dict]:
    out = []
    for r in rows:
        if node is not None and int(r["node"]) != node:
            continue
        if ctrl is not None and r["ctrl"] != ctrl:
            continue
        if event is not None and r["event"] != event:
            continue
        if steps and round(float(r["N_E_MiB"]), 2) not in steps:
            continue
        out.append(r)
    return out


def _n_active_from_pt(run: Path, rows: list[dict]) -> int:
    """socket-1 active CHA count: the PT info line in any arm subdir, else
    the distinct cha ids present in the rows."""
    for sub in _find_arms(run).values():
        for line in pt_lines_in(sub):
            if "mode=cha_dist" in line and "info" in line:
                p = parse_pt(line)
                if "n_active_cha_s1" in p:
                    return int(p["n_active_cha_s1"])
    return len({int(r["cha"]) for r in rows})


def _victim_alloc_from_pt(run: Path) -> dict[tuple[int, str], str]:
    """victim_alloc value recorded in each arm's PT info line (absent for
    pre-option arms). Display-only — it plays no part in the verdict."""
    out: dict[tuple[int, str], str] = {}
    for (node, ctrl), sub in _find_arms(run).items():
        for line in pt_lines_in(sub):
            if "mode=cha_dist" in line and "info" in line:
                p = parse_pt(line)
                if "victim_alloc" in p:
                    out[(node, ctrl)] = str(p["victim_alloc"])
    return out


def _drop_curve(rows: list[dict], node: int) -> list[tuple[float, float]]:
    main = _rows_where(rows, node=node, ctrl="main")
    pts: dict[float, float] = {}
    for r in main:
        pts[round(float(r["N_E_MiB"]), 2)] = float(r["private_drop_pct"])
    return sorted(pts.items())


# ---------------------------------------------------------------------------
# the verdict
# ---------------------------------------------------------------------------


def _primary_totals(rows: list[dict], node: int, ctrl: str) -> dict[float, float]:
    """SF_EVICTION total per N_E step (sum over CHAs, mean over reps)."""
    per_step: dict[float, dict[int, float]] = {}
    for r in _rows_where(rows, node=node, ctrl=ctrl, event=PRIMARY):
        step = round(float(r["N_E_MiB"]), 2)
        per_step.setdefault(step, defaultdict(list))[int(r["cha"])].append(
            float(r["delta"]))
    return {s: sum(sum(v) / len(v) for v in chas.values())
            for s, chas in per_step.items()}


def _rep_hot_set_stability(rows: list[dict], node: int, floor: float) -> float:
    """Median pairwise Jaccard of the per-(step, rep) SF_EVICTION hot sets
    over the primary region — the run-to-run-stability check of spec §8.3."""
    by_rep: dict[tuple, set] = defaultdict(set)
    for r in _rows_where(rows, node=node, ctrl="main", event=PRIMARY,
                         steps=PRIMARY_STEPS):
        if float(r["delta"]) > floor:
            by_rep[(round(float(r["N_E_MiB"]), 2), int(r["rep"]))].add(
                int(r["cha"]))
    keys = list(by_rep)
    if len(keys) < 3:
        return 1.0
    sims = sorted(jaccard(by_rep[a], by_rep[b])
                  for i, a in enumerate(keys) for b in keys[i + 1:])
    return sims[len(sims) // 2]


def cha_dist_verdict(rows: list[dict], n_active: int | None = None) -> dict:
    """The spec §8 verdict on the merged per-CHA rows."""
    if not rows:
        return {"suite": SUITE, "mode": MODE, "verdict": "skewed_inconclusive",
                "node2": None, "node3": None,
                "overlap_jaccard_node2_node3": None,
                "controls": {"clflush_ok": None, "node3_mirror_ok": None},
                "notes": ["no cha-dist rows"]}
    n = n_active or len({int(r["cha"]) for r in rows})
    nodes = sorted({int(r["node"]) for r in rows})

    # ---- noise floors, per (node, event), from N_E=0 + clflush controls ----
    floors: dict[tuple[int, str], float] = {}
    for node in nodes:
        for ev in EVENTS:
            ctrl_rows = (_rows_where(rows, node=node, ctrl="clflush",
                                     event=ev) +
                         _rows_where(rows, node=node, ctrl="main", event=ev,
                                     steps=(0,)))
            floors[(node, ev)] = noise_floor([float(r["delta"])
                                              for r in ctrl_rows])

    # ---- per-node primary stats: at N_E=48 and over the 48/52/56 region ----
    node_stats: dict[int, dict] = {}
    for node in nodes:
        at48 = distribution_stats(
            _mean_per_cha(_rows_where(rows, node=node, ctrl="main",
                                      event=PRIMARY, steps=(48,))),
            floors[(node, PRIMARY)], n)
        agg = distribution_stats(
            _mean_per_cha(_rows_where(rows, node=node, ctrl="main",
                                      event=PRIMARY, steps=PRIMARY_STEPS)),
            floors[(node, PRIMARY)], n)
        drop = _drop_curve(rows, node)
        crossing = knee_crossings(drop, (50.0, 90.0), 1)
        sf_tot = _primary_totals(rows, node, "main")
        sf_fit = x_intercept_fit(sorted(sf_tot.items()))
        node_stats[node] = {
            "at48": at48, "agg": agg, "drop": drop,
            "cross50": crossing[50.0], "sf_fit": sf_fit,
            "stability": _rep_hot_set_stability(
                rows, node, floors[(node, PRIMARY)]),
        }

    node2 = node_stats.get(2)
    node3 = node_stats.get(3)

    notes: list[str] = []
    for node, st in sorted(node_stats.items()):
        a = st["agg"]
        notes.append(
            f"node{node} (SF_EVICTION, N_E=48..56): total {a['total']:.0f}, "
            f"active_cha {a['active_cha']}, n_cha_90pct {a['n_cha_90pct']}, "
            f"hhi {a['hhi']:.3f}, gini {a['gini']:.3f}, "
            f"top_cha_frac {a['top_cha_frac']:.2f}, "
            f"top_half_frac {a['top_half_frac']:.2f}")
        notes.append(f"node{node} hot-set rep stability (median pairwise "
                     f"Jaccard) {st['stability']:.2f}")

    # ---- controls ----------------------------------------------------------
    clflush_ok: dict[int, bool] = {}
    for node in nodes:
        ok = True
        main_tot = _primary_totals(rows, node, "main")
        clf_tot = _primary_totals(rows, node, "clflush")
        for step in PRIMARY_STEPS:
            m = main_tot.get(float(step), 0.0)
            c = clf_tot.get(float(step), 0.0)
            bound = max(200.0, 0.05 * m)
            if c > bound:
                ok = False
                notes.append(f"node{node} clflush SF_EVICTION at {step} MiB "
                             f"is {c:.0f} vs main {m:.0f} (bound {bound:.0f}) "
                             f"— the distribution may be fill traffic, not "
                             f"capacity")
        clflush_ok[node] = ok

    mirror_ok = False
    if node3 is not None:
        c50 = node3["cross50"]
        n3_tot = node3["agg"]["total"]
        n2_tot = node2["agg"]["total"] if node2 else 0.0
        mirror_ok = (c50 is not None and 40.0 <= c50 <= 60.0
                     and n3_tot >= 0.5 * n2_tot)
        notes.append(f"node3 mirror: 50% drop crossing at "
                     f"{c50 if c50 is not None else 'n/a'} MiB, SF_EVICTION "
                     f"total {n3_tot:.0f} vs node2 {n2_tot:.0f} -> "
                     f"{'ok' if mirror_ok else 'not ok'}")

    jac = None
    if node2 is not None and node3 is not None:
        jac = jaccard(set(node2["agg"]["hot_cha_ids"]),
                      set(node3["agg"]["hot_cha_ids"]))
        notes.append(f"node2/node3 hot-set Jaccard overlap {jac:.2f}")

    # ---- the three verdict bands, scaled by the active CHA count ------------
    a = node2["agg"]["active_cha"] if node2 else 0
    n90 = node2["agg"]["n_cha_90pct"] if node2 else 0
    thf = node2["agg"]["top_half_frac"] if node2 else 0.0
    tcf = node2["agg"]["top_cha_frac"] if node2 else 0.0
    half_lo, half_hi = round(0.41 * n), round(0.59 * n)
    n90_lo, n90_hi = round(0.35 * n), round(0.59 * n)
    spread_lo, spread_n90 = round(0.82 * n), round(0.71 * n)

    snc = (half_lo <= a <= half_hi and n90_lo <= n90 <= n90_hi
           and thf >= 0.85 and jac is not None and jac < 0.5
           and mirror_ok and clflush_ok.get(2, True))
    spread = (a >= spread_lo and n90 >= spread_n90
              and 0.45 <= thf <= 0.70 and jac is not None and jac > 0.7
              and clflush_ok.get(2, True))

    # spec §8.3 triggers — any of these forces skewed_inconclusive
    triggers: list[str] = []
    if tcf > 0.35:
        triggers.append(f"top_cha_frac {tcf:.2f} > 0.35 — one CHA dominates")
    if not clflush_ok.get(2, True):
        triggers.append("node2 clflush control not clean")
    if node3 is not None and node2 is not None:
        if a > 1.5 * node3["agg"]["active_cha"]:
            triggers.append(
                f"node2 active_cha {a} is >1.5x node3's "
                f"{node3['agg']['active_cha']} — asymmetric: either the "
                f"node3 arm failed to generate SF pressure (broken arm) or "
                f"the installation is not PA-indexed")

    # ---- homing evidence: where each node's traffic went -------------------
    # The SF_EVICTION distribution is the primary signal, but when an arm
    # cannot cross its cliff the LOOKUP distribution still shows which CHAs
    # home each node's lines (SF_EVICTION and LLC_LOOKUP share the home
    # CHA). Reported so a broken mirror does not read as "no homing".
    for node in nodes:
        mp = _mean_per_cha(_rows_where(rows, node=node, ctrl="main",
                                       event="LLC_LOOKUP.SF_E",
                                       steps=(48,)))
        hot = [c for c in sorted(mp) if mp[c] > floors[(node, "LLC_LOOKUP.SF_E")]]
        notes.append(f"node{node} homing (LLC_LOOKUP.SF_E at N_E=48): "
                     f"{len(hot)} active CHAs "
                     f"{sorted(hot)}")
    if node2 is not None and node2["stability"] < 0.6:
        triggers.append(f"run-to-run hot-set stability "
                        f"{node2['stability']:.2f} < 0.6")
    for t in triggers:
        notes.append(f"[trigger] {t}")

    if triggers:
        verdict = "skewed_inconclusive"
    elif snc:
        verdict = "snc_cluster"
        notes.append("active set is roughly half the socket's CHAs, the "
                     "top half carries >= 0.85 of the events, node3 mirrors "
                     "with a disjoint hot set — node2 allocation maps to one "
                     "SNC CHA/SF cluster")
    elif spread:
        verdict = "socket_spread"
        notes.append("events spread over most socket-1 CHAs with strong "
                     "node2/node3 hot-set overlap — node2 allocation is "
                     "socket-spread; do not multiply by 2")
    else:
        verdict = "skewed_inconclusive"
        notes.append("no band matched cleanly — report only the direct "
                     "measured fact")

    def _payload_of(node: int | None) -> dict | None:
        if node is None or node not in node_stats:
            return None
        st = node_stats[node]
        sf = st["sf_fit"]
        # a node whose SF_EVICTION never fired has no C_ED to report — the
        # x-intercept of a noise curve is not a capacity
        ced = sf.get("K") if sf and not sf.get("flat") else None
        if ced is not None and st["agg"]["total"] <= 10 * floors.get(
                (node, PRIMARY), 100.0):
            ced = None
        return {
            "C_ED_MiB": round(ced, 1) if ced is not None else None,
            "active_cha_at_48": st["at48"]["active_cha"],
            "n_cha_90pct_at_48": st["at48"]["n_cha_90pct"],
            "top_half_frac_at_48": round(st["at48"]["top_half_frac"], 3),
            "hot_cha_ids": sorted(st["agg"]["hot_cha_ids"]),
        }

    return {
        "suite": SUITE,
        "mode": MODE,
        "verdict": verdict,
        "node2": _payload_of(2),
        "node3": _payload_of(3),
        "overlap_jaccard_node2_node3": round(jac, 3) if jac is not None else None,
        "controls": {"clflush_ok": clflush_ok.get(2),
                     "node3_mirror_ok": mirror_ok},
        "noise_floors_sf_eviction": {str(k[0]): round(v, 1)
                                     for k, v in floors.items()
                                     if k[1] == PRIMARY},
        "notes": notes,
    }


# ---------------------------------------------------------------------------
# figures
# ---------------------------------------------------------------------------


def _fig_per_cha(run: Path, rows: list[dict], node: int, floor: float) -> None:
    """sf_eviction_per_cha_N48_node<N>.png — bars per CHA at N_E=48."""
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception:
        return
    figdir = run / "fig"
    figdir.mkdir(exist_ok=True)
    main = _mean_per_cha(_rows_where(rows, node=node, ctrl="main",
                                     event=PRIMARY, steps=(48,)))
    clf = _mean_per_cha(_rows_where(rows, node=node, ctrl="clflush",
                                    event=PRIMARY, steps=(48,)))
    cha_ids = sorted(set(main) | set(clf))
    if not cha_ids:
        return
    fig, ax = plt.subplots(figsize=(9, 3.2))
    x = list(range(len(cha_ids)))
    ax.bar([i - 0.2 for i in x], [main.get(c, 0.0) for c in cha_ids],
           width=0.4, label="main")
    ax.bar([i + 0.2 for i in x], [clf.get(c, 0.0) for c in cha_ids],
           width=0.4, label="clflush control", alpha=0.8)
    ax.axhline(floor, color="r", ls="--", lw=1,
               label=f"noise floor {floor:.0f}")
    ax.set_xticks(x, [str(c) for c in cha_ids], rotation=90, fontsize=6)
    ax.set_xlabel("CHA id (socket 1)")
    ax.set_ylabel("SF_EVICTION delta (mean over reps)")
    ax.set_title(f"SF_EVICTION per CHA, N_E=48 MiB, node {node}")
    ax.legend(fontsize=8)
    fig.tight_layout()
    fig.savefig(figdir / f"sf_eviction_per_cha_N48_node{node}.png", dpi=150)
    plt.close(fig)


def _fig_heatmap(run: Path, rows: list[dict], node: int) -> None:
    """sf_eviction_heatmap_node<N>.png — CHA x N_E, main arm, log colors."""
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        from matplotlib.colors import LogNorm
        import numpy as np
    except Exception:
        return
    figdir = run / "fig"
    figdir.mkdir(exist_ok=True)
    cells = defaultdict(dict)
    for r in _rows_where(rows, node=node, ctrl="main", event=PRIMARY):
        step = round(float(r["N_E_MiB"]), 2)
        cells[step].setdefault(int(r["cha"]), []).append(float(r["delta"]))
    steps = sorted(cells)
    cha_ids = sorted({c for s in cells.values() for c in s})
    if not steps or not cha_ids:
        return
    z = np.zeros((len(cha_ids), len(steps)))
    for j, s in enumerate(steps):
        for i, c in enumerate(cha_ids):
            v = cells[s].get(c, [0.0])
            z[i, j] = sum(v) / len(v)
    fig, ax = plt.subplots(figsize=(7, 5))
    im = ax.imshow(z, origin="lower", aspect="auto",
                   cmap="viridis", norm=LogNorm(vmin=max(z.min(), 1.0)))
    ax.set_xticks(range(len(steps)), [f"{s:g}" for s in steps])
    ax.set_yticks(range(len(cha_ids)), [str(c) for c in cha_ids], fontsize=7)
    ax.set_xlabel("N_E MiB (main arm)")
    ax.set_ylabel("CHA id (socket 1)")
    ax.set_title(f"SF_EVICTION heatmap, node {node}")
    fig.colorbar(im, ax=ax, label="delta (log scale)")
    fig.tight_layout()
    fig.savefig(figdir / f"sf_eviction_heatmap_node{node}.png", dpi=150)
    plt.close(fig)


# ---------------------------------------------------------------------------
# run-dir glue
# ---------------------------------------------------------------------------


def _write_merged_csv(run: Path, rows: list[dict]) -> None:
    csvdir = run / "csv"
    csvdir.mkdir(exist_ok=True)
    cols = ["node", "ctrl", "N_E_MiB", "rep", "cha", "event", "delta",
            "private_drop_pct", "private_p50_ns", "private_p90_ns"]
    with open(csvdir / "cha_dist.csv", "w", newline="") as f:
        f.write(",".join(cols) + "\n")
        for r in sorted(rows, key=lambda r: (
                int(r["node"]), str(r["ctrl"]),
                float(r["N_E_MiB"]), int(r["rep"]), int(r["cha"]),
                str(r["event"]))):
            f.write(",".join(str(r[c]) for c in cols) + "\n")


def _write_summary_csv(run: Path, rows: list[dict],
                       floors: dict[tuple[int, str], float],
                       n_active: int) -> None:
    cols = ["node", "ctrl", "N_E_MiB", "event", "total", "active_cha",
            "n_cha_90pct", "hhi", "gini", "top_cha_frac", "top_half_frac",
            "private_drop_pct"]
    with open(run / "csv" / "cha_dist_summary.csv", "w", newline="") as f:
        f.write(",".join(cols) + "\n")
        for node in sorted({int(r["node"]) for r in rows}):
            for ctrl in ("main", "clflush"):
                for step in sorted({round(float(r["N_E_MiB"]), 2)
                                    for r in rows if int(r["node"]) == node}):
                    drop = next((float(r["private_drop_pct"])
                                 for r in rows
                                 if int(r["node"]) == node
                                 and r["ctrl"] == "main"
                                 and round(float(r["N_E_MiB"]), 2) == step),
                                0.0)
                    for ev in EVENTS:
                        mp = _mean_per_cha(_rows_where(
                            rows, node=node, ctrl=ctrl, event=ev,
                            steps=(step,)))
                        st = distribution_stats(mp, floors[(node, ev)],
                                                n_active)
                        f.write(
                            f"{node},{ctrl},{step:g},{ev},"
                            f"{st['total']:.0f},{st['active_cha']},"
                            f"{st['n_cha_90pct']},{st['hhi']:.4f},"
                            f"{st['gini']:.4f},{st['top_cha_frac']:.4f},"
                            f"{st['top_half_frac']:.4f},{drop:.1f}\n")


def analyze(run: Path) -> dict:
    rows = _rows_for(run)
    payload = cha_dist_verdict(rows)
    if not rows:
        print("no cha-dist arm subdirs found", file=sys.stderr)
        return payload

    n_active = _n_active_from_pt(run, rows)

    # floors again (the summary needs them even when the verdict refused)
    floors: dict[tuple[int, str], float] = {}
    for node in sorted({int(r["node"]) for r in rows}):
        for ev in EVENTS:
            ctrl_rows = (_rows_where(rows, node=node, ctrl="clflush",
                                     event=ev) +
                         _rows_where(rows, node=node, ctrl="main", event=ev,
                                     steps=(0,)))
            floors[(node, ev)] = noise_floor([float(r["delta"])
                                              for r in ctrl_rows])

    # merged outputs (spec §6 layout)
    rawdir = run / "raw"
    rawdir.mkdir(exist_ok=True)
    for (node, ctrl), sub in sorted(_find_arms(run).items()):
        src = sub / "raw" / "run.log"
        if src.is_file():
            shutil.copyfile(src, rawdir / f"node{node}_{ctrl}.log")
    _write_merged_csv(run, rows)
    _write_summary_csv(run, rows, floors, n_active)

    for node in sorted({int(r["node"]) for r in rows}):
        _fig_per_cha(run, rows, node, floors[(node, PRIMARY)])
        _fig_heatmap(run, rows, node)

    # verdict.json with the spec §9 schema at the TOP level
    payload["n_active_cha_s1"] = n_active
    va = _victim_alloc_from_pt(run)
    if va:
        payload["victim_alloc"] = {f"node{n}_{c}": v
                                   for (n, c), v in sorted(va.items())}
    payload["noise_floor_rule"] = ("active iff delta > max(100, "
                                   "median_control + 5*MAD_control), "
                                   "controls = N_E=0 main + all clflush rows")
    with open(run / "verdict.json", "w") as f:
        json.dump(payload, f, indent=2)
        f.write("\n")

    # summary.md — the spec §10 reporting lines
    v = payload["verdict"]
    lines = ["# local_sf cha_dist — summary\n"]
    if v == "snc_cluster":
        lines += [
            "node2-allocated private-E pressure on socket1 shows a local-SF "
            "cliff at about 48 MiB, and the events concentrate on roughly "
            "half the socket's CHAs with a disjoint node3 mirror:",
            f"- 48 MiB per SNC cluster [verdict {v}]",
            f"- ~96 MiB per socket [inference, 2 clusters, node3 mirror ok]",
        ]
    elif v == "socket_spread":
        w = 48.0 * 1048576.0 / (n_active * 2048 * 64)
        lines += [
            "node2-allocated private-E pressure spreads over most socket-1 "
            "CHAs; the 48 MiB cliff is socket-scope, do not multiply by 2.",
            f"- apparent ways [inference]: 48 MiB / ({n_active} x 2048 x "
            f"64 B) ~= {w:.1f}",
        ]
    else:
        lines += [
            "node2-allocated private-E pressure on socket1 shows a local-SF "
            "cliff at about 48 MiB (per "
            "results/20260814_040348_local_sf_capacity/).",
            "- the per-CHA distribution did not cleanly identify the CHA "
            f"scope — verdict {v}; do not convert the cliff to ways.",
        ]
    for n_ in payload["notes"]:
        lines.append(f"- {n_}")
    if "victim_alloc" in payload:
        lines.append("- victim_alloc: " + ", ".join(
            f"{k}={v}" for k, v in sorted(payload["victim_alloc"].items())))
    (run / "summary.md").write_text("\n".join(lines) + "\n")
    return payload


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: analyze_local_sf_cha_dist.py $RUN", file=sys.stderr)
        return 2
    run = Path(sys.argv[1])
    if not run.is_dir():
        print(f"not a directory: {run}", file=sys.stderr)
        return 2
    analyze(run)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
