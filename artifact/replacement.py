"""Check Figure 12 model contrasts using the paper renderers' estimators."""
from pathlib import Path
import sys

PLOTS = Path(__file__).resolve().parents[1] / "doc/writing/plots/re_appendix"
sys.path.insert(0, str(PLOTS / "a9_rsf_random_replacement"))
sys.path.insert(0, str(PLOTS / "a11_rsf_ways_curve"))
import plot_a9_rsf_random_replacement as fill
import plot_a11_rsf_ways_curve as ways


def analyze():
    pooled, excluded = fill.load_points()
    entries, random_fit = fill.fit(pooled, fill.p_random)
    step_fit = {str(w): round(fill.fit(pooled, lambda k, m: fill.p_det(k, m, w))[1], 4)
                for w in fill.DET_W}
    rows = ways.ladder("cs_ladder_hdm_remote.csv")
    hits, total, w = ways.fit_ways_one_line(rows)
    conflicts = sorted({k for k, _, _ in rows})
    random_score = ways.chi2(rows, lambda k: ways.p_random(k, round(w)))
    threshold, _, ceiling, step_score = ways.fit_det(rows)
    if (len(excluded) != 1 or len(conflicts) != 11 or round(w) != 4
            or not random_fit < min(step_fit.values()) or not random_score < step_score):
        raise ValueError("Figure 12 model comparison changed")
    return {"fill": {"points": len(pooled), "excluded": len(excluded), "entries": round(entries),
                     "random_chi2_per_point": round(random_fit, 4), "step_chi2_per_point": step_fit},
            "ladder": {"points": len(rows), "K": conflicts, "K1_evicted": hits, "K1_trials": total,
                       "ways_from_K1": round(w, 4), "random_chi2_per_point": round(random_score, 4),
                       "step_chi2_per_point": round(step_score, 4), "threshold": threshold,
                       "ceiling": ceiling}}
