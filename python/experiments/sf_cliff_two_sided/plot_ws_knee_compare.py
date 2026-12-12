#!/usr/bin/env python3
"""Review render: the 2 MiB-page host_ws_knee ladders beside the 4 KiB-page rerun.

NOT a paper figure. It writes only under log/ (the paper's data/ is frozen
only after the user picks a run, spec 2026-09-11 §7.3) and reads the frozen
2026-08-14 CSV read-only.

WHY THE TWO PANELS. Both panels plot the same measurement -- the device's
serialized RdShared latency against the host antagonist's per-core working
set -- and differ only in how the antagonist's pages were laid out:

  left   2 MiB pages. The 2026-08-14 figure's own data, plus the 2026-09-11
         run whose hugepage pool was physically contiguous: with the measured
         CHA hash every core's first 2 MiB page lands in the same half of the
         slices, so the snoop filter fills at half capacity and the ladder
         falls off a cliff at 1.75 MiB/core.
  right  4 KiB pages faulted in a random order (spec rev 4). The lines spread
         over every (slice, set) pair, and the damage grows gradually.

    python3 python/experiments/sf_cliff_two_sided/plot_ws_knee_compare.py
"""

import argparse
import csv
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
PLOTS = os.path.join(REPO, "doc", "writing", "plots")
OLD_CSV = os.path.join(PLOTS, "mod_sf", "knee", "data", "host_ws_knee.csv")
RUN_2M = os.path.join(REPO, "log", "sf_cliff_two_sided", "20260911_060418_paced")
RUN_4K = os.path.join(REPO, "log", "sf_cliff_two_sided", "20260911_173621_paced")
OUT = os.path.join(REPO, "log", "sf_cliff_two_sided",
                   "figure_candidates_20260911", "compare_old_vs_new")
CORES = 32
SOLO_NS = 120.0

LEFT = [("2026-08-14, unpaced, prefetch on", None, "#1f77b4", "o"),
        ("2026-09-11 run 1 A1b, unpaced, prefetch off", "A1b_unpaced_pf_off",
         "#d62728", "s")]
RIGHT = [("A1 unpaced, prefetch on", "A1_unpaced_pf_on", "#1f77b4", "o"),
         ("A2 paced 192 GiB/s", "A2_paced_r192", "#2ca02c", "D"),
         ("A3 paced 96 GiB/s", "A3_paced_r96", "#ff7f0e", "^")]


def old_curve(path):
    xs, ys = [], []
    for r in csv.DictReader(open(path)):
        if r.get("valid") not in (None, "", "1"):
            continue
        xs.append(float(r["host_ws_mib"]))
        ys.append(float(r["latency_ns_median"]))
    return xs, ys


def step_curve(run, step):
    xs, ys = [], []
    for r in csv.DictReader(open(os.path.join(run, step, "summary.csv"))):
        xs.append(int(r["host_ws_kib"]) / 1024)
        ys.append(float(r["latency_ns_median"]))
    return xs, ys


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--old-csv", default=OLD_CSV)
    ap.add_argument("--run-2m", default=RUN_2M)
    ap.add_argument("--run-4k", default=RUN_4K)
    ap.add_argument("--out-dir", default=OUT)
    ap.add_argument("--stem", default="ws_knee_2m_vs_4k")
    a = ap.parse_args()
    if os.path.abspath(a.out_dir).startswith(os.path.abspath(PLOTS)):
        raise SystemExit("REFUSED: this is a review render; it may not write "
                         "into doc/writing/plots")

    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fig, (axl, axr) = plt.subplots(1, 2, figsize=(11, 4.2), sharey=True)
    for ax, panel, title in ((axl, LEFT, "2 MiB pages"),
                             (axr, RIGHT, "4 KiB pages, random fault order\n"
                                          "(2026-09-11 run 4)")):
        for label, step, colour, marker in panel:
            if step is None:
                xs, ys = old_curve(a.old_csv)
            else:
                run = a.run_2m if ax is axl else a.run_4k
                xs, ys = step_curve(run, step)
            ax.plot(xs, ys, marker=marker, ms=4.5, lw=1.6, color=colour,
                    label=label)
        ax.axhline(SOLO_NS, color="#7f7f7f", lw=1.0, ls=(0, (4, 3)))
        ax.text(1.02, SOLO_NS + 8, "device solo 120 ns", color="#7f7f7f",
                fontsize=8)
        ax.set_title(title, fontsize=10)
        ax.set_xlabel("Host working set (MB per core)")
        ax.set_xlim(0.9, 4.1)
        ax.grid(True, ls=(0, (2, 3)), lw=0.6, color="#cccccc")
        ax.legend(fontsize=8, loc="upper left", framealpha=0.9)
        top = ax.secondary_xaxis("top", functions=(lambda v: v * CORES,
                                                   lambda v: v / CORES))
        top.set_xlabel("total working set (MB)", fontsize=9)
        top.tick_params(labelsize=8)
    axl.set_ylabel("Device RdShared latency (ns)")
    axl.set_ylim(100, 680)
    fig.suptitle("Device hit latency vs host working set: the page layout is "
                 "part of the construction", fontsize=11)
    fig.tight_layout(rect=(0, 0, 1, 0.96))
    os.makedirs(a.out_dir, exist_ok=True)
    for ext in ("png", "pdf"):
        p = os.path.join(a.out_dir, "%s.%s" % (a.stem, ext))
        fig.savefig(p, dpi=160)
        print("wrote %s" % os.path.relpath(p, REPO))
    return 0


if __name__ == "__main__":
    sys.exit(main())
