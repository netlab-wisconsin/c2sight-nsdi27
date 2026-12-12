#!/usr/bin/env python3
"""Diagnostic plot: the mechanistic structure model against the measurement.

NOT a paper figure.  It goes under ``log/`` because what it shows is a model
that is EXCLUDED (sf_replacement_policy_model.md 7.6b) — a curve that is wrong
by 23x at one rung and 10x at another has no business sitting next to data in a
paper figure as if it were a prediction.  It belongs here so the failure can be
looked at.

Three things on one log axis, 1.0 -> 4.0 MB/CHA:

  measured        the closed-loop device miss rate (H2D hardware counter)
  structure d=1.0 the mechanistic model at the fitted hash dispersion:
                  fires 0.75 MB/CHA too early, 2110x high at 3.00
  structure d=0.2 the same model with a strongly balancing PA->CHA hash:
                  onset lands on the measurement, top end falls ~10x short

The point of the pair is that the two ends pull the one knob in opposite
directions, so no value of it fits both.

    python3 python/models/sf_contention/plot_mechanistic.py [--run-dir DIR]
"""

from __future__ import annotations

import argparse
import csv
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))

# Same validated hues as the sibling figures (dataviz validate_palette.js):
# green = the measurement, gray = a computed line, ink = structure/reference.
C_MEAS = "#468f63"
C_D10 = "#c4591e"     # orange-red: the fitted-dispersion arm
C_D02 = "#5b5b5b"     # gray: the balanced-hash arm
INK = "#0b0b0b"

DEFAULT_RUN = os.path.join(REPO, "log", "sf_contention", "mechanistic_20260818")


def load(path):
    xs, model, meas = [], [], []
    with open(path) as fh:
        for r in csv.DictReader(fh):
            xs.append(float(r["mb_per_cha"]))
            model.append(float(r["model_miss"]))
            meas.append(float(r["measured_miss"]))
    return xs, model, meas


def nz(xs, ys, floor=1e-9):
    """Drop zeros — a log axis cannot show them, and pretending otherwise by
    clamping would draw a line where the model says 'nothing happens'."""
    return zip(*[(x, y) for x, y in zip(xs, ys) if y > floor]) or ((), ())


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--run-dir", default=DEFAULT_RUN)
    args = ap.parse_args()

    p10 = os.path.join(args.run_dir, "mechanistic_d1.0.csv")
    p02 = os.path.join(args.run_dir, "mechanistic_d0.2.csv")
    for p in (p10, p02):
        if not os.path.isfile(p):
            sys.exit("missing %s — run mechanistic.py first" % p)

    x10, m10, meas = load(p10)
    x02, m02, _ = load(p02)

    fig, ax = plt.subplots(figsize=(7.4, 4.2))

    xs, ys = nz(x10, meas)
    ax.plot(xs, ys, "-^", color=C_MEAS, lw=2.0, ms=7, zorder=5,
            label="measured (H2D counter)")
    xs, ys = nz(x10, m10)
    ax.plot(xs, ys, "--o", color=C_D10, lw=1.6, ms=5.5, mfc="white", zorder=4,
            label="structure model, hash dispersion 1.0 (as fitted)")
    xs, ys = nz(x02, m02)
    ax.plot(xs, ys, "--s", color=C_D02, lw=1.6, ms=5.5, mfc="white", zorder=4,
            label="structure model, hash dispersion 0.2 (balanced hash)")

    ax.axvline(3.0, color=INK, lw=0.9, ls=(0, (6, 2, 1.5, 2)), zorder=1)
    ax.text(3.03, 3e-9, "3.0 MB/CHA = 24 ways x 2048 sets", fontsize=8.5,
            color=INK, va="bottom")

    # The two failures, named on the plot rather than left to the reader.
    ax.annotate("fires 0.75 MB/CHA early", xy=(2.25, 1.9e-5),
                xytext=(1.55, 2e-3), fontsize=8.5, color=C_D10,
                arrowprops=dict(arrowstyle="->", color=C_D10, lw=0.9))
    ax.annotate("balanced hash fixes the onset\nbut the top end falls ~10x short",
                xy=(3.9, 8.6e-2), xytext=(3.02, 6e-8), fontsize=8.5,
                color=C_D02,
                arrowprops=dict(arrowstyle="->", color=C_D02, lw=0.9))

    ax.set_yscale("log")
    ax.set_xlim(0.9, 4.15)
    ax.set_ylim(1e-9, 3.0)
    ax.set_xlabel("Host Working Set (MB/CHA)", fontsize=10)
    ax.set_ylabel("Device Miss Rate (per operation)", fontsize=10)
    ax.set_title("Mechanistic structure model vs measurement — EXCLUDED, both arms\n"
                 "(the two ends pull hash dispersion in opposite directions)",
                 fontsize=10, loc="left")
    ax.grid(True, which="major", color="#e0e0e0", lw=0.7, zorder=0)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    leg = ax.legend(loc="upper left", fontsize=8.5, frameon=True,
                    framealpha=1.0, edgecolor="#b5b5b5")
    leg.set_zorder(10)
    ax.tick_params(labelsize=9)

    fig.tight_layout()
    out = os.path.join(args.run_dir, "mechanistic_vs_measured.png")
    fig.savefig(out, dpi=160)
    plt.close(fig)
    print("wrote %s" % os.path.relpath(out, REPO))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
