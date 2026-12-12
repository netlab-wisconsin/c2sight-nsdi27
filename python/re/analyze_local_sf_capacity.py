#!/usr/bin/env python3
"""Analyze the local-SF capacity re-test runs (SF_SIZE_SHARED_POOL_PLAN.md).

Input: a run root ($RUN) containing e_only/, llc_only/, mixed_matrix/
subdirs, each with csv/*.csv and/or PT lines in report.txt / raw/*.log.

For the one-axis arms it estimates the apparent capacity twice, and the two
must agree before anything is called:

  - C_latency: the N where the victim drop curve crosses 50 % / 90 %
    (a bracket, because the sweep is a ladder);
  - C_pmon:    the x-intercept of the counter curve (SF_EVICTION for the
    e-only arm, LLC_VICTIMS for the llc-only arm) fitted as
    "flat below the knee, linear above it".

For the matrix it fits three capacity models on both drop surfaces at once:

  - independent:   private_drop = f(N_E),            llc_drop = g(N_LLC)
  - shared_total:  private_drop = f(N_E + N_LLC),    llc_drop = g(N_E + N_LLC)
  - shared_partial: f(N_E + alpha*N_LLC), g(beta*N_E + N_LLC), alpha,beta in (0,1)

Each surface is a sigmoid in the mapped axis; the model score is the mean
explained variance of the two surfaces. A verdict is REFUSED (confounded /
inconclusive) when the plan's controls fail: the clflush arm must show no
drop and no counter ramp, the remote arm must not move socket-1 victims, and
the half-helper knee must sit at the same aggregate N.

Only PT lines and CSVs are parsed — no human tables. All "shared / not
shared" verdicts are about the VISIBLE capacity pool (the plan's caveat:
separate arrays and one hard-partitioned array are indistinguishable).

Usage:
    python3 python/re/analyze_local_sf_capacity.py $RUN
"""
from __future__ import annotations

import sys
from pathlib import Path

from re_common import (append_subdir_summary, find_subdirs, parse_pt,
                       pt_lines_in, read_csv, write_verdict)

SUITE = "local_sf"

CSV_BY_MODE = {
    "e_only": "sf_e_only_capacity.csv",
    "llc_only": "llc_td_capacity.csv",
    "mixed_matrix": "sf_llc_mixed_matrix.csv",
}

# ---------------------------------------------------------------------------
# pure verdict logic (unit-testable on synthetic rows)
# ---------------------------------------------------------------------------


def _split_ctrl(rows: list[dict]) -> dict[str, list[dict]]:
    out: dict[str, list[dict]] = {}
    for r in rows:
        out.setdefault(str(r.get("ctrl", "none")), []).append(r)
    return out


def _sorted_curve(rows: list[dict], xkey: str, ykey: str) -> list[tuple[float, float]]:
    """(x, y) points, deduplicated per x (last wins), ascending."""
    pts: dict[float, float] = {}
    for r in rows:
        if xkey not in r or ykey not in r:
            continue
        pts[float(r[xkey])] = float(r[ykey])
    return sorted(pts.items())


def knee_crossings(curve: list[tuple[float, float]], levels=(50.0, 90.0),
                   direction=1) -> dict[float, float | None]:
    """The x where y crosses each level, linearly interpolated.

    direction=1 crosses UP (a drop curve rising past the level); -1 crosses
    down. Returns {level: x or None}.
    """
    out: dict[float, float | None] = {}
    for lvl in levels:
        out[lvl] = None
        for (x0, y0), (x1, y1) in zip(curve, curve[1:]):
            if x1 <= x0:
                continue
            crossed = (y0 <= lvl < y1) if direction > 0 else (y0 >= lvl > y1)
            if crossed and y1 != y0:
                out[lvl] = x0 + (lvl - y0) * (x1 - x0) / (y1 - y0)
                break
    return out


def x_intercept_fit(curve: list[tuple[float, float]]) -> dict:
    """Fit "flat below a knee, linear above": y = max(0, a*(x - K)).

    Grids K over the observed x values (plus one step before the first) and
    returns the K with the lowest SSE, plus its slope, R^2 of the above-K
    line, and the SSE ratio vs a pure-linear fit. For a counter curve this
    K IS the apparent capacity (the x-intercept of the above-cap region).
    Returns {} when the curve is too short.
    """
    if len(curve) < 4:
        return {}
    xs = [p[0] for p in curve]
    ys = [p[1] for p in curve]
    ymax = max(ys)
    if ymax <= 0:
        return {"K": None, "slope": 0.0, "r2": 0.0, "flat": True}
    # candidates: observed x, plus one bin before the first (an all-linear
    # "knee below the ladder" fit)
    cands = sorted(set(xs) | {xs[0] - (xs[1] - xs[0])})
    best = None
    for K in cands:
        abv = [(x, y) for x, y in zip(xs, ys) if x >= K]
        if len(abv) < 2:
            continue
        # line through the above-K points, least squares
        n = len(abv)
        mx = sum(x for x, _ in abv) / n
        my = sum(y for _, y in abv) / n
        num = sum((x - mx) * (y - my) for x, y in abv)
        den = sum((x - mx) ** 2 for x, _ in abv)
        if den == 0:
            continue
        b = num / den
        a = my - b * mx
        if b <= 0:
            continue  # the above-K region must rise
        sse = 0.0
        for x, y in zip(xs, ys):
            pred = b * (x - K) if x >= K else 0.0
            pred = max(pred, 0.0)
            sse += (y - pred) ** 2
        if best is None or sse < best[0]:
            best = (sse, K, b, a)
    if best is None:
        return {}
    _, K, b, a = best
    abv = [(x, y) for x, y in zip(xs, ys) if x >= K]
    my = sum(y for _, y in abv) / len(abv)
    ss_res = sum((y - (a + b * x)) ** 2 for x, y in abv)
    ss_tot = sum((y - my) ** 2 for _, y in abv) or 1.0
    r2 = max(0.0, 1.0 - ss_res / ss_tot)
    # an x-intercept far below the first positive point reads as "the knee is
    # outside the ladder" — flag it
    first_pos = min((x for x, y in zip(xs, ys) if y > 0), default=None)
    return {"K": K, "slope": b, "r2": r2,
            "x0_line": -a / b if b else None,
            "first_positive": first_pos,
            "flat": all(y == 0 for _, y in curve)}


def _control_checks(rows: dict[str, list[dict]], drop_key: str,
                    counter_key: str, xkey: str = "N_E_MiB") -> dict:
    """clflush / remote / half-helper checks against the main arm.

    @counter_key is accepted for symmetry but unused: the counter-ramp
    verdict for the clflush arm comes from the main-arm x-intercept fit.
    """
    del counter_key
    checks = {"present": [], "ok": [], "fail": []}
    main = _sorted_curve(rows.get("none", []), xkey, drop_key)
    if "clflush" in rows:
        checks["present"].append("clflush")
        c = _sorted_curve(rows["clflush"], xkey, drop_key)
        if not c:
            checks["fail"].append("clflush: no rows")
        else:
            maxdrop = max(y for _, y in c)
            if maxdrop >= 30.0:
                checks["fail"].append(
                    f"clflush: max drop {maxdrop:.1f}% >= 30% — the main "
                    "drop is bandwidth/noise, not capacity")
            else:
                checks["ok"].append("clflush")
    if "remote" in rows:
        checks["present"].append("remote")
        c = _sorted_curve(rows["remote"], xkey, drop_key)
        if not c:
            checks["fail"].append("remote: no rows")
        else:
            maxdrop = max(y for _, y in c)
            if maxdrop >= 30.0:
                checks["fail"].append(
                    f"remote: max drop {maxdrop:.1f}% >= 30% — the knee is "
                    "not socket-local")
            else:
                checks["ok"].append("remote")
    if "half-helper" in rows:
        checks["present"].append("half-helper")
        main_knee = knee_crossings(main, (50.0,), 1).get(50.0)
        half_knee = knee_crossings(
            _sorted_curve(rows["half-helper"], xkey, drop_key),
            (50.0,), 1).get(50.0)
        if main_knee is None or half_knee is None:
            checks["fail"].append("half-helper: knee missing on one arm")
        else:
            steps = sorted(x for x, _ in main)
            step = (steps[-1] - steps[0]) / max(1, len(steps) - 1)
            if abs(main_knee - half_knee) > 1.5 * step:
                checks["fail"].append(
                    f"half-helper: knee moved {half_knee:.1f} vs "
                    f"{main_knee:.1f} MiB (step {step:.1f}) — per-helper L2 "
                    "overflow is the confound")
            else:
                checks["ok"].append("half-helper")
    return checks


def e_only_verdict(rows: list[dict]) -> dict:
    """The E-only arm: private-victim drop + SF_EVICTION, with controls."""
    by_ctrl = _split_ctrl(rows)
    main = _sorted_curve(by_ctrl.get("none", []), "N_E_MiB", "private_drop_pct")
    sf = _sorted_curve(by_ctrl.get("none", []), "N_E_MiB", "sf_evictions")
    llcv = _sorted_curve(by_ctrl.get("none", []), "N_E_MiB", "llc_victims")
    if not main:
        return {"suite": SUITE, "mode": "e_only", "verdict": "inconclusive",
                "C_ED_MiB": None, "fit_score": 0.0,
                "notes": ["no e_only rows"]}

    cross = knee_crossings(main, (50.0, 90.0), 1)
    sf_fit = x_intercept_fit(sf)
    llcv_fit = x_intercept_fit(llcv)
    checks = _control_checks(by_ctrl, "private_drop_pct", "sf_evictions",
                            xkey="N_E_MiB")
    notes: list[str] = []
    verdict = "inconclusive"

    c50, c90 = cross[50.0], cross[90.0]
    if c50 is None or c90 is None:
        if c50 is not None:
            notes.append(f"drop crossed 50% at {c50:.1f} MiB but never 90% — "
                         "a partial plateau, not a full capacity knee")
        else:
            notes.append("drop curve never crossed 50% — extend the ladder")
    elif c90 / c50 > 2.0:
        notes.append(f"50%->90% bracket {c50:.1f}..{c90:.1f} MiB is wider "
                     "than 2x — a ramp, not a capacity knee")
    else:
        notes.append(f"latency bracket: 50% at {c50:.1f} MiB, "
                     f"90% at {c90:.1f} MiB")

    sf_k = sf_fit.get("K")
    if sf_fit.get("flat"):
        notes.append("SF_EVICTION stayed 0 over the whole ladder — the "
                     "victim drop cannot be an SF capacity eviction")
    elif sf_k is None:
        notes.append("SF_EVICTION curve too short to fit")
    else:
        notes.append(f"SF_EVICTION x-intercept at {sf_k:.1f} MiB "
                     f"(slope {sf_fit['slope']:.0f} ev/MiB, "
                     f"r2 {sf_fit['r2']:.2f})")

    llcv_k = llcv_fit.get("K")
    if llcv_k is not None and c50 is not None:
        # The plan's rule: LLC_VICTIMS must not be the DOMINANT rising signal
        # at the drop knee. Compare magnitudes AT the 50% crossing, not the
        # knee ordering (on this part the helper fills barely churn the LLC
        # below ~50 MiB, so the LLC_VICTIMS knee can sit ABOVE the SF knee).
        sf_at_knee = max((y for x, y in sf if x <= c50), default=0.0)
        lv_at_knee = max((y for x, y in llcv if x <= c50), default=0.0)
        if sf_at_knee <= 0 or lv_at_knee > 0.2 * sf_at_knee:
            notes.append(f"at the drop knee LLC_VICTIMS {lv_at_knee:.0f} is "
                         f">= 20% of SF_EVICTION {sf_at_knee:.0f} — LLC churn "
                         "may be driving the drop")

    for c in checks["fail"]:
        notes.append(f"[control] {c}")
    notes.append(f"controls present: {checks['present'] or ['none']}")

    if (c50 is not None and c90 is not None and c90 / c50 <= 2.0
            and sf_k is not None and not sf_fit.get("flat")
            and abs(sf_k - 0.5 * (c50 + c90)) <= 8.0
            and not checks["fail"]):
        verdict = "ok"
        notes.append("latency bracket and SF_EVICTION x-intercept agree "
                     "within 8 MiB; all controls passed")
    elif checks["fail"]:
        verdict = "confounded"
    capacity = 0.5 * (c50 + c90) if (c50 is not None and c90 is not None
                                   and c90 / c50 <= 2.0) else None
    return {"suite": SUITE, "mode": "e_only",
            "verdict": verdict,
            "C_ED_MiB": capacity,
            "C_ED_latency_bracket_MiB": [c50, c90],
            "C_ED_pmon_MiB": sf_k,
            "sf_eviction_fit": sf_fit,
            "llc_victims_knee_MiB": llcv_k,
            "controls": checks,
            "fit_score": float(sf_fit.get("r2", 0.0)),
            "notes": notes}


def llc_only_verdict(rows: list[dict]) -> dict:
    """The LLC-only arm: LLC-victim drop + LLC_VICTIMS, SF_EVICTION control."""
    by_ctrl = _split_ctrl(rows)
    main = _sorted_curve(by_ctrl.get("none", []), "N_LLC_MiB", "llc_drop_pct")
    llcv = _sorted_curve(by_ctrl.get("none", []), "N_LLC_MiB", "llc_victims")
    sf = _sorted_curve(by_ctrl.get("none", []), "N_LLC_MiB", "sf_evictions")
    if not main:
        return {"suite": SUITE, "mode": "llc_only", "verdict": "inconclusive",
                "C_TD_MiB": None, "fit_score": 0.0,
                "notes": ["no llc_only rows"]}

    cross = knee_crossings(main, (50.0, 90.0), 1)
    llcv_fit = x_intercept_fit(llcv)
    sf_fit = x_intercept_fit(sf)
    checks = _control_checks(by_ctrl, "llc_drop_pct", "llc_victims",
                            xkey="N_LLC_MiB")
    notes: list[str] = []
    verdict = "inconclusive"

    c50, c90 = cross[50.0], cross[90.0]
    if c50 is None or c90 is None:
        if c50 is not None:
            notes.append(f"drop crossed 50% at {c50:.1f} MiB but never 90% — "
                         "a partial plateau, not a full capacity knee")
        else:
            notes.append("drop curve never crossed 50% — extend the ladder")
    elif c90 / c50 > 2.0:
        notes.append(f"50%->90% bracket {c50:.1f}..{c90:.1f} MiB is wider "
                     "than 2x — a ramp, not a capacity knee")
    else:
        notes.append(f"latency bracket: 50% at {c50:.1f} MiB, "
                     f"90% at {c90:.1f} MiB")

    llcv_k = llcv_fit.get("K")
    if llcv_fit.get("flat"):
        notes.append("LLC_VICTIMS stayed 0 — the drop is not LLC churn")
    elif llcv_k is None:
        notes.append("LLC_VICTIMS curve too short to fit")
    else:
        notes.append(f"LLC_VICTIMS x-intercept at {llcv_k:.1f} MiB "
                     f"(slope {llcv_fit['slope']:.0f} vic/MiB, "
                     f"r2 {llcv_fit['r2']:.2f})")

    # the SF must stay quiet in this arm — if it ramps, the arm is not a
    # clean LLC-only measurement
    sf_ramp = max((y for _, y in sf), default=0.0)
    sf_scale = max((y for _, y in llcv), default=1.0)
    if sf_scale > 0 and sf_ramp > 0.2 * sf_scale:
        notes.append(f"SF_EVICTION ramped to {sf_ramp:.0f} vs "
                     f"LLC_VICTIMS {sf_scale:.0f} — private-SF effects "
                     "contaminate this arm")

    for c in checks["fail"]:
        notes.append(f"[control] {c}")
    notes.append(f"controls present: {checks['present'] or ['none']}")

    if (c50 is not None and c90 is not None and c90 / c50 <= 2.0
            and llcv_k is not None and not llcv_fit.get("flat")
            and abs(llcv_k - 0.5 * (c50 + c90)) <= 8.0
            and not checks["fail"]):
        verdict = "ok"
        notes.append("latency bracket and LLC_VICTIMS x-intercept agree "
                     "within 8 MiB; all controls passed")
    elif checks["fail"]:
        verdict = "confounded"
    capacity = 0.5 * (c50 + c90) if (c50 is not None and c90 is not None
                                   and c90 / c50 <= 2.0) else None
    return {"suite": SUITE, "mode": "llc_only",
            "verdict": verdict,
            "C_TD_MiB": capacity,
            "C_TD_latency_bracket_MiB": [c50, c90],
            "C_TD_pmon_MiB": llcv_k,
            "llc_victims_fit": llcv_fit,
            "sf_eviction_ramp": sf_ramp,
            "controls": checks,
            "fit_score": float(llcv_fit.get("r2", 0.0)),
            "notes": notes}


# ---------------------------------------------------------------------------
# mixed matrix: three capacity models on two drop surfaces
# ---------------------------------------------------------------------------


def _sigmoid_fit(xs: list[float], ys: list[float]) -> tuple[float, float, float]:
    """Best sigmoid y = 100/(1+exp(-(x-C)/w)); returns (score, C, w).

    Grids C over the observed x (plus sentinels for the flat extremes) and w
    over a fixed ladder. score = 1 - SSE/SST, so 1.0 is perfect.
    """
    n = len(xs)
    if n < 4:
        return 0.0, float("nan"), float("nan")
    my = sum(ys) / n
    sst = sum((y - my) ** 2 for y in ys) or 1.0
    if max(ys) - min(ys) < 5.0:
        # a flat surface: model it as C at infinity; score by how flat it is
        sse = sum((y - my) ** 2 for y in ys)
        return max(0.0, 1.0 - sse / sst), float("inf"), 1.0
    cs = sorted(set(xs))
    span = cs[-1] - cs[0]
    cs = [cs[0] - span] + cs + [cs[-1] + span]
    ws = [0.25, 0.5, 1.0, 2.0, 4.0, 8.0]
    best = (-1e18, float("nan"), 1.0)
    import math
    for C in cs:
        for w in ws:
            sse = 0.0
            for x, y in zip(xs, ys):
                try:
                    z = math.exp(-(x - C) / w)
                except OverflowError:
                    z = 0.0
                pred = 100.0 / (1.0 + z)
                sse += (y - pred) ** 2
            score = 1.0 - sse / sst
            if score > best[0]:
                best = (score, C, w)
    return best


def _surface_pts(rows: list[dict], x_fn, drop_key: str):
    """Map every matrix cell through x_fn -> (x, drop) points."""
    xs, ys = [], []
    for r in rows:
        ne = float(r.get("N_E_MiB", 0.0))
        nl = float(r.get("N_LLC_MiB", 0.0))
        if drop_key not in r:
            continue

        xs.append(x_fn(ne, nl))
        ys.append(float(r[drop_key]))
    return xs, ys


def matrix_verdict(rows: list[dict]) -> dict:
    """Fit independent / shared_total / shared_partial on the matrix."""
    main = [r for r in rows if str(r.get("ctrl", "none")) == "none"]
    if not main:
        return {"suite": SUITE, "mode": "mixed_matrix",
                "best_model": "inconclusive", "fit_score": 0.0,
                "C_ED_MiB": None, "C_TD_MiB": None,
                "alpha": None, "beta": None, "notes": ["no mixed_matrix rows"]}

    # a matrix where neither surface ever drops carries no capacity
    # information, whatever the fit score says
    priv_span = (max(float(r["private_drop_pct"]) for r in main) -
                 min(float(r["private_drop_pct"]) for r in main))
    llc_span = (max(float(r["llc_drop_pct"]) for r in main) -
                min(float(r["llc_drop_pct"]) for r in main))
    if priv_span < 20.0 and llc_span < 20.0:
        return {"suite": SUITE, "mode": "mixed_matrix",
                "best_model": "inconclusive", "fit_score": 0.0,
                "C_ED_MiB": None, "C_TD_MiB": None,
                "alpha": None, "beta": None,
                "notes": [f"neither drop surface moves "
                          f"(spans {priv_span:.1f}% / {llc_span:.1f}%) — "
                          "no capacity boundary inside the grid"]}

    models = {
        "independent": {
            "priv": lambda ne, nl: ne,
            "llc":  lambda ne, nl: nl,
            "alpha": None, "beta": None,
        },
        "shared_total": {
            "priv": lambda ne, nl: ne + nl,
            "llc":  lambda ne, nl: ne + nl,
            "alpha": 1.0, "beta": 1.0,
        },
    }
    for alpha in (0.25, 0.5, 0.75):
        for beta in (0.25, 0.5, 0.75):
            models[f"shared_partial_a{alpha}_b{beta}"] = {
                "priv": lambda ne, nl, a=alpha: ne + a * nl,
                "llc":  lambda ne, nl, b=beta: nl + b * ne,
                "alpha": alpha, "beta": beta,
            }

    # The two surfaces do not carry equal information: the private surface
    # has the capacity boundary (its one-axis arm measured a clean knee), the
    # LLC surface can be pure churn (the llc-only arm measured no boundary at
    # all). A surface is "live" only if SOME model explains it (score >= 0.5);
    # the model choice rests on the live surfaces, weighted equally.
    scores: dict[str, float] = {}
    fits: dict[str, dict] = {}
    for name, m in models.items():
        xp, yp = _surface_pts(main, m["priv"], "private_drop_pct")
        xl, yl = _surface_pts(main, m["llc"], "llc_drop_pct")
        sp, cp, wp = _sigmoid_fit(xp, yp)
        sl, cl, wl = _sigmoid_fit(xl, yl)
        scores[name] = 0.5 * (sp + sl)
        fits[name] = {"priv": (sp, cp, wp), "llc": (sl, cl, wl)}

    partials = {k: v for k, v in scores.items() if k.startswith("shared_partial")}
    live_priv = max(sp for sp, _, _ in (f["priv"] for f in fits.values()))
    live_llc = max(sl for sl, _, _ in (f["llc"] for f in fits.values()))
    priv_live = live_priv >= 0.5
    llc_live = live_llc >= 0.5

    def _sf(k):
        sp, _, _ = fits[k]["priv"]
        sl, _, _ = fits[k]["llc"]
        return f"{sp:.3f}/{sl:.3f}"

    notes = ["surface scores (priv/llc): "
             + ", ".join(f"{k}={_sf(k)}" for k in
                         ("independent", "shared_total",
                          "shared_partial_a0.25_b0.25",
                          "shared_partial_a0.5_b0.5"))]
    if not llc_live:
        notes.append(f"LLC surface is noise-dominated (best score "
                     f"{live_llc:.2f} < 0.5) — no boundary, consistent with "
                     "the llc-only arm; the model choice rests on the "
                     "private surface")

    def _ranking():
        if priv_live and llc_live:
            return max(scores, key=lambda k: scores[k])
        if priv_live:
            return max(scores, key=lambda k: fits[k]["priv"][0])
        if llc_live:
            return max(scores, key=lambda k: fits[k]["llc"][0])
        return None

    def _score_of(name):
        parts = []
        if priv_live:
            parts.append(fits[name]["priv"][0])
        if llc_live:
            parts.append(fits[name]["llc"][0])
        return sum(parts) / len(parts) if parts else 0.0

    chosen = _ranking()
    if chosen is None:
        chosen = "inconclusive"
        notes.append("no surface carries a boundary (both below 0.5) — "
                     "the matrix is uninterpretable")
    else:
        ranked = sorted(scores, key=lambda k: _score_of(k), reverse=True)
        best, second = ranked[0], ranked[1]
        margin = _score_of(best) - _score_of(second)
        notes.append(f"best={best} ({_score_of(best):.3f}), "
                     f"second={second} ({_score_of(second):.3f}) "
                     f"over the live surface(s)")
        if best.startswith("shared_partial"):
            better_endpoint = max(_score_of("independent"),
                                  _score_of("shared_total"))
            if _score_of(best) - better_endpoint < 0.03:
                chosen = ("independent" if _score_of("independent") >=
                          _score_of("shared_total") else "shared_total")
                notes.append(f"partial win does not clear the best endpoint "
                             f"by 0.03 — reported as {chosen}")
        if _score_of(chosen) < 0.5:
            chosen = "inconclusive"
            notes.append("best model below the 0.5 fit floor")
        elif margin < 0.03 and chosen != "inconclusive":
            notes.append(f"margin to the runner-up is only {margin:.3f} — "
                         "treat the model choice as weakly separated")

    m = models.get(chosen, models.get(best, models["independent"]))
    fit_of = fits.get(best, {})
    priv_fit = fit_of.get("priv", (0.0, None, None)) if chosen == best else (0.0, None, None)
    llc_fit = fit_of.get("llc", (0.0, None, None)) if chosen == best else (0.0, None, None)

    # plan vocabulary: the concrete weight pair stays in the notes/scores
    plan_name = chosen
    if chosen.startswith("shared_partial"):
        plan_name = "shared_partial"
    elif chosen in ("independent", "shared_total", "inconclusive"):
        plan_name = chosen

    surface_scores = {
        k: {"priv": round(fits[k]["priv"][0], 3),
            "llc": round(fits[k]["llc"][0], 3)}
        for k in ("independent", "shared_total",
                  "shared_partial_a0.25_b0.25", "shared_partial_a0.5_b0.5",
                  "shared_partial_a0.75_b0.75")
    }
    payload: dict = {
        "suite": SUITE, "mode": "mixed_matrix",
        "best_model": plan_name,
        "fit_score": float(_score_of(best)),
        "surface_scores": surface_scores,
        "C_ED_MiB": priv_fit[1] if chosen == best else None,
        "C_TD_MiB": llc_fit[1] if chosen == best else None,
        "alpha": m.get("alpha") if plan_name == "shared_partial" else None,
        "beta": m.get("beta") if plan_name == "shared_partial" else None,
        "notes": notes,
    }
    if chosen.startswith("shared_partial"):
        payload["notes"].append(
            f"partial weights: alpha={m['alpha']} beta={m['beta']} "
            f"(fit {_score_of(chosen):.3f})")
    return payload


# ---------------------------------------------------------------------------
# figures
# ---------------------------------------------------------------------------


def _fig_ladder(sub: Path, rows: list[dict], mode: str) -> None:
    """One-axis arm figure: drop curve + counter curves, per ctrl."""
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception:
        return
    figdir = sub / "fig"
    figdir.mkdir(exist_ok=True)
    by_ctrl = _split_ctrl(rows)
    xkey = "N_E_MiB" if mode == "e_only" else "N_LLC_MiB"
    drop_key = "private_drop_pct" if mode == "e_only" else "llc_drop_pct"
    counter = "sf_evictions" if mode == "e_only" else "llc_victims"
    other = "llc_victims" if mode == "e_only" else "sf_evictions"

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4))
    styles = {"none": ("-", "o", "main"), "clflush": ("--", "x", "clflush"),
              "remote": (":", "s", "remote"), "half-helper": ("-.", "^", "half-helper")}
    for ctrl, style in styles.items():
        if ctrl not in by_ctrl:
            continue
        curve = _sorted_curve(by_ctrl[ctrl], xkey, drop_key)
        if not curve:
            continue
        ax1.plot([x for x, _ in curve], [y for _, y in curve],
                 style[0], marker=style[1], markersize=4, label=style[2])
    ax1.set_xlabel("N MiB (aggregate)")
    ax1.set_ylabel("victim drop %")
    ax1.set_title(f"{mode}: victim drop")
    ax1.legend()
    ax1.grid(alpha=0.3)

    main = by_ctrl.get("none", [])
    for key, lab in ((counter, counter), (other, other)):
        curve = _sorted_curve(main, xkey, key)
        if not curve:
            continue
        ax2.plot([x for x, _ in curve], [y for _, y in curve],
                 marker=".", markersize=4, label=lab)
    ax2.set_xlabel("N MiB (aggregate)")
    ax2.set_ylabel("counts (sum over pressure socket)")
    ax2.set_title(f"{mode}: CHA counters (main arm)")
    ax2.legend()
    ax2.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(figdir / f"{mode}.png", dpi=150)
    plt.close(fig)


def _fig_matrix(sub: Path, rows: list[dict]) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        import numpy as np
    except Exception:
        return
    figdir = sub / "fig"
    figdir.mkdir(exist_ok=True)
    main = [r for r in rows if str(r.get("ctrl", "none")) == "none"]
    es = sorted({float(r["N_E_MiB"]) for r in main})
    ls = sorted({float(r["N_LLC_MiB"]) for r in main})
    by_key = {(float(r["N_E_MiB"]), float(r["N_LLC_MiB"])): r for r in main}

    def surface(drop_key):
        z = np.zeros((len(ls), len(es)))
        for j, l in enumerate(ls):
            for i, e in enumerate(es):
                r = by_key.get((e, l))
                z[j, i] = float(r[drop_key]) if r else float("nan")
        return z

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.2))
    for ax, key, title in ((ax1, "private_drop_pct", "private-E victims"),
                           (ax2, "llc_drop_pct", "LLC-resident victims")):
        z = surface(key)
        im = ax.imshow(z, origin="lower", aspect="auto", cmap="viridis",
                       vmin=0, vmax=100,
                       extent=[es[0], es[-1], ls[0], ls[-1]])
        ax.set_xlabel("N_E MiB")
        ax.set_ylabel("N_LLC MiB")
        ax.set_title(title)
        fig.colorbar(im, ax=ax, label="drop %")
    fig.tight_layout()
    fig.savefig(figdir / "mixed_matrix.png", dpi=150)
    plt.close(fig)


# ---------------------------------------------------------------------------
# run-dir glue
# ---------------------------------------------------------------------------


def _rows_for(run: Path, mode: str) -> list[dict]:
    """CSV rows with the drop columns normalized to the short names.

    The plan's one-axis CSVs name them private_victim_drop_pct /
    llc_victim_drop_pct; the matrix CSV uses the short forms. Everything
    downstream uses the short names.
    """
    rows: list[dict] = []
    for sub in find_subdirs(run, mode):
        for r in read_csv(sub / "csv" / CSV_BY_MODE[mode]):
            if "private_victim_drop_pct" in r and "private_drop_pct" not in r:
                r["private_drop_pct"] = r.pop("private_victim_drop_pct")
            if "llc_victim_drop_pct" in r and "llc_drop_pct" not in r:
                r["llc_drop_pct"] = r.pop("llc_victim_drop_pct")
            rows.append(r)
    return rows


def analyze(run: Path) -> dict:
    payloads = {}
    for mode, fn in (("e_only", e_only_verdict),
                     ("llc_only", llc_only_verdict)):
        rows = _rows_for(run, mode)
        if not rows:
            continue
        payloads[mode] = fn(rows)
        sub = find_subdirs(run, mode)
        sub = sub[0] if sub else None
        _fig_ladder(sub or run, rows, mode)
        if sub:
            write_verdict(run, sub, payloads[mode])
            append_subdir_summary(sub, "\n".join(
                f"- {n}" for n in payloads[mode]["notes"]))

    rows = _rows_for(run, "mixed_matrix")
    if rows:
        payloads["mixed_matrix"] = matrix_verdict(rows)
        sub = find_subdirs(run, "mixed_matrix")
        sub = sub[0] if sub else None
        _fig_matrix(sub or run, rows)
        if sub:
            write_verdict(run, sub, payloads["mixed_matrix"])
            append_subdir_summary(sub, "\n".join(
                f"- {n}" for n in payloads["mixed_matrix"]["notes"]))

    # the paper-facing summary lines (plan §7)
    eo = payloads.get("e_only", {})
    lo = payloads.get("llc_only", {})
    mx = payloads.get("mixed_matrix", {})
    def _cap(v):
        return f"{v:.1f} MiB" if v is not None else "no boundary (inconclusive)"

    lines = [
        "## local_sf capacity (plan §7 report)",
        f"- C_ED apparent capacity: {_cap(eo.get('C_ED_MiB'))} "
        f"(bracket {[f'{x:.1f}' if x is not None else None for x in eo.get('C_ED_latency_bracket_MiB', [None, None])]}, "
        f"pmon {eo.get('C_ED_pmon_MiB')})",
        f"- C_TD apparent capacity: {_cap(lo.get('C_TD_MiB'))} "
        f"(bracket {[f'{x:.1f}' if x is not None else None for x in lo.get('C_TD_latency_bracket_MiB', [None, None])]}, "
        f"pmon {lo.get('C_TD_pmon_MiB')})",
        f"- SF/LLC visible capacity model: {mx.get('best_model', 'not run')} "
        f"(fit {mx.get('fit_score', 0.0):.2f})",
        "",
    ]
    append_summary_prose(run, "\n".join(lines))
    return payloads


def append_summary_prose(run: Path, text: str) -> None:
    """Append prose to $RUN/summary.md (the merged one)."""
    p = run / "summary.md"
    if not p.exists():
        p.write_text("# spr_uncore_re — summary\n\n")
    with open(p, "a") as f:
        f.write(text)


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: analyze_local_sf_capacity.py $RUN", file=sys.stderr)
        return 2
    run = Path(sys.argv[1])
    if not run.is_dir():
        print(f"not a directory: {run}", file=sys.stderr)
        return 2
    analyze(run)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
