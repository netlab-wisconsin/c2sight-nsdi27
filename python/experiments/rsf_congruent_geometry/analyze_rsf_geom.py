#!/usr/bin/env python3
"""Fit p(K) per congruence class, derive the RSF geometry, and pick a verdict.

Design spec: doc/specs/done/2026-08-22-rsf-congruent-geometry-ds.zh.md sections 6-7.
Results page: doc/closed_issues/rsf_congruent_geometry/README.md.

The measurement is one `evict_pct` vs K curve per class. Under random
replacement each curve follows p = 1 - exp(-K / N_eff), and N_eff is the
number of entries the class can actually compete for. The GEOMETRY is the
ratios between those numbers:

    nslice_eff = N_eff(U) / N_eff(C)      ~ 32   if sliced per CHA
    nsets_eff  = N_eff(C) / N_eff(CS)     ~ 2048 if set-indexed on PA[16:6]
    w_eff      = N_eff(CS)                       the per-set ways

Two model fits are reported per class: the exponential RAMP above and a STEP
(deterministic replacement: p jumps from ~0 to ~1 at K = w). Both are G1; the
chi2 pair says which the replacement policy looks like inside a set.

Usage:
    python3 analyze_rsf_geom.py log/rsf_congruent_geometry/<run>... \\
        [--out log/rsf_congruent_geometry/analysis_<ts>]
    python3 analyze_rsf_geom.py --selftest
"""

import argparse
import csv
import glob
import json
import math
import os
import sys

# ---------------------------------------------------------------- the fits --

def _loglik_ramp(n_eff, pts):
    """Binomial log-likelihood of p = 1 - exp(-K/N). K = 0 points carry no
    information about N (p is identically 0 there) and are the g_empty control,
    so they are excluded rather than clamped."""
    ll = 0.0
    for k, s, n in pts:
        if k <= 0:
            continue
        p = 1.0 - math.exp(-k / n_eff)
        p = min(max(p, 1e-12), 1.0 - 1e-12)
        ll += s * math.log(p) + (n - s) * math.log(1.0 - p)
    return ll


def fit_ramp(pts, lo=1.0, hi=1e10, ngrid=6000):
    """MLE of N_eff with a profile-likelihood interval at dlogL = 1.92."""
    usable = [p for p in pts if p[0] > 0]
    if not usable:
        return None
    lg0, lg1 = math.log(lo), math.log(hi)
    grid = [math.exp(lg0 + (lg1 - lg0) * i / (ngrid - 1)) for i in range(ngrid)]
    lls = [_loglik_ramp(n, pts) for n in grid]
    best_i = max(range(ngrid), key=lambda i: lls[i])
    best, best_ll = grid[best_i], lls[best_i]
    inside = [grid[i] for i in range(ngrid) if lls[i] >= best_ll - 1.92]
    return {"n_eff": best, "n_eff_lo": min(inside), "n_eff_hi": max(inside),
            "loglik": best_ll}


def _chi2_of(pts, pfun):
    """Pearson chi2 of a predicted p against the binomial points."""
    c = 0.0
    for k, s, n in pts:
        if n == 0:
            continue
        p = min(max(pfun(k), 1e-6), 1.0 - 1e-6)
        e = n * p
        c += (s - e) ** 2 / (n * p * (1.0 - p))
    return c


def fit_step(pts):
    """Deterministic replacement: p ~ 0 below a threshold w and ~1 above it.
    Fitted by scanning the threshold over the ladder's own K values, with the
    two plateau levels taken from the data so a leaky step is still a step."""
    ks = sorted({k for k, _, _ in pts})
    if len(ks) < 2:
        return None
    best = None
    for i in range(len(ks)):
        thr = ks[i]
        below = [(k, s, n) for k, s, n in pts if k < thr]
        above = [(k, s, n) for k, s, n in pts if k >= thr]
        if not below or not above:
            continue
        p_lo = sum(s for _, s, _ in below) / max(1, sum(n for _, _, n in below))
        p_hi = sum(s for _, s, _ in above) / max(1, sum(n for _, _, n in above))
        c = _chi2_of(pts, lambda k, t=thr, a=p_lo, b=p_hi: a if k < t else b)
        if best is None or c < best["chi2"]:
            best = {"w": thr, "p_lo": p_lo, "p_hi": p_hi, "chi2": c}
    return best


def _loglik_ways(w, pts):
    """Binomial log-likelihood of p = 1 - (1 - 1/w)^K."""
    ll = 0.0
    for k, s, n in pts:
        if k <= 0:
            continue
        p = 1.0 - (1.0 - 1.0 / w) ** k
        p = min(max(p, 1e-12), 1.0 - 1e-12)
        ll += s * math.log(p) + (n - s) * math.log(1.0 - p)
    return ll


def fit_ways(pts, lo=1.0001, hi=1e5, ngrid=4000):
    """MLE of the WAYS w in p = 1 - (1 - 1/w)^K -- the right link function for
    a full w-way set under random replacement, where each of the K insertions
    picks its victim uniformly among the w residents.

    WHY NOT JUST USE N_eff. The exponential 1 - exp(-K/N) is the large-N limit
    of this, and the two agree to within a percent once N is in the hundreds.
    At w ~ 4 they do not: the same data reads N_eff = 2.9 and w = 3.9. Ways is
    a count of physical entries, so it gets the model that counts entries.
    The K = 1 point alone gives w = 1/p directly and is reported next to the
    fit, because it is the one estimate that assumes nothing about the shape."""
    usable = [q for q in pts if q[0] > 0]
    if not usable:
        return None
    lg0, lg1 = math.log(lo), math.log(hi)
    grid = [math.exp(lg0 + (lg1 - lg0) * i / (ngrid - 1)) for i in range(ngrid)]
    lls = [_loglik_ways(w, pts) for w in grid]
    bi = max(range(ngrid), key=lambda i: lls[i])
    best, bll = grid[bi], lls[bi]
    inside = [grid[i] for i in range(ngrid) if lls[i] >= bll - 1.92]
    out = {"w": best, "w_lo": min(inside), "w_hi": max(inside),
           "chi2": _chi2_of(pts, lambda k, ww=best: 1 - (1 - 1 / ww) ** k)}
    one = [(s, n) for k, s, n in pts if k == 1]
    if one:
        s1 = sum(a for a, _ in one); n1 = sum(b for _, b in one)
        ph = s1 / n1 if n1 else 0.0
        if ph > 0:
            se = math.sqrt(ph * (1 - ph) / n1)
            out["p_one_line"] = ph
            out["w_from_one_line"] = 1.0 / ph
            out["w_one_lo"] = 1.0 / min(0.999999, ph + 1.96 * se)
            out["w_one_hi"] = 1.0 / max(1e-9, ph - 1.96 * se)
    return out


# ------------------------------------------------------------- loading -----

CLASSES = ["U", "nC", "C", "S", "CS", "nC_S"]


def load_runs(paths):
    """Read every rsf_geom_summary.csv under the given run dirs."""
    rows = []
    for p in paths:
        if os.path.isdir(p):
            files = glob.glob(os.path.join(p, "csv", "rsf_geom_summary.csv"))
            files += glob.glob(os.path.join(p, "*", "csv", "rsf_geom_summary.csv"))
        else:
            files = [p]
        for f in files:
            with open(f, newline="") as fh:
                for r in csv.DictReader(fh):
                    r["_src"] = f
                    rows.append(r)
    return rows


def load_pool_checks(paths):
    """class -> (localized, matched) summed over every pool-check CSV found."""
    agg = {}
    for p in paths:
        files = glob.glob(os.path.join(p, "csv", "rsf_geom_pool_check.csv"))
        files += glob.glob(os.path.join(p, "*", "csv", "rsf_geom_pool_check.csv"))
        for f in files:
            with open(f, newline="") as fh:
                for r in csv.DictReader(fh):
                    c = r["class"]
                    loc, mat = agg.get(c, (0, 0))
                    agg[c] = (loc + int(r["localized"]), mat + int(r["match"]))
    return agg


def group_key(r):
    return (r["arm"], r["victim_id"])


# ----------------------------------------------------------- the verdict ---

def is_flat(cls_fit, pts):
    """The spec's definition (section 6.3): at the ladder's largest K the class
    has evicted at most 10 %, AND the fitted N_eff's lower bound is more than
    4x that K -- so "flat" is a statement with a scale attached, not an
    eyeball."""
    if not pts:
        return False
    kmax = max(k for k, _, _ in pts)
    at_max = [(s, n) for k, s, n in pts if k == kmax]
    pct = 100.0 * sum(s for s, _ in at_max) / max(1, sum(n for _, n in at_max))
    if pct > 10.0:
        return False
    if cls_fit is None:
        return True
    return cls_fit["n_eff_lo"] > 4.0 * kmax


def ratio_ci(a, b):
    """A ratio of two profile-likelihood intervals, widest-corner."""
    if not a or not b or b["n_eff"] <= 0:
        return [None, None, None]
    return [a["n_eff"] / b["n_eff"],
            a["n_eff_lo"] / b["n_eff_hi"],
            a["n_eff_hi"] / b["n_eff_lo"]]


def within(a, b, factor=2.0):
    if not a or not b or a["n_eff"] <= 0 or b["n_eff"] <= 0:
        return False
    r = a["n_eff"] / b["n_eff"]
    return (1.0 / factor) <= r <= factor


def verdict_for(fits, pts_by_cls, flat, cs_rise_k, twin_cs_rise_k, gates_ok):
    """Section 6.3's rule table, applied in order."""
    if not gates_ok:
        return "inconclusive", "a run-level gate (g_posctl / g_rail / g_freq) failed"

    fU, fC, fS, fCS, fNC = (fits.get(c) for c in ("U", "C", "S", "CS", "nC"))
    if fU is None:
        return "inconclusive", "no U (positive control) curve in the data"

    if "nC" in flat and not flat["nC"]:
        if fS and fU and fS["n_eff"] < fU["n_eff"] / 8.0:
            return "unsliced", ("nC is not flat, so the RSF is not per-CHA; S is "
                                "far below U, so it is indexed by set (G4)")
        return "unsliced", "nC is not flat: the RSF is not sliced per CHA (G0)"

    nslice = ratio_ci(fU, fC)[0] if fC else None
    if nslice is None or not (16 <= nslice <= 64):
        return "inconclusive", (
            "nC is flat but N_eff(U)/N_eff(C) = %s is not in [16, 64]"
            % ("%.1f" % nslice if nslice else "n/a"))

    cs_rises = cs_rise_k is not None
    twin_rises_together = (cs_rises and twin_cs_rise_k is not None
                           and abs(twin_cs_rise_k - cs_rise_k) <= 4)

    if cs_rises and fS and fU and fS["n_eff"] < fU["n_eff"] / 64.0:
        if twin_rises_together:
            return "masked_by_local_sf", (
                "everything but CS matches G1, but the DRAM twin's CS class dies "
                "at the same K (%d vs %d): the holder socket's LOCAL SF, not the "
                "RSF, killed the victim, so w is NOT measured"
                % (cs_rise_k, twin_cs_rise_k))
        return "per_cha_set_indexed", (
            "nC flat, N_eff(U)/N_eff(C) = %.1f, N_eff(S) < N_eff(U)/64, and CS "
            "passes 50 %% at K = %d while the DRAM twin does not" % (nslice, cs_rise_k))

    if fS and fU and within(fS, fU) and fCS and fC and within(fCS, fC):
        return "per_cha_unindexed", (
            "nC flat and sliced (%.1f), but S ~ U and CS ~ C: inside a slice the "
            "RSF is not indexed by PA[16:6]" % nslice)

    return "inconclusive", (
        "sliced (%.1f) but the S / CS pattern matches no candidate geometry" % nslice)


# ------------------------------------------------------------------ main ---

def analyse(paths, out_dir, cs_threshold=50.0):
    rows = load_runs(paths)
    if not rows:
        print("no rsf_geom_summary.csv found under: %s" % ", ".join(paths))
        return 1
    pool = load_pool_checks([p for p in paths if os.path.isdir(p)])

    arms = {}
    for r in rows:
        # pass 2 is the A/B/A repeat; it is fitted separately, not merged.
        key = "%s_v%s%s" % (r["arm"], r["victim_id"],
                            "_p2" if r["pass"] == "2" else "")
        cls = r["class"]
        gate = int(r["gate"])
        arms.setdefault(key, {}).setdefault(cls, []).append({
            "K": int(r["K"]),
            "reps": int(r["reps"]),
            "slow": int(round(float(r["evict_pct"]) * int(r["reps"]) / 100.0)),
            "pct": float(r["evict_pct"]),
            "gate": gate,
            "sf_ev": float(r["sf_ev_s0"]),
            "z": float(r["z"]),
        })

    GG = {"empty": 1, "rail": 2, "freq": 4, "runs": 8, "witness": 16,
          "pool": 32, "lsf": 64, "posctl": 128, "twin": 256}

    out = {"suite": "rsf_congruent_geometry", "arms": {}, "geometry": {},
           "stage2_index_bits": [], "inputs": sorted({r["_src"] for r in rows})}

    cs_rise = {}          # arm key -> smallest K where CS crosses the threshold
    for key, byc in sorted(arms.items()):
        out["arms"][key] = {}
        for cls, pl in sorted(byc.items()):
            pl.sort(key=lambda d: d["K"])
            # A point excluded by g_runs, g_witness or g_lsf does not enter the
            # RSF fit; it still shows in the CSV and in gates_failed.
            #
            # g_lsf is honoured for the CS FAMILY ONLY (spec 5.2). Everywhere
            # else a large fill evicts local-SF entries simply because it is
            # large, with no bearing on the victim's own set -- applying it to
            # U would drop every point above K = 16384 and destroy the positive
            # control. Runs produced before this scoping wrote the bit for all
            # classes, so the filter is applied here rather than trusted blindly.
            cs_family = cls == "CS" or cls.startswith("CS_flip")
            usable = [p for p in pl
                      if (p["gate"] & GG["runs"]) and (p["gate"] & GG["witness"])
                      and (not cs_family or (p["gate"] & GG["lsf"]))]
            pts = [(p["K"], p["slow"], p["reps"]) for p in usable]
            ramp = fit_ramp(pts) if pts else None
            step = fit_step(pts) if pts else None
            failed = sorted({name for name, bit in GG.items()
                             for p in pl if not (p["gate"] & bit)
                             and (name != "lsf" or cs_family)})
            if cls in pool:
                loc, mat = pool[cls]
                if loc and 100.0 * mat / loc < 95.0:
                    failed = sorted(set(failed) | {"pool"})
            entry = {
                "n_eff": ramp["n_eff"] if ramp else None,
                "n_eff_lo": ramp["n_eff_lo"] if ramp else None,
                "n_eff_hi": ramp["n_eff_hi"] if ramp else None,
                "flat": is_flat(ramp, pts),
                "chi2_ramp": (_chi2_of(pts, lambda k, n=ramp["n_eff"]:
                                       1 - math.exp(-k / n)) if ramp else None),
                "chi2_step": step["chi2"] if step else None,
                "step_w": step["w"] if step else None,
                "gates_failed": failed,
                "points": [{"K": p["K"], "reps": p["reps"], "evict_pct": p["pct"],
                            "gate": p["gate"], "sf_ev_s0": p["sf_ev"]} for p in pl],
            }
            if cls == "CS" or cls.startswith("CS_flip"):
                entry["ways"] = fit_ways(pts) if pts else None
            entry["model"] = ("ramp" if (entry["chi2_ramp"] is not None
                                         and entry["chi2_step"] is not None
                                         and entry["chi2_ramp"] <= entry["chi2_step"])
                              else "step")
            out["arms"][key][cls] = entry
            if cls == "CS":
                over = [p["K"] for p in pl if p["pct"] >= cs_threshold and p["K"] > 0]
                cs_rise[key] = min(over) if over else None

    # ---- the geometry, from the MAIN arm's first victim --------------------
    main = [k for k in out["arms"] if k.startswith("hdm_remote") and not k.endswith("_p2")]
    main.sort()
    twin_keys = [k for k in out["arms"] if k.startswith("dram_remote")]
    twin_cs = min([cs_rise[k] for k in twin_keys if cs_rise.get(k)], default=None)

    verdicts = {}
    for key in main:
        fits = {c: (out["arms"][key][c] if c in out["arms"][key] else None)
                for c in CLASSES}
        fits = {c: (v if v and v["n_eff"] else None) for c, v in fits.items()}
        flat = {c: out["arms"][key][c]["flat"] for c in out["arms"][key]}
        pts_by_cls = {c: [(p["K"], p["reps"]) for p in out["arms"][key][c]["points"]]
                      for c in out["arms"][key]}
        gates_ok = not any("posctl" in out["arms"][key][c]["gates_failed"]
                           or "rail" in out["arms"][key][c]["gates_failed"]
                           or "freq" in out["arms"][key][c]["gates_failed"]
                           for c in out["arms"][key])
        v, why = verdict_for(fits, pts_by_cls, flat, cs_rise.get(key), twin_cs, gates_ok)
        verdicts[key] = (v, why)

        if key == main[0]:
            fU, fC, fCS, fS = (fits.get(c) for c in ("U", "C", "CS", "S"))
            out["geometry"] = {
                "nslice_eff": ratio_ci(fU, fC),
                "nsets_eff": ratio_ci(fC, fCS),
                "w_eff": [fCS["n_eff"], fCS["n_eff_lo"], fCS["n_eff_hi"]] if fCS
                         else [None, None, None],
                "cross_check_S": ([fS["n_eff"], fS["n_eff_lo"], fS["n_eff_hi"]]
                                  if fS else [None, None, None]),
                "w_ways": ([out["arms"][key]["CS"]["ways"]["w"],
                            out["arms"][key]["CS"]["ways"]["w_lo"],
                            out["arms"][key]["CS"]["ways"]["w_hi"]]
                           if out["arms"][key].get("CS", {}).get("ways")
                           else [None, None, None]),
                "w_from_one_line": ([out["arms"][key]["CS"]["ways"].get("w_from_one_line"),
                                     out["arms"][key]["CS"]["ways"].get("w_one_lo"),
                                     out["arms"][key]["CS"]["ways"].get("w_one_hi")]
                                    if out["arms"][key].get("CS", {}).get("ways")
                                    else [None, None, None]),
                "entries_total": ([ratio_ci(fU, fC)[0] * ratio_ci(fC, fCS)[0]
                                   * out["arms"][key]["CS"]["ways"]["w"]]
                                  if fU and fC and fCS
                                  and out["arms"][key].get("CS", {}).get("ways")
                                  else [None]),
                "cs_rise_k": cs_rise.get(key),
                "twin_cs_rise_k": twin_cs,
            }

    uniq = {v for v, _ in verdicts.values()}
    if not verdicts:
        out["verdict"], out["why"] = "inconclusive", "no hdm_remote arm in the data"
    elif len(uniq) > 1:
        out["verdict"] = "inconclusive"
        out["why"] = "the main arm's victims disagree: " + "; ".join(
            "%s -> %s" % (k, v) for k, (v, _) in sorted(verdicts.items()))
    else:
        out["verdict"] = uniq.pop()
        out["why"] = verdicts[main[0]][1]
    out["per_victim_verdict"] = {k: v for k, (v, _) in verdicts.items()}

    # ---- stage 2: which PA bits are in the index -------------------------
    for key in out["arms"]:
        cs = out["arms"][key].get("CS")
        for cls, e in out["arms"][key].items():
            if not cls.startswith("CS_flip") or not cs:
                continue
            bit = int(cls[len("CS_flip"):])
            if e["flat"] and not cs["flat"]:
                out["stage2_index_bits"].append(bit)
            elif (e["n_eff"] and cs["n_eff"] and e["n_eff"] > 4 * cs["n_eff"]):
                out["stage2_index_bits"].append(bit)
    out["stage2_index_bits"] = sorted(set(out["stage2_index_bits"]))
    if out["stage2_index_bits"] and out["verdict"] == "per_cha_unindexed":
        out["verdict"] = "set_index_other_bits"

    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "verdict.json"), "w") as fh:
        json.dump(out, fh, indent=2, sort_keys=True)
    write_summary(out, os.path.join(out_dir, "summary.md"))
    try:
        plot(out, out_dir)
    except Exception as e:                                   # noqa: BLE001
        print("  (plots skipped: %s)" % e)

    print("verdict: %s" % out["verdict"])
    print("  %s" % out["why"])
    g = out["geometry"]
    for name in ("nslice_eff", "nsets_eff", "w_eff", "w_ways", "w_from_one_line"):
        v = g.get(name) or [None]
        if v[0] is not None:
            print("  %-11s = %.3g  [%.3g, %.3g]" % (name, v[0], v[1], v[2]))
    print("  wrote %s" % os.path.join(out_dir, "verdict.json"))
    return 0


def write_summary(out, path):
    L = ["# RSF congruent geometry — analysis", "",
         "**verdict:** `%s`" % out["verdict"], "", out["why"], "",
         "## Geometry (main arm, victim 1)", "",
         "| quantity | value | 95 % interval |", "|---|---|---|"]
    for name in ("nslice_eff", "nsets_eff", "w_eff", "w_ways",
                 "w_from_one_line", "cross_check_S"):
        v = out["geometry"].get(name)
        if v and v[0] is not None:
            L.append("| `%s` | %.4g | [%.4g, %.4g] |" % (name, v[0], v[1], v[2]))
    L += ["", "## Per class", "",
          "| arm / victim | class | N_eff | 95 % interval | flat | model | "
          "chi2 ramp | chi2 step | gates failed |", "|---|---|---|---|---|---|---|---|---|"]
    for key in sorted(out["arms"]):
        for cls in sorted(out["arms"][key]):
            e = out["arms"][key][cls]
            L.append("| %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
                key, cls,
                "%.4g" % e["n_eff"] if e["n_eff"] else "—",
                "[%.4g, %.4g]" % (e["n_eff_lo"], e["n_eff_hi"]) if e["n_eff"] else "—",
                "yes" if e["flat"] else "no", e["model"],
                "%.1f" % e["chi2_ramp"] if e["chi2_ramp"] is not None else "—",
                "%.1f" % e["chi2_step"] if e["chi2_step"] is not None else "—",
                ", ".join(e["gates_failed"]) or "—"))
    L += ["", "## Curves", ""]
    for key in sorted(out["arms"]):
        L.append("### %s" % key)
        L.append("")
        L.append("| class | K | evict % | gate | sf_ev/rep |")
        L.append("|---|---|---|---|---|")
        for cls in sorted(out["arms"][key]):
            for p in out["arms"][key][cls]["points"]:
                L.append("| %s | %d | %.1f | %d | %.3f |"
                         % (cls, p["K"], p["evict_pct"], p["gate"], p["sf_ev_s0"]))
        L.append("")
    with open(path, "w") as fh:
        fh.write("\n".join(L) + "\n")


def plot(out, out_dir):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fig_dir = os.path.join(out_dir, "fig")
    os.makedirs(fig_dir, exist_ok=True)
    for key in sorted(out["arms"]):
        fig, ax = plt.subplots(figsize=(6.0, 4.0))
        for cls in sorted(out["arms"][key]):
            pts = out["arms"][key][cls]["points"]
            xs = [max(p["K"], 0.5) for p in pts]
            ys = [p["evict_pct"] for p in pts]
            ax.plot(xs, ys, marker="o", ms=4, lw=1.4, label=cls)
        ax.set_xscale("log")
        ax.set_xlabel("K  (fill lines of this class)")
        ax.set_ylabel("victim evicted  [%]")
        ax.set_ylim(-2, 102)
        ax.grid(True, which="both", lw=0.4, alpha=0.5)
        ax.set_title("%s" % key, fontsize=10)
        ax.legend(fontsize=8, frameon=False)
        fig.tight_layout()
        fig.savefig(os.path.join(fig_dir, "p_vs_k_%s.png" % key), dpi=150)
        plt.close(fig)

    fig, ax = plt.subplots(figsize=(6.0, 4.0))
    labels, vals, los, his = [], [], [], []
    for key in sorted(out["arms"]):
        for cls in sorted(out["arms"][key]):
            e = out["arms"][key][cls]
            if not e["n_eff"]:
                continue
            labels.append("%s/%s" % (key, cls))
            vals.append(e["n_eff"]); los.append(e["n_eff_lo"]); his.append(e["n_eff_hi"])
    if vals:
        y = range(len(vals))
        ax.barh(list(y), vals, color="#4C72B0")
        ax.errorbar(vals, list(y),
                    xerr=[[v - l for v, l in zip(vals, los)],
                          [h - v for v, h in zip(vals, his)]],
                    fmt="none", ecolor="#333333", lw=1.0, capsize=2)
        ax.set_yticks(list(y)); ax.set_yticklabels(labels, fontsize=7)
        ax.set_xscale("log"); ax.set_xlabel("N_eff  [entries]")
        ax.grid(True, axis="x", which="both", lw=0.4, alpha=0.5)
        fig.tight_layout()
        fig.savefig(os.path.join(fig_dir, "n_eff_bars.png"), dpi=150)
    plt.close(fig)


# -------------------------------------------------------------- selftest ---

def selftest():
    """Synthetic binomial data with a KNOWN N, so the fit and the ramp/step
    discriminator are checked before either is pointed at the rig."""
    import random
    random.seed(7)
    ok = True

    for true_n in (4.0, 64.0, 2.3e5):
        ks = [0, 1, 2, 4, 8, 16, 32, 64, 128, 512, 4096, 65536, 262144, 1048576]
        pts = []
        for k in ks:
            p = 0.0 if k == 0 else 1 - math.exp(-k / true_n)
            n = 400
            s = sum(1 for _ in range(n) if random.random() < p)
            pts.append((k, s, n))
        f = fit_ramp(pts)
        rel = f["n_eff"] / true_n
        good = 0.7 < rel < 1.4 and f["n_eff_lo"] <= true_n <= f["n_eff_hi"]
        print("  ramp N=%-10.4g -> %-10.4g [%.4g, %.4g]  %s"
              % (true_n, f["n_eff"], f["n_eff_lo"], f["n_eff_hi"],
                 "ok" if good else "FAIL"))
        ok &= good

    # a true STEP at w = 6 must prefer the step model
    ks = [0, 1, 2, 3, 4, 5, 6, 8, 12, 16, 24]
    pts = [(k, int(400 * (0.02 if k < 6 else 0.98)), 400) for k in ks]
    fr, fs = fit_ramp(pts), fit_step(pts)
    c_r = _chi2_of(pts, lambda k: 1 - math.exp(-k / fr["n_eff"]))
    good = fs["chi2"] < c_r and fs["w"] == 6
    print("  step w=6 -> fitted w=%s  chi2 step %.1f vs ramp %.1f  %s"
          % (fs["w"], fs["chi2"], c_r, "ok" if good else "FAIL"))
    ok &= good

    # a true RAMP must prefer the ramp model
    pts = []
    for k in ks:
        p = 0.0 if k == 0 else 1 - math.exp(-k / 6.0)
        pts.append((k, int(round(400 * p)), 400))
    fr, fs = fit_ramp(pts), fit_step(pts)
    c_r = _chi2_of(pts, lambda k: 1 - math.exp(-k / fr["n_eff"]))
    good = c_r < fs["chi2"]
    print("  ramp N=6 -> chi2 ramp %.1f vs step %.1f  %s"
          % (c_r, fs["chi2"], "ok" if good else "FAIL"))
    ok &= good

    # is_flat: a class with nothing happening must read flat, one at 50 % must not
    flat_pts = [(0, 0, 200), (1024, 2, 200), (524288, 4, 200)]
    print("  is_flat(flat) = %s (want True)" % is_flat(fit_ramp(flat_pts), flat_pts))
    ok &= is_flat(fit_ramp(flat_pts), flat_pts)
    live_pts = [(0, 0, 200), (1024, 60, 200), (4096, 190, 200)]
    print("  is_flat(live) = %s (want False)" % is_flat(fit_ramp(live_pts), live_pts))
    ok &= not is_flat(fit_ramp(live_pts), live_pts)

    # fit_ways must recover a known w from geometric-model data
    for true_w in (4.0, 12.0):
        pts = []
        for k in (0, 1, 2, 3, 4, 6, 8, 12, 16, 20, 24):
            p = 0.0 if k == 0 else 1 - (1 - 1 / true_w) ** k
            pts.append((k, int(round(2000 * p)), 2000))
        f = fit_ways(pts)
        good = abs(f["w"] / true_w - 1) < 0.10 and f["w_lo"] <= true_w <= f["w_hi"]
        print("  ways w=%-5.4g -> %-6.4g [%.4g, %.4g]  one-line w=%.4g  %s"
              % (true_w, f["w"], f["w_lo"], f["w_hi"], f["w_from_one_line"],
                 "ok" if good else "FAIL"))
        ok &= good
    # and the exponential parameterisation must NOT be read as ways at w = 4
    pts = [(k, int(round(2000 * (0.0 if k == 0 else 1 - 0.75 ** k))), 2000)
           for k in (0, 1, 2, 3, 4, 6, 8, 12, 16, 20, 24)]
    n_exp, w_geo = fit_ramp(pts)["n_eff"], fit_ways(pts)["w"]
    good = n_exp < w_geo * 0.95
    print("  same data: N_eff = %.3g but w = %.3g (they must differ at w~4)  %s"
          % (n_exp, w_geo, "ok" if good else "FAIL"))
    ok &= good

    print("selftest: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("runs", nargs="*", help="run directories under log/rsf_congruent_geometry/")
    ap.add_argument("--out", default=None, help="analysis output directory")
    ap.add_argument("--cs-threshold", type=float, default=50.0,
                    help="evict %% a CS point must pass to count as 'CS rises' (default 50)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.runs:
        ap.error("give at least one run directory (or --selftest)")
    out = a.out or os.path.join(os.path.dirname(a.runs[0].rstrip("/")) or ".",
                                "analysis_latest")
    return analyse(a.runs, out, a.cs_threshold)


if __name__ == "__main__":
    sys.exit(main())
