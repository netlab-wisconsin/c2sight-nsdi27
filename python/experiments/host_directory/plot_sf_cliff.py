#!/usr/bin/env python3
"""Plot the sf_cliff_probe ladders.

Two figures, and the second one is the one that answers the question.

  sf_cliff.png         mean witness re-read latency (solid, left axis) and the
                       fill rate of the seed walk (dashed, right axis) against
                       the PER-CORE footprint, for 1 / 8 / 32 holder cores.
                       Six lines. If the cliff belonged to a socket-wide shared
                       structure, its position would move left as cores are
                       added -- 32 cores put 32x the lines into that structure.
                       It does not move at all.

  sf_cliff_shared.png  the same two metrics at 32 cores, disjoint vs shared
                       buffers. Both arms put the SAME bytes in each core's L2;
                       the shared arm needs 32x FEWER snoop-filter entries,
                       because one SF entry carries a sharer bitmask. The cliff
                       does not move, so the cliff is the L2.

"Holder core" = one pinned, P-state-ramped, never-sleeping thread that reads
its footprint into its own private L1/L2 and then re-reads witness lines out of
it. The count is how many of the socket's 32 physical cores are doing that at
once.

Usage:
    python3 python/experiments/host_directory/plot_sf_cliff.py log/sf_cliff/v4_...

Run as a NORMAL user: matplotlib is a --user install, so sudo ends in
ModuleNotFoundError.
"""
import argparse
import csv
import pathlib
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

MIB = 1024.0 * 1024.0
L2_MIB = 2.0          # per-core L2 on this part
# Distinct markers, not just colour: below the cliff the arms lie exactly on
# top of each other -- which IS the result -- and identical markers make that
# read as "a line appeared at 2 MiB" instead of "they were together all along".
ARMS = [("cores1", 1, "#4C78A8", "o"), ("cores8", 8, "#F58518", "^"),
        ("cores32", 32, "#54A24B", "s")]
SHARED = [("cores32", "disjoint buffers\n(32 x F lines tracked)", "#54A24B", "s"),
          ("shared32", "shared buffer\n(F lines tracked)", "#B279A2", "D")]


def load(run_dir, label):
    """scope=socket rows of one arm, sorted by per-core footprint."""
    path = pathlib.Path(run_dir) / label / "result.csv"
    if not path.exists():
        return []
    rows = [r for r in csv.DictReader(open(path, newline="")) if r["scope"] == "socket"]
    rows.sort(key=lambda r: int(r["footprint_bytes"]))
    return [{"f": int(r["footprint_bytes"]) / MIB,
             "lat": float(r["mean_ns"]),
             "bw": float(r["seed_gibs_per_core"]),
             "ncores": int(r["ncores"])} for r in rows]


def draw(ax, arms, title, subtitle):
    """Latency on ax (solid), fill rate on a twin axis (dashed)."""
    axb = ax.twinx()
    for rows, name, colour, mk in arms:
        if not rows:
            continue
        ax.plot([r["f"] for r in rows], [r["lat"] for r in rows],
                marker=mk, ls="-", ms=5, lw=1.8, color=colour, label=name,
                mfc="none", mew=1.4, zorder=3)
        good = [r for r in rows if r["bw"] > 0]
        axb.plot([r["f"] for r in good], [r["bw"] for r in good],
                 marker=mk, ls="--", ms=4, lw=1.5, color=colour, alpha=0.8,
                 mfc=colour, zorder=2)

    ax.axvline(L2_MIB, color="0.3", ls=":", lw=1.4, zorder=1)
    ax.annotate("per-core L2 = 2 MiB", xy=(L2_MIB, 0.50),
                xycoords=("data", "axes fraction"), xytext=(-7, 0),
                textcoords="offset points", ha="right", va="center",
                rotation=90, fontsize=8.5, color="0.3")

    ax.set_xscale("log", base=2)
    ax.set_xlabel("private footprint PER CORE   (MiB)")
    ax.set_ylabel("mean re-read latency  (ns)   —— solid")
    axb.set_ylabel("fill rate per core  (GiB/s)   - - - dashed")
    ax.set_ylim(0, None)
    axb.set_ylim(0, None)
    ax.grid(alpha=0.3, lw=0.6, zorder=0)
    ax.set_title(title + "\n" + subtitle, fontsize=10.5)

    handles = [Line2D([], [], color=c, marker=mk, ls="-", ms=5, mfc="none",
                      mew=1.4, label=n) for _, n, c, mk in arms]
    handles += [Line2D([], [], color="0.35", ls="-", label="latency (left)"),
                Line2D([], [], color="0.35", ls="--", label="fill rate (right)")]
    ax.legend(handles=handles, fontsize=8, loc="upper left", framealpha=0.92)
    return axb


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    a = ap.parse_args()
    run = pathlib.Path(a.run_dir)

    # ---- figure 1: the core-count ladder ---------------------------------
    arms = [(load(run, lbl), f"{n} holder core{'s' if n > 1 else ''}", c, mk)
            for lbl, n, c, mk in ARMS]
    if not any(r for r, *_ in arms):
        sys.exit(f"no scope=socket rows under {run}")

    fig, ax = plt.subplots(figsize=(7.6, 5.0))
    draw(ax, arms,
         "One cliff, at 2 MiB PER CORE, in latency and in bandwidth",
         "32 cores put 32x more lines in the socket's snoop filter than 1 core.\n"
         "The cliff does not move — so it is not the snoop filter.\n"
         "(Past the cliff the arms separate for a different reason: the SOCKET's "
         "60 MiB LLC.)")
    fig.tight_layout()
    out1 = run / "sf_cliff.png"
    fig.savefig(out1, dpi=150)
    print(out1)

    # ---- figure 2: the SF discriminator ----------------------------------
    sh = [(load(run, lbl), name, c, mk) for lbl, name, c, mk in SHARED]
    if all(r for r, *_ in sh):
        fig2, ax2 = plt.subplots(figsize=(7.6, 5.0))
        draw(ax2, sh,
             "Same L2 load, 32x different snoop-filter load — 32 cores",
             "One SF entry carries a sharer bitmask, so 32 cores reading the SAME\n"
             "lines need 32x fewer entries for identical private-cache occupancy.")
        fig2.tight_layout()
        out2 = run / "sf_cliff_shared.png"
        fig2.savefig(out2, dpi=150)
        print(out2)


if __name__ == "__main__":
    main()
