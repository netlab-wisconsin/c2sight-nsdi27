#!/usr/bin/env python3
"""Fig A11 -- the Remote SF holds FOUR entries per (slice, set) and loses one
of them at random.

One panel: the fraction of trials in which a tracked victim line is displaced,
against the number of interference lines that share its home CHA and set.
    Measured        the CS class of `re_rsf_probe --ways-geometry`, main arm
    Random          p(K) = 1 - (1 - 1/w) ** K, drawn for w = 3, 4, 5
    Deterministic   p(K) = 0 for K < w, 1 for K >= w (LRU, FIFO, tree-PLRU, NRU)
w = 4 is read off the K = 1 point, not fitted.

Data:    ./data/cs_ladder_*.csv (extract_a11.py, log/rsf_congruent_geometry/).
Output:  a11_rsf_ways_curve.{pdf,png}; stdout prints the numbers caption.md quotes.
Canvas:  the frozen design canvas, FIG_W_DESIGN x FIG_H_PAIR.
Run:     python3 plot_a11_rsf_ways_curve.py [C1]
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))          # doc/writing/plots
from paperstyle import (apply_design_rc, new_figure, frame_axes_design,
                        fit_left_margin, fit_bottom_margin, check_ink_overflow,
                        check_canvas, read_csv, save_figure, INK, D_DATA_LW,
                        autosize_legend, polyline_clearance,
                        D_MARKER_EDGE_LW, D_MARKER_SIZE, D_TOP_PAD_IN,
                        FIG_W_DESIGN, FIG_H_PAIR, FS_D_X_AXIS, FS_D_Y_AXIS)

import matplotlib
matplotlib.use("Agg")   # before paperstyle.new_figure() imports pyplot

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
OUT_STEM = os.path.join(HERE, "a11_rsf_ways_curve")

# ── parameters: edit here ────────────────────────────────────────────────────
FIG_W = FIG_W_DESIGN
FIG_H = FIG_H_PAIR
PAD_IN = 0.06                  # canvas edge -> outermost ink

# Set palette, as a9 / a10: Measured = INK, Deterministic = orange,
# Random = blue. [C2]
BLUE, ORANGE = "#2a78d6", "#eb6834"
MODEL_LW = D_DATA_LW * 0.8     # models sit UNDER the measurement's weight
MS = D_MARKER_SIZE

# The ladder is read to 16 lines; ticks on 4 so a reader can find w. [C3]
X_HI = 16.0
X_TICKS = [0, 4, 8, 12, 16]
Y_LIM = (-5, 105)
Y_TICKS = [0, 25, 50, 75, 100]
X_TITLE = "Congruent Lines"
Y_TITLE = "Evict Rate (%)"

RANDOM_WAYS = ((3, ":", 0.9), (4, "-", 1.0), (5, "--", 0.9))   # (w, linestyle, alpha)
# Legend order: Measured first, the models are references to it.
LEGEND_ORDER = ["Measured", "Random way=3", "Random way=4", "Random way=5",
                "Deterministic"]
LEGEND_LOCS = ("lower right", "upper left", "center right")    # tried in order
LEGEND_PACK = dict(handlelength=0.8, handletextpad=0.25, labelspacing=0.15,
                   borderpad=0.15)
# No guide line at 25 % and no knee line: see log.md. [C4]


def ladder(fn):
    """(K, evict_fraction, reps) for every CS row, sorted by K.  Victims and
    A/B/A passes are NOT merged: where they overlap the points ARE the
    replication."""
    return sorted((int(r["K"]), float(r["evict_pct"]) / 100.0, int(r["reps"]))
                  for r in read_csv(os.path.join(DATA, fn)))


# ── models ───────────────────────────────────────────────────────────────────
def p_random(K, W):
    """Random replacement of a full W-way set: each of the K insertions picks
    its victim uniformly among the W residents, so the victim survives with
    (1 - 1/W)^K.  Note this has no K at which eviction is impossible AND no K
    at which it is certain -- both ends are what separate it from the step."""
    return 1.0 - (1.0 - 1.0 / W) ** K


def p_det(K, T, p=1.0, c=1.0):
    """Deterministic replacement of a T-way set under a pure insertion stream:
    the victim is retired after exactly T insertions.  Drawn with p = 1 (a bare
    step); `p` and `c` let fit_det() test the family's best shot. [C5]
    """
    if K < T:
        return 0.0
    if p >= 1.0:
        return c
    lp, lq = math.log(p), math.log1p(-p)
    head = 0.0
    for i in range(T):
        lc = (math.lgamma(K + 1) - math.lgamma(i + 1) - math.lgamma(K - i + 1))
        head += math.exp(lc + i * lp + (K - i) * lq)
    return c * max(0.0, 1.0 - head)


def chi2(pts, model):
    """a9/a10's statistic: binomial variance with a 1/reps floor so a 0/200 or
    200/200 point cannot claim infinite weight."""
    s = 0.0
    for K, q, reps in pts:
        m = model(K)
        var = max(q * (1 - q), 1.0 / reps) / reps
        s += (m - q) ** 2 / var
    return s / len(pts)


def fit_random(pts):
    best = None
    for i in range(21, 4001):       # W > 1: at W = 1 every insertion evicts
        W = i * 0.05                # 1.05 .. 200 ways
        c = chi2(pts, lambda K, W=W: p_random(K, W))
        if best is None or c < best[1]:
            best = (W, c)
    return best


def fit_det(pts, free_p=False):
    """The step family's best shot: T and ceiling c free; with free_p the
    allocation probability p floats too (a fairness check, NOT drawn). [C6]
    """
    best = None
    ps = [pi / 1000.0 for pi in range(500, 1000, 5)] + [1.0] if free_p else [1.0]
    for T in range(1, 25):
        for p in ps:
            for ci in range(60, 101, 2):
                c = ci / 100.0
                s = chi2(pts, lambda K, T=T, p=p, c=c: p_det(K, T, p, c))
                if best is None or s < best[3]:
                    best = (T, p, c, s)
    return best


def fit_ways_one_line(pts):
    """w straight from the K = 1 point: p = 1/w, no shape assumed."""
    s = sum(round(q * r) for K, q, r in pts if K == 1)
    n = sum(r for K, _, r in pts if K == 1)
    return s, n, (n / s if s else float("inf"))


# ── drawing ──────────────────────────────────────────────────────────────────
def draw_series(ax, main_arm, w_draw):
    """Models, then the measured markers.  Returns the clearance series."""
    # The step is drawn on the integer grid, where it is defined. [C7]
    kx = list(range(0, int(X_HI) + 1))
    ax.plot(kx, [100 * p_det(k, w_draw) for k in kx], color=ORANGE,
            lw=MODEL_LW, zorder=4, label="Deterministic")
    xs = [i * X_HI / 400.0 for i in range(401)]
    for ways, ls, alpha in RANDOM_WAYS:
        ax.plot(xs, [100 * p_random(x, ways) for x in xs], color=BLUE,
                lw=MODEL_LW, ls=ls, alpha=alpha, zorder=3,
                label=f"Random way={ways}")
    # Markers only: a connecting line would redraw the random curve in black. [C8]
    ax.plot([k for k, _, _ in main_arm], [100 * v for _, v, _ in main_arm],
            ls="none", marker="o", ms=MS, color=INK, mec="white",
            mew=D_MARKER_EDGE_LW, zorder=6, label="Measured")

    series = [(kx, [100 * p_det(k, w_draw) for k in kx], MODEL_LW / 2.0)]
    series += [(xs, [100 * p_random(x, w) for x in xs], MODEL_LW / 2.0)
               for w in (3, 4, 5)]
    series += [([k], [100 * v], MS / 2.0 + D_MARKER_EDGE_LW / 2.0)
               for k, v, _ in main_arm]
    return series


def style_axes(ax):
    ax.set_xlim(-1.0, X_HI + 1.0)
    ax.set_xticks(X_TICKS)
    ax.set_ylim(*Y_LIM)
    ax.set_yticks(Y_TICKS)
    ax.set_xlabel(X_TITLE, fontsize=FS_D_X_AXIS)
    ax.set_ylabel(Y_TITLE, fontsize=FS_D_Y_AXIS)
    frame_axes_design(ax)


def place_legend(fig, ax, series):
    """The legend is sized and placed by autosize_legend, not by hand. [C10]"""
    h, l = ax.get_legend_handles_labels()
    handles = [h[l.index(name)] for name in LEGEND_ORDER]   # [C9]
    clearance = polyline_clearance(fig, ax, series)
    for loc in LEGEND_LOCS:
        try:
            arts, fs, shape, gap = autosize_legend(
                fig, ax, handles, clearance, loc=loc, legend_kw=LEGEND_PACK)
        except Exception as exc:          # no shape fits at this corner
            print(f"legend {loc}: {exc}")
            continue
        print(f"legend {loc}: {fs} pt, shape {shape}, daylight {gap:.3f} in")
        return arts[0]
    raise AssertionError("no legend shape clears the data")


def print_numbers(main_arm, twin, w_one, w_draw, s1, n1):
    """The numbers caption.md quotes, recomputed on every run."""
    chi_rand_drawn = chi2(main_arm, lambda K: p_random(K, w_draw))
    chi_det_drawn = chi2(main_arm, lambda K: p_det(K, w_draw))
    W_fit, chi_rand_fit = fit_random(main_arm)
    T_f, p_f, c_f, chi_det_fit = fit_det(main_arm, free_p=True)
    T_s, _, c_s, chi_det_step = fit_det(main_arm, free_p=False)

    print(f"one interference line: {s1}/{n1} = {100 * s1 / n1:.1f} % "
          f"-> w = {w_one:.2f}, drawn at w = {w_draw}")
    print(f"DRAWN  random w={w_draw}: chi2/pt = {chi_rand_drawn:.1f}   "
          f"step w={w_draw}: chi2/pt = {chi_det_drawn:.1f}")
    print(f"fairness checks (not drawn):")
    print(f"  random, W free            -> W = {W_fit:.2f}, chi2/pt = {chi_rand_fit:.1f}")
    print(f"  step, T + c free (p = 1)  -> T = {T_s}, c = {c_s:.2f}, "
          f"chi2/pt = {chi_det_step:.1f}, predicts "
          f"{100 * p_det(1, T_s, 1.0, c_s):.1f} % at K = 1")
    print(f"  step, T + p + c free      -> T = {T_f}, p = {p_f:.3f}, c = {c_f:.2f}, "
          f"chi2/pt = {chi_det_fit:.1f}  (p < 1 makes it a ramp, not a step)")
    print(f"main arm {len(main_arm)} points "
          f"({len({k for k, _, _ in main_arm})} distinct K x 4 curves)")
    agg = {}
    for k, v, r in main_arm:
        s, n = agg.get(k, (0, 0))
        agg[k] = (s + round(v * r), n + r)
    for k in sorted(agg):
        s, n = agg[k]
        print(f"  K={k:>3}  {100 * s / n:5.1f} %  ({s:>3}/{n})   "
              f"random {100 * p_random(k, w_draw):5.1f} %   "
              f"step {100 * p_det(k, w_draw):5.1f} %")
    tot_s = sum(round(v * r) for _, v, r in twin)
    tot_n = sum(r for _, _, r in twin)
    print(f"control dram_remote: {tot_s}/{tot_n} = {100 * tot_s / tot_n:.2f} % over "
          f"the whole ladder, max point {max(100 * v for _, v, _ in twin):.1f} %")


def main():
    apply_design_rc()
    fig, ax = new_figure(kind="design", height=FIG_H)
    fig.subplots_adjust(top=1 - D_TOP_PAD_IN / FIG_H, right=0.985)

    main_arm = ladder("cs_ladder_hdm_remote.csv")
    twin = ladder("cs_ladder_dram_remote.csv")
    s1, n1, w_one = fit_ways_one_line(main_arm)
    w_draw = round(w_one)          # 4 -- the K = 1 readout, not a curve fit

    series = draw_series(ax, main_arm, w_draw)
    style_axes(ax)
    fit_left_margin(fig, ax, pad_in=PAD_IN)
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    leg = place_legend(fig, ax, series)

    check_ink_overflow(fig)
    box = ax.get_position()
    print(f"box {box.width * FIG_W:.3f} x {box.height * FIG_H:.3f} in, "
          f"left {box.x0 * FIG_W:.3f} in, bottom {box.y0 * FIG_H:.3f} in")
    lb = leg.get_window_extent(fig.canvas.get_renderer())
    print(f"legend {lb.width / fig.dpi:.3f} x {lb.height / fig.dpi:.3f} in")
    check_canvas(fig, FIG_W_DESIGN, FIG_H_PAIR)

    save_figure(fig, OUT_STEM)
    print_numbers(main_arm, twin, w_one, w_draw, s1, n1)


if __name__ == "__main__":
    main()
