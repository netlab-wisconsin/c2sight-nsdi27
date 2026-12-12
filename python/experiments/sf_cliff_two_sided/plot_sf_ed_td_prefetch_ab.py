#!/usr/bin/env python3
"""The prefetcher A/B/C figure for doc/opened_issues/sf_ed_td_discrimination.md §9.

One panel per arm, same axes.  The point of the figure is a NEGATIVE control:
the device curve (a TGEN read over CXL, immune to host prefetchers) must be the
same in all three panels, and it is.  Everything that moves is the host curve,
and it moves with the PROBE cores' prefetcher bit, not with the pressure's.

  A  pressure prefetch off, probe prefetch off   -> instrument valid
  B  pressure prefetch ON,  probe prefetch ON    -> host probe blind
  C  pressure prefetch ON,  probe prefetch off   -> same stimulus as B, valid

B and C share a stimulus, so B-vs-C is a single-variable comparison.

Usage:
  plot_sf_ed_td_prefetch_ab.py A_dir B_dir C_dir out.png
"""
import csv
import json
import os
import statistics as st
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

SHOW = [
    ("host_e",   "#1f78b4", "o", "host_e  (host core, SF/ED)"),
    ("host_llc", "#e31a1c", "^", "host_llc (LLC/TD)"),
    ("device_s", "#33a02c", "D", "device_s (CXL device)"),
]


def curve(run_dir, variant):
    with open(os.path.join(run_dir, "result.csv")) as f:
        rows = [r for r in csv.DictReader(f)
                if r["valid"] == "1" and r["variant"] == variant]
    with open(os.path.join(run_dir, "manifest.json")) as f:
        man = json.load(f)
    pairs = int(man["pressure_pairs"])

    def drop(r):
        # Arm B has no band cuts (the CLDEMOTE gate failed there), so
        # drop_resident is empty and the legacy hit test is all there is. Use
        # the legacy test EVERYWHERE so the three panels share one metric and
        # the comparison cannot be an apples-to-oranges artifact.
        return 1.0 - float(r["probe_hit_rate"])

    by_w = {}
    for r in rows:
        by_w.setdefault(float(r["host_ws_bytes"]), []).append(r)
    d0 = st.median([drop(r) for r in by_w.get(0.0, [])]) if 0.0 in by_w else 0.0
    xs, ys = [], []
    for w in sorted(by_w):
        if w == 0.0:
            continue
        d = st.median([drop(r) for r in by_w[w]])
        dc = (d - d0) / (1 - d0) if d0 < 1 else float("nan")
        xs.append(w / (1 << 20) * pairs / 32)
        ys.append(100 * max(0.0, min(1.0, dc)))
    return xs, ys, man


def main():
    a, b, c, out = sys.argv[1:5]
    arms = [
        (a, "A   pressure PF off\n     probe PF off"),
        (b, "B   pressure PF ON\n     probe PF ON"),
        (c, "C   pressure PF ON\n     probe PF off"),
    ]
    fig, axes = plt.subplots(1, 3, figsize=(10.5, 3.9), sharey=True)
    for ax, (d, title) in zip(axes, arms):
        for v, col, mk, lab in SHOW:
            xs, ys, man = curve(d, v)
            ax.plot(xs, ys, marker=mk, color=col, lw=1.7, ms=5, label=lab)
        ax.axhline(50, color="#888888", lw=0.7, ls=":")
        ax.set_title(title, fontsize=9, loc="left", family="monospace")
        ax.set_xlabel("host pressure WS (MB per CHA)")
        ax.grid(alpha=0.3, lw=0.6)
        ax.set_ylim(-4, 104)
    axes[0].set_ylabel("victims lost (%), baseline-corrected\n"
                       "one metric for all panels: 1 - probe hit rate")
    axes[0].legend(fontsize=7.5, loc="upper left", framealpha=0.92)
    axes[1].annotate("the host probe goes blind:\n"
                     "same stimulus as C, but the\n"
                     "prefetchers refill the window\n"
                     "before the probe can read it",
                     xy=(3.25, 33), xytext=(1.55, 62), fontsize=7.5,
                     color="#1f78b4",
                     arrowprops=dict(arrowstyle="->", lw=0.8, color="#1f78b4"))
    axes[1].annotate("device probe unaffected\n(TGEN read over CXL)",
                     xy=(3.25, 100), xytext=(1.35, 88), fontsize=7.5,
                     color="#33a02c",
                     arrowprops=dict(arrowstyle="->", lw=0.8, color="#33a02c"))
    fig.suptitle("The device-vs-host victim gap is the instrument, not the victim",
                 fontsize=10.5, y=0.99)
    fig.tight_layout(rect=(0, 0, 1, 0.94))
    fig.savefig(out, dpi=160)
    print(f"[written] {out}")


if __name__ == "__main__":
    main()
