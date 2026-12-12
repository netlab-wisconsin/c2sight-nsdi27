#!/usr/bin/env python3
"""Figure 1 - does device active-set pressure move the host's private-cache cliff?

File:        python/experiments/sf_cliff_two_sided/plot_fig1_sf_cliff.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Two lines, from ONE sf_cliff_probe --mode hmc-pressure run:

        device idle      the base and recov phases pooled
        device pressure  the co phase of the headline arm

    Both are the same 32 holder cores, the same footprint ladder, the same
    process, seconds apart.  That is the whole design: base and recov BRACKET
    co in time, so slow drift cannot masquerade as interference, and a real
    device effect has to survive `recov` coming back to `base`.

    THE Y AXIS IS PRIVATE-CACHE RESIDENCY, NOT SURVIVAL.  A witness line can be
    (a) still in this core's L1/L2, (b) in the socket's L3, or (c) gone from the
    socket entirely.  On this non-inclusive LLC the socket-wide survival curve
    stays at ~100 % until 4 MiB/core, so it has no cliff to move; the cliff is
    in `private_pct`, and it sits at the per-core 2 MiB L2.

    WARM-UP REPS ARE DROPPED, AND THAT IS NOT COSMETIC.  The first reps of a
    footprint cell fill from wherever the allocator's prefault left the pages
    (the CONDUCTOR's socket), so rep 0 is a cross-socket pull that belongs to no
    cache level.  Left in, it makes `base` -- which always runs first -- look
    systematically worse than `co` and `recov`, and that ordering artifact is
    several times larger than any device effect in the data.  --drop-reps is
    printed on the figure so the reader knows it happened.

    THE LOWER PANEL IS THE RESULT.  co minus the device-idle bracket, in
    percentage points, against a zero line.  A null is only a null if its
    resolution is on the page.

Usage (as a NORMAL user -- matplotlib is a --user install, so sudo ends in
ModuleNotFoundError):
    python3 python/experiments/sf_cliff_two_sided/plot_fig1_sf_cliff.py \
        log/sf_cliff_two_sided/<stamp>
"""
import argparse
import csv
import pathlib
import statistics as st
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

MIB = 1024.0 * 1024.0
L2_MIB = 2.0                     # per-core L2 on this part (Xeon Gold 6438Y+)

IDLE_C = "#4C78A8"
CO_C   = "#E45756"
FAINT  = ["#8C8C8C", "#B4B4B4", "#C9C9C9"]


def load(run_dir, drop):
    """scope=socket_rep rows of the pressure arm, keyed (arm, phase, F)."""
    path = pathlib.Path(run_dir) / "A_dev_pressure" / "result.csv"
    if not path.exists():
        sys.exit("no %s -- run sf_cliff_probe --mode hmc-pressure first" % path)
    by = {}
    for r in csv.DictReader(open(path, newline="")):
        if r["scope"] != "socket_rep" or int(r["rep"]) < drop:
            continue
        key = (r["arm"], r["phase"], int(r["footprint_bytes"]))
        by.setdefault(key, []).append(float(r["private_pct"]))
    return by


def series(by, arm, phases):
    """mean +- spread of private_pct per footprint, pooled over @phases."""
    fps = sorted({k[2] for k in by if k[0] == arm})
    xs, ys, los, his = [], [], [], []
    for F in fps:
        v = [x for ph in phases for x in by.get((arm, ph, F), [])]
        if not v:
            continue
        xs.append(F / MIB)
        ys.append(st.mean(v))
        # min/max across reps, not a standard deviation: the per-rep value is
        # already a mean over 32 cores x 256 witnesses, so what a reader needs
        # is the run-to-run envelope, not a parametric width.
        los.append(min(v))
        his.append(max(v))
    return xs, ys, los, his


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--arm", default="rd_shared:4M",
                    help="headline device pressure arm (default rd_shared:4M: "
                         "the DCOH stays full AND allocates continuously)")
    ap.add_argument("--drop-reps", type=int, default=3,
                    help="discard this many warm-up reps per cell (default 3)")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()

    run = pathlib.Path(a.run_dir)
    by = load(run, a.drop_reps)
    arms = sorted({k[0] for k in by})
    if a.arm not in arms:
        sys.exit("arm %s not in run (have: %s)" % (a.arm, ", ".join(arms)))

    fig, (ax, axd) = plt.subplots(
        2, 1, figsize=(7.8, 6.6), sharex=True,
        gridspec_kw={"height_ratios": [3.0, 1.25], "hspace": 0.08})

    # ---- top: the two curves the question asks for ----------------------
    xi, yi, li, hi = series(by, a.arm, ("base", "recov"))
    xc, yc, lc, hc = series(by, a.arm, ("co",))

    ax.fill_between(xi, li, hi, color=IDLE_C, alpha=0.18, lw=0)
    ax.fill_between(xc, lc, hc, color=CO_C, alpha=0.18, lw=0)
    # The idle line is drawn WIDE and the pressure line NARROW on top of it.
    # They coincide to within the marker size, which is the result -- two
    # equal-weight lines would simply hide one of them and leave the reader
    # unable to tell "identical" from "only one arm was plotted".
    ax.plot(xi, yi, "-o", color=IDLE_C, ms=8.0, lw=3.6, mfc="white", mew=1.6,
            zorder=4, label="host only  (device idle)")
    ax.plot(xc, yc, "-s", color=CO_C, ms=4.4, lw=1.6, mfc="white", mew=1.4,
            zorder=5, label="host + device pressure  (%s)" % a.arm)

    # every other arm, faint: they all lie on top of each other, and that
    # coincidence IS the control -- rd_nc cannot take a snoop-filter entry at
    # all, so if it moves like rd_shared the effect is traffic, not tracking.
    for i, other in enumerate([x for x in arms if x != a.arm]):
        xo, yo, _, _ = series(by, other, ("co",))
        ax.plot(xo, yo, "-", color=FAINT[i % len(FAINT)], lw=1.0, alpha=0.85,
                zorder=2, label="other pressure arm: %s" % other)

    ax.axvline(L2_MIB, color="0.35", ls=":", lw=1.4, zorder=1)
    ax.annotate("per-core L2 = 2 MiB", xy=(L2_MIB, 0.35),
                xycoords=("data", "axes fraction"), xytext=(-7, 0),
                textcoords="offset points", ha="right", va="center",
                rotation=90, fontsize=8.5, color="0.35")
    ax.set_ylabel("host private-cache residency  (%)")
    ax.set_ylim(50, 101)
    ax.grid(alpha=0.3, lw=0.6, zorder=0)
    ax.legend(fontsize=8.2, loc="lower left", framealpha=0.93)
    ax.set_title(
        "Device active-set pressure does not move the host's private-cache cliff\n"
        "32 holder cores on socket 1, witnesses re-read after each fill; "
        "the device streams host DRAM the whole time",
        fontsize=10.5)

    # ---- bottom: the residual, which is what makes the null readable -----
    idle = dict(zip(xi, yi))
    dx = [x for x in xc if x in idle]
    dy = [yc[xc.index(x)] - idle[x] for x in dx]
    axd.axhspan(-0.5, 0.5, color="0.85", alpha=0.55, lw=0, zorder=0)
    axd.axhline(0.0, color="0.35", lw=1.0, zorder=1)
    axd.axvline(L2_MIB, color="0.35", ls=":", lw=1.4, zorder=1)
    axd.plot(dx, dy, "-s", color=CO_C, ms=5.0, lw=1.8, mfc="white", mew=1.6,
             zorder=3)
    for i, other in enumerate([x for x in arms if x != a.arm]):
        xo, yo, _, _ = series(by, other, ("co",))
        io = dict(zip(*series(by, other, ("base", "recov"))[:2]))
        axd.plot([x for x in xo if x in io],
                 [yo[xo.index(x)] - io[x] for x in xo if x in io],
                 "-", color=FAINT[i % len(FAINT)], lw=1.0, alpha=0.85, zorder=2)
    axd.set_ylim(-1.6, 1.6)
    axd.set_ylabel("co − idle\n(percentage points)", fontsize=9)
    axd.set_xlabel("private footprint PER CORE   (MiB)")
    axd.set_xscale("log", base=2)
    # Label the footprints that were actually measured. The default powers-of-2
    # ticks put three labels on a ladder whose whole point is the six rungs
    # bunched around the 2 MiB edge.
    # ...but blank the labels that would collide. The ladder deliberately
    # crowds five rungs into 1.75-2.06 MiB to resolve the edge, and five
    # overlapping numbers are less informative than the ticks alone.
    # Label the quarter-MiB values and blank the rest: the four rungs at
    # 1.875 / 1.9375 / 2.0625 MiB exist to resolve the edge, not to be read off
    # the axis, and their labels only collide with "2".
    labels = ["%g" % v if abs(v * 4 - round(v * 4)) < 1e-6 else "" for v in xi]
    axd.set_xticks(xi)
    axd.set_xticklabels(labels, fontsize=8.4)
    axd.get_xaxis().set_minor_locator(matplotlib.ticker.NullLocator())
    axd.grid(alpha=0.3, lw=0.6, zorder=0)
    axd.text(0.985, 0.09, "grey band = ±0.5 pp", transform=axd.transAxes,
             ha="right", va="bottom", fontsize=8, color="0.35")

    worst = max(abs(v) for v in dy) if dy else float("nan")
    fig.text(0.012, 0.005,
             "run %s   |   first %d rep(s) of every cell dropped as warm-up   |   "
             "largest |co − idle| on the headline arm: %.2f pp"
             % (run.name, a.drop_reps, worst),
             fontsize=7.6, color="0.35")

    out = a.out or (run / "fig1_sf_cliff_two_sided.png")
    fig.savefig(out, dpi=160, bbox_inches="tight")
    print(out)
    print("largest |co - idle| on %s: %.3f pp" % (a.arm, worst))


if __name__ == "__main__":
    main()
