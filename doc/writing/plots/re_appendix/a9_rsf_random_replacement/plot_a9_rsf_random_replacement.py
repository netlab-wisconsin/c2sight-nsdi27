#!/usr/bin/env python3
"""Fig A9 -- the Remote-SF residency cap is a PROBABILISTIC eviction curve.

One panel: P(victim evicted) against the interference size (MB), pooled over
five victim PAs, with two fitted model families:
    random replacement   p = 1 - exp(-K/N)          one parameter N
    deterministic        p = P(Poisson(K/m) >= w)   one parameter m, per w
One point (3 MB on victim 0x40eea00000) is excluded from every fit and drawn
hollow.

Data:    ./data/stab_*.csv (bin/re_rsf_probe --ways-stability, 2026-08-16).
Output:  a9_rsf_random_replacement.{pdf,png}
Canvas:  the frozen design canvas, FIG_W_DESIGN x FIG_H_PAIR.
Run:     python3 plot_a9_rsf_random_replacement.py [C1]
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))          # doc/writing/plots
from paperstyle import (apply_design_rc, new_figure, frame_axes_design,
                        fit_left_margin, fit_bottom_margin, frame_legend_design,
                        check_ink_overflow, check_canvas, read_csv, save_figure,
                        LEGEND_KW, INK, D_DATA_LW, D_MARKER_EDGE_LW,
                        D_MARKER_SIZE, D_TOP_PAD_IN, FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_X_AXIS, FS_D_Y_AXIS, FS_D_LEGEND)

import matplotlib
matplotlib.use("Agg")   # before paperstyle.new_figure() imports pyplot

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
OUT_STEM = os.path.join(HERE, "a9_rsf_random_replacement")

# ── parameters: edit here ────────────────────────────────────────────────────
FIG_W = FIG_W_DESIGN
FIG_H = FIG_H_PAIR
PAD_IN = 0.06                  # canvas edge -> outermost ink

BLUE, ORANGE = "#2a78d6", "#eb6834"   # random model, deterministic models
MODEL_LW = 1.8                 # the deterministic fan: thin, there are five
RAND_LW = D_DATA_LW * 1.5      # the winning model carries the extra weight
MS = D_MARKER_SIZE

X_TICKS = [4, 8, 16, 32]       # MB; a bare log axis would label only decades
Y_LIM = (-0.05, 1.10)
Y_TICKS = [0, 0.5, 1.0]
X_TITLE = "Fill Size (MB)"     # SI label, IEC values: see log.md [C2]
Y_TITLE = "P(Evicted)"

# Legend in the empty lower-right corner under the curves. [C3]
LEGEND_LOC = "lower right"
LEGEND_PACK = dict(handlelength=0.8, handletextpad=0.25, labelspacing=0.15,
                   borderpad=0.15)

# ── data selection ──────────────────────────────────────────────────────────
VICTIMS = ["stab_pass2_runs.csv", "stab_pass3_onset.csv", "stab_spread_v0.csv",
           "stab_spread_v7.csv", "stab_spread_v23.csv"]
RETRACTED = ("0x40eea00000", 49152)      # per-PA floor, excluded from the fits
DET_W = [2, 4, 8, 16, 32]                # the deterministic fan's set sizes


def lines_to_mb(k):
    """Interference size: 64 B lines -> MB."""
    return k * 64 / 2 ** 20


# ── data ─────────────────────────────────────────────────────────────────────
def load_points():
    """(pooled, retracted): [(K lines, evicted fraction, reps), ...]."""
    pooled, retracted = [], []
    for fn in VICTIMS:
        for r in read_csv(os.path.join(DATA, fn)):
            K, p, reps = int(r["K"]), float(r["evict_pct"]) / 100, int(r["reps"])
            tgt = retracted if (r["victim_pa"], K) == RETRACTED else pooled
            tgt.append((K, p, reps))
    return pooled, retracted


# ── models ───────────────────────────────────────────────────────────────────
def p_random(K, N):
    return 1.0 - math.exp(-K / N)


def p_det(K, m, w):
    """P(Poisson(K/m) >= w): the victim dies once w interfering lines land in
    its set, which is what EVERY deterministic policy does under a pure
    insertion stream."""
    lam = K / m
    if lam > 700:
        return 1.0
    pmf, acc = math.exp(-lam), 0.0
    for c in range(w):
        acc += pmf
        pmf = pmf * lam / (c + 1)
    return 1.0 - acc


def fit(pts, model):
    """One free parameter, fitted by chi-square on a log grid."""
    def chi2(par):
        s = 0.0
        for K, p, reps in pts:
            q = model(K, par)
            var = max(p * (1 - p), 1.0 / reps) / reps
            s += (q - p) ** 2 / var
        return s
    lo, hi = 1e2, 1e8
    for _ in range(200):
        a = lo * (hi / lo) ** (1 / 3)
        b = lo * (hi / lo) ** (2 / 3)
        if chi2(a) < chi2(b):
            hi = b
        else:
            lo = a
    par = math.sqrt(lo * hi)
    return par, chi2(par) / len(pts)


# ── drawing ──────────────────────────────────────────────────────────────────
def draw_series(ax, pooled, retracted):
    """Models and points.  Returns (N, chi2_random, best deterministic w,
    its chi2)."""
    N, chi2_rand = fit(pooled, p_random)
    xs = [10 ** (4.5 + i * (6.0 - 4.5) / 160) for i in range(161)]
    mib = [lines_to_mb(x) for x in xs]

    det_best, det_bw = None, None
    for w in DET_W:
        m, c2 = fit(pooled, lambda K, par, w=w: p_det(K, par, w))
        ax.plot(mib, [p_det(x, m, w) for x in xs], color=ORANGE, lw=MODEL_LW,
                alpha=.9, zorder=3,
                label="Deterministic" if w == DET_W[0] else None)
        if det_best is None or c2 < det_best:
            det_best, det_bw = c2, w
    ax.plot(mib, [p_random(x, N) for x in xs], color=BLUE, lw=RAND_LW,
            zorder=4, label="Random")
    ax.plot([lines_to_mb(K) for K, p, _ in pooled], [p for _, p, _ in pooled],
            ls="none", marker="o", ms=MS, color=INK, mec="white",
            mew=D_MARKER_EDGE_LW, zorder=6, label="Measured")
    if retracted:
        ax.plot([lines_to_mb(K) for K, p, _ in retracted],
                [p for _, p, _ in retracted], ls="none", marker="o",
                ms=MS, mfc="none", mec=INK, mew=D_MARKER_EDGE_LW * 1.4,
                zorder=6)
    return N, chi2_rand, det_bw, det_best


def style_axes(ax):
    ax.set_xscale("log")
    ax.set_ylim(*Y_LIM)
    ax.set_yticks(Y_TICKS)
    ax.set_xticks(X_TICKS)
    ax.set_xticklabels([str(t) for t in X_TICKS])
    ax.set_xticks([], minor=True)
    ax.set_xlabel(X_TITLE, fontsize=FS_D_X_AXIS)
    ax.set_ylabel(Y_TITLE, fontsize=FS_D_Y_AXIS)
    frame_axes_design(ax)


def main():
    apply_design_rc()
    fig, ax = new_figure(kind="design", height=FIG_H)
    fig.subplots_adjust(top=1 - D_TOP_PAD_IN / FIG_H, right=0.985)

    pooled, retracted = load_points()
    N, chi2_rand, det_bw, det_best = draw_series(ax, pooled, retracted)
    style_axes(ax)

    leg = ax.legend(loc=LEGEND_LOC, ncol=1, fontsize=FS_D_LEGEND,
                    **LEGEND_PACK, **dict(LEGEND_KW, borderaxespad=0.0))
    frame_legend_design(leg)

    fit_left_margin(fig, ax, pad_in=PAD_IN)
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)

    # ── checks and report ───────────────────────────────────────────────────
    check_ink_overflow(fig)
    box = ax.get_position()
    print(f"box {box.width * FIG_W:.3f} x {box.height * FIG_H:.3f} in, "
          f"left {box.x0 * FIG_W:.3f} in, bottom {box.y0 * FIG_H:.3f} in")
    lb = leg.get_window_extent(fig.canvas.get_renderer())
    print(f"legend {lb.width / fig.dpi:.3f} x {lb.height / fig.dpi:.3f} in "
          f"= {lb.width * lb.height / (box.width * FIG_W * box.height * FIG_H * fig.dpi ** 2):.0%}"
          f" of the plot box")
    check_canvas(fig, FIG_W_DESIGN, FIG_H_PAIR)

    save_figure(fig, OUT_STEM)

    print(f"random:        N = {N:,.0f} entries = {N * 64 / 2**20:.1f} MiB,"
          f"  chi2/pt = {chi2_rand:.1f}")
    print(f"deterministic: best w = {det_bw}, chi2/pt = {det_best:.1f}")
    print(f"pooled {len(pooled)} points, {len(retracted)} retracted")


if __name__ == "__main__":
    main()
