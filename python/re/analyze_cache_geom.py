#!/usr/bin/env python3
"""Analyze the cache-geometry re-test runs (PLAN.md sections 4-6).

Input: a run root ($RUN) containing llc_ways/, sf_size/, sf_llc_matrix/
subdirs, each with csv/*.csv and/or PT lines in report.txt / raw/*.log.

Produces per-suite figs (fig/*.png) and summaries, plus the merged
$RUN/summary.md and $RUN/verdict.json.

Only PT lines and CSVs are parsed — no human tables.

Usage:
    python3 python/re/analyze_cache_geom.py $RUN
"""
from __future__ import annotations

import sys
from collections import Counter
from pathlib import Path

from re_common import (append_subdir_summary, find_subdirs,
                       parse_pt, pt_lines_in, read_csv, write_verdict)

# ---------------------------------------------------------------------------
# pure verdict logic (unit-testable on synthetic rows)
# ---------------------------------------------------------------------------


def llc_ways_verdict(rows: list[dict]) -> dict:
    """Per-target median min_group over trials -> modal verdict.

    rows: csv rows with target_id, trial, min_group, evict_pct, verdict
          (or PT-parsed equivalents; target may be -1 = setup failure).
    Plan: estimate 15 expected; 14..16 accepted with a replacement-noise
    note; >18 or a wide target spread => inconclusive.
    """
    per_target: dict[int, list[int]] = {}
    refs: dict[str, float] = {}
    for r in rows:
        t = int(r.get("target_id", -1))
        if t < 0:
            for k in ("hot_ns", "llc_ns", "cold_ns"):
                if k in r:
                    refs[k] = float(r[k])
            continue
        per_target.setdefault(t, []).append(int(r.get("min_group", -1)))

    if not per_target:
        return {"suite": "cache_geom", "mode": "llc_ways",
                "llc_ways_estimate": None, "verdict": "inconclusive",
                "fit_score": 0.0,
                "notes": ["no llc-ways rows (setup failure recorded?)"]}

    est = {t: int(sorted(v)[len(v) // 2]) for t, v in per_target.items()}
    modal, count = Counter(est.values()).most_common(1)[0]
    spread = max(est.values()) - min(est.values())
    notes = []
    for k, v in refs.items():
        notes.append(f"ref {k}={v:.0f} ns")
    if "hot_ns" in refs and "llc_ns" in refs and "cold_ns" in refs:
        if not (refs["hot_ns"] < refs["llc_ns"] < refs["cold_ns"]):
            notes.append("refs violate hot<llc<cold (cldemote gate)")
    n_bad = sum(1 for v in est.values() if v > 18)
    verdict = "ok" if 14 <= modal <= 16 else "edge"
    if modal > 18 or spread > 2 or n_bad > len(est) // 3 or "cldemote gate" in "".join(notes):
        verdict = "inconclusive"
    if 14 <= modal <= 16:
        notes.append("estimate inside 14..16: replacement noise may move the "
                     "knee +-1 (pseudo-LRU at the way count)")
    elif modal > 0:
        notes.append(f"modal estimate {modal} is NOT the 15-way signature — "
                     "on this SKU the eviction cliff is allocation-dependent "
                     "(see the run README's machine findings)")
    return {"suite": "cache_geom", "mode": "llc_ways",
            "llc_ways_estimate": modal, "verdict": verdict,
            "target_estimates": est, "spread": spread,
            "n_targets": len(est), "refs": refs, "fit_score": 0.0,
            "notes": notes}


def sf_size_thresholds(rows: list[dict]) -> dict:
    """Per (group,target) drop curve -> the apparent SF-way threshold.

    sf_threshold = first n (ascending) with drop_pct >= 90. Reported only
    when it is stable across targets; otherwise the full curve is kept and
    the verdict is inconclusive (the plan's requirement).
    """
    per_key: dict[tuple[int, int], list[tuple[float, float]]] = {}
    refs: dict[str, float] = {}
    for r in rows:
        g = int(r.get("group", r.get("group_id", -1)))
        t = int(r.get("target_id", r.get("target", -1)))
        if t < 0:
            for k in ("hot_ns", "llc_ns", "cold_ns"):
                if k in r:
                    refs[k] = float(r[k])
            continue
        n = float(r.get("n_private_e", -1))
        if n < 0:
            continue
        per_key.setdefault((g, t), []).append((n, float(r.get("drop_pct", 0.0))))

    thresh = {}
    curves = {}
    for k, pts in per_key.items():
        pts.sort()
        curves[k] = pts
        t = None
        for n, drop in pts:
            if drop >= 90.0:
                t = int(n)
                break
        thresh[k] = t  # None = never dropped
    got = [t for t in thresh.values() if t is not None]
    stable = len(got) >= max(1, len(thresh) // 2) and max(got) - min(got) <= 4
    sf_ways = None
    verdict = "inconclusive"
    notes = []
    if got and stable:
        sf_ways = int(sorted(got)[len(got) // 2])
        verdict = "apparent_sf_ways" if sf_ways > 15 else "l2_or_llc_confound"
        notes.append(f"apparent threshold {sf_ways} over {len(got)}/{len(thresh)} targets")
    elif got:
        notes.append(f"thresholds unstable across targets: {got}")
    else:
        notes.append("no target ever reached 90 % drop in the 0..40 sweep")
    return {"suite": "cache_geom", "mode": "sf_size",
            "sf_threshold": sf_ways, "verdict": verdict,
            "thresholds": {f"{g}/{t}": v for (g, t), v in thresh.items()},
            "curves": {f"{g}/{t}": pts for (g, t), pts in curves.items()},
            "refs": refs, "fit_score": 0.0, "notes": notes}


def _r2(xs: list[float], ys: list[float]) -> float:
    """R^2 of a plain least-squares line fit."""
    n = len(xs)
    if n < 2:
        return 0.0
    mx = sum(xs) / n
    my = sum(ys) / n
    num = den = 0.0
    for x, y in zip(xs, ys):
        num += (x - mx) * (y - my)
        den += (x - mx) ** 2
    if den == 0:
        return 0.0
    b = num / den
    a = my - b * mx
    ss_res = sum((y - (a + b * x)) ** 2 for x, y in zip(xs, ys))
    ss_tot = sum((y - my) ** 2 for y in ys)
    return 1.0 - ss_res / ss_tot if ss_tot > 0 else 0.0


def matrix_model_fit(rows: list[dict]) -> dict:
    """Fit the SF/LLC 2-D matrix to the three boundary models.

    rows: target_kind (llc|private_e), n_ed, n_td, drop_pct.
    H0 independent:   private_e drops on n_ed only, llc on n_td only.
    H1 shared_total:  both kinds drop on n_ed + n_td.
    H2 shared_partial: drop on a*n_ed + b*n_td (a,b fitted per kind).
    The best model is the one with the highest pooled R^2; a weak best
    (< 0.5) is inconclusive. Requires BOTH target kinds (the plan forbids
    single-curve verdicts).
    """
    kinds = {str(r.get("target_kind")) for r in rows}
    if len(kinds & {"llc", "private_e"}) < 2:
        return {"suite": "cache_geom", "mode": "sf_llc_matrix",
                "best_model": "inconclusive", "fit_score": 0.0,
                "notes": ["need both target kinds (llc and private_e); "
                          "single-curve verdicts are not allowed"]}
    ed: dict[str, list[float]] = {}
    td: dict[str, list[float]] = {}
    y: dict[str, list[float]] = {}
    for r in rows:
        k = str(r.get("target_kind"))
        if k not in ("llc", "private_e"):
            continue
        ed.setdefault(k, []).append(float(r.get("n_ed", 0)))
        td.setdefault(k, []).append(float(r.get("n_td", 0)))
        y.setdefault(k, []).append(float(r.get("drop_pct", 0.0)))

    scores: dict[str, float] = {}
    # independent: llc -> n_td, private_e -> n_ed
    r2 = []
    for k in ("llc", "private_e"):
        xs = td[k] if k == "llc" else ed[k]
        r2.append(_r2(xs, y[k]))
    scores["independent"] = sum(r2) / len(r2)
    r2 = []
    for k in ("llc", "private_e"):
        xs = [e + t for e, t in zip(ed[k], td[k])]
        r2.append(_r2(xs, y[k]))
    scores["shared_total"] = sum(r2) / len(r2)

    # shared_partial: grid-search a in [0,1] for the best per-kind mix, with
    # each kind allowed its own (a, b) — the "slanted boundary" case.
    r2 = []
    for k in ("llc", "private_e"):
        best = 0.0
        for a10 in range(0, 11):
            a = a10 / 10.0
            xs = [a * e + (1.0 - a) * t for e, t in zip(ed[k], td[k])]
            best = max(best, _r2(xs, y[k]))
        r2.append(best)
    scores["shared_partial"] = sum(r2) / len(r2)

    best_score = max(scores.values())
    # the shared_partial grid subsumes the simpler hypotheses (a=1 and a=0
    # are grid points), so it always ties or overfits slightly; pick the
    # SIMPLEST model within 0.05 of the best score (preference order).
    pref = ["independent", "shared_total", "shared_partial"]
    best = next(m for m in pref if scores[m] >= best_score - 0.05)
    score = scores[best]
    verdict = best if score >= 0.5 else "inconclusive"
    notes = [f"R2: " + ", ".join(f"{m}={s:.2f}" for m, s in scores.items())]
    if verdict == "inconclusive":
        notes.append("best model below the 0.5 fit floor")
    else:
        notes.append(f"{best} within 0.05 of the best score "
                     f"({best_score:.2f}) — simplest hypothesis wins")
    return {"suite": "cache_geom", "mode": "sf_llc_matrix",
            "best_model": verdict, "fit_score": round(score, 3),
            "model_scores": {m: round(s, 3) for m, s in scores.items()},
            "notes": notes}


# ---------------------------------------------------------------------------
# data loading + plots
# ---------------------------------------------------------------------------


def _load(sub: Path, csv_name: str, filter_mode: str | None = None) -> list[dict]:
    rows = read_csv(sub / "csv" / csv_name)
    if rows:
        return rows
    rows = []
    for line in pt_lines_in(sub):
        d = parse_pt(line)
        if filter_mode and d.get("mode") != filter_mode:
            continue
        rows.append(d)
    return rows


def _plot_llc_ways(sub: Path, res: dict) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return
    est = res.get("target_estimates", {})
    if not est:
        return
    figdir = sub / "fig"
    figdir.mkdir(exist_ok=True)
    vals = sorted(est.values())
    fig, ax = plt.subplots(figsize=(7, 4))
    ax.hist(vals, bins=range(min(vals) - 1, max(vals) + 2, 1),
            color="#377eb8", edgecolor="white")
    ax.axvline(15, color="#e41a1c", ls="--", lw=1, label="K25 claim: 15")
    ax.set_xlabel("minimal eviction-group size (per target, median over trials)")
    ax.set_ylabel("targets")
    ax.set_title("llc-ways: modal estimate "
                 + (str(res.get("llc_ways_estimate")) if res.get("llc_ways_estimate") else "?"))
    ax.legend()
    fig.tight_layout()
    fig.savefig(figdir / "llc_ways.png", dpi=150)
    plt.close(fig)


def _plot_sf_size(sub: Path, res: dict) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return
    curves = res.get("curves", {})
    if not curves:
        return
    figdir = sub / "fig"
    figdir.mkdir(exist_ok=True)
    fig, ax = plt.subplots(figsize=(7, 4))
    for key, pts in curves.items():
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        ax.plot(xs, ys, "-o", ms=3, lw=1, alpha=0.7,
                label=f"target {key.split('/')[-1]}")
    ax.axhline(90, color="#e41a1c", ls="--", lw=1, label="90 % drop")
    ax.set_xlabel("n_private_e (congruent private-E candidates)")
    ax.set_ylabel("drop %")
    ax.set_title("sf-size sweep (apparent local-SF ways)")
    if len(curves) <= 12:
        ax.legend(fontsize=7)
    fig.tight_layout()
    fig.savefig(figdir / "sf_size.png", dpi=150)
    plt.close(fig)


def _plot_matrix(sub: Path, rows: list[dict]) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return
    figdir = sub / "fig"
    figdir.mkdir(exist_ok=True)
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.5))
    for ax, kind in zip(axes, ("private_e", "llc")):
        grid = {}
        for r in rows:
            if str(r.get("target_kind")) != kind:
                continue
            grid[(int(r["n_ed"]), int(r["n_td"]))] = float(r["drop_pct"])
        if not grid:
            continue
        eds = sorted({k[0] for k in grid})
        tds = sorted({k[1] for k in grid})
        import numpy as np  # noqa: F401 (numpy ships with matplotlib)
        z = np.full((len(tds), len(eds)), np.nan)
        for (e, t), v in grid.items():
            z[tds.index(t), eds.index(e)] = v
        im = ax.imshow(z, origin="lower", aspect="auto", vmin=0, vmax=100,
                       cmap="viridis",
                       extent=[min(eds), max(eds), min(tds), max(tds)])
        ax.set_title(f"target = {kind}")
        ax.set_xlabel("n_ed (private-E)")
        ax.set_ylabel("n_td (LLC)")
        fig.colorbar(im, ax=ax, label="drop %")
    fig.tight_layout()
    fig.savefig(figdir / "sf_llc_matrix.png", dpi=150)
    plt.close(fig)


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------


def analyze(run: Path) -> int:
    any_found = False
    for sub in find_subdirs(run, "llc_ways"):
        any_found = True
        res = llc_ways_verdict(_load(sub, "llc_ways.csv", "llc_ways"))
        write_verdict(run, sub, res)
        _plot_llc_ways(sub, res)
        append_subdir_summary(sub, f"## llc-ways\n\n"
                              f"- estimate: {res.get('llc_ways_estimate')}\n"
                              f"- verdict: {res['verdict']}\n")





    for sub in find_subdirs(run, "sf_llc_matrix"):
        any_found = True
        rows = _load(sub, "sf_llc_matrix.csv", "sf_llc_matrix")
        res = matrix_model_fit(rows)
        write_verdict(run, sub, res)
        _plot_matrix(sub, rows)
        append_subdir_summary(sub, f"## sf-llc-matrix\n\n"
                              f"- best_model: {res['best_model']}\n"
                              f"- fit_score: {res['fit_score']}\n")





    for sub in find_subdirs(run, "sf_size"):
        # skip the sf_size prefix clash with nothing else — plain order
        any_found = True
        res = sf_size_thresholds(_load(sub, "sf_size.csv", "sf_size"))
        write_verdict(run, sub, res)
        _plot_sf_size(sub, res)
        append_subdir_summary(sub, f"## sf-size\n\n"
                              f"- threshold: {res.get('sf_threshold')}\n"
                              f"- verdict: {res['verdict']}\n")





    if not any_found:
        print(f"no cache_geom subdirs (llc_ways*/sf_size*/sf_llc_matrix*) under {run}")
        return 1
    return 0


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__)
        return 2
    return analyze(Path(argv[1]))


if __name__ == "__main__":
    sys.exit(main(sys.argv))
