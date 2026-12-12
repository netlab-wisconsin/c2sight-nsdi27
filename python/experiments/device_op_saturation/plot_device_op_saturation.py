#!/usr/bin/env python3
"""Standalone research plots from a completed run; no paper files are changed."""
import argparse
import csv
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

LABELS = {"rd_nc": "RdCurr", "rd_shared": "RdShared", "rd_owned": "RdOwn",
          "wr_nc": "WOWrInvF", "wr_owned": "RdOwnNoData", "wr_push": "ItoMWr",
          "mix_nc": "RdCurr + WOWrInvF"}
COLORS = {"P1": "#0072B2", "P2": "#E69F00", "P3": "#009E73", "P4": "#CC79A7",
          "HDM_I": "#0072B2", "HDM_LS_M": "#E69F00", "HDM_RS_M": "#009E73"}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--run", required=True, type=Path)
    a = ap.parse_args()
    with (a.run / "summary.csv").open() as f:
        rows = [r for r in csv.DictReader(f) if int(r["valid_reps"]) >= 3]
    ops = [op for op in LABELS if any(r["op"] == op for r in rows)]
    if not ops:
        raise SystemExit("no groups with three valid repetitions")
    fig, axs = plt.subplots((len(ops) + 2) // 3, 3, figsize=(15, 8 if len(ops) <= 6 else 11), squeeze=False)
    for ax, op in zip(axs.flat, ops):
        selected = [r for r in rows if r["op"] == op]
        keys = sorted({(r["path"], r["ports"], r["placement"]) for r in selected})
        max_x = max(float(r["rung_mops"]) for r in selected)
        for path, ports, placement in keys:
            rs = [r for r in selected if (r["path"], r["ports"], r["placement"]) == (path, ports, placement)]
            paced = sorted((r for r in rs if float(r["rung_mops"]) > 0), key=lambda r: float(r["rung_mops"]))
            name = f"{path}, {ports} ports" + (f", {placement}" if placement != "none" else "")
            color = COLORS[path]
            if paced:
                x = [float(r["rung_mops"]) for r in paced]
                y = [float(r["mops_median"]) for r in paced]
                err = [[float(r["mops_median"]) - float(r["mops_min"]) for r in paced],
                       [float(r["mops_max"]) - float(r["mops_median"]) for r in paced]]
                ax.errorbar(x, y, yerr=err, label=name, color=color, marker="o" if ports == "2" else "s",
                            markersize=3, linestyle="-" if ports == "2" else "--", capsize=2)
            for r in rs:
                if float(r["rung_mops"]) == 0:
                    # Unpaced is a separate category at the right, never x=0.
                    ux = max_x * (1.10 if ports == "1" else (1.20 if placement == "split" else 1.15))
                    y = float(r["mops_median"])
                    ax.errorbar([ux], [y], yerr=[[y - float(r["mops_min"])] , [float(r["mops_max"]) - y]],
                                color=color, marker="D" if placement == "split" else ("o" if ports == "2" else "s"),
                                linestyle="none", markersize=4, capsize=3,
                                label=None if paced else name + " (unpaced)")
        ax.plot([0, max_x], [0, max_x], color=".75", linewidth=.8, zorder=0)
        ax.axvspan(max_x * 1.05, max_x * 1.24, color=".94", zorder=-1)
        ax.text(.98, .95, "unpaced →", transform=ax.transAxes, ha="right", va="top", fontsize=8)
        ax.set(title=LABELS[op], xlabel="Offered Mops/s; unpaced at right", ylabel="Achieved Mops/s", xlim=(0, max_x * 1.24), ylim=(0, None))
        ax.grid(alpha=.2)
        ax.legend(fontsize=7, loc="upper left")
    for ax in list(axs.flat)[len(ops):]:
        ax.set_visible(False)
    fig.suptitle("Device op saturation — median [min, max], 3 repetitions\nHolder rows use initial-state passes; link limiter is not identified", fontsize=12)
    fig.tight_layout(rect=(0, 0, 1, .94))
    for ext in ("png", "pdf"):
        fig.savefig(a.run / ("saturation." + ext), dpi=180)


if __name__ == "__main__":
    main()
