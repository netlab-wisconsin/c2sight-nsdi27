#!/usr/bin/env python3
"""
plot_path1_device — what a DEVICE cache hit costs as the device saturates.

The host figures show a cache hit that barely notices load: +1.7 ns across its
whole bandwidth range.  This is the same question asked of the CXL device's
own 256 KiB DCOH cache, and the answer is different.

Two lines, from the SAME cells:
  HIT   the measured pass, with the working set resident in the DCOH
  MISS  the warm pass that immediately preceded it, on a just-flushed buffer

Plotting them together is the point.  The gap between them IS the value of the
device cache at that load, and it closes: 4.9x at low rates, 2x at the
generator ceiling, where the hit costs in absolute terms what an idle miss did.

x is the device's own achieved bandwidth; y is the serialized victim's latency
in the FPGA's frame (no host timer floor, so it is NOT comparable to a host
latency of the same magnitude).  Both log2.

STYLE: doc/writing/plots/PLOT_STYLE.md via paperstyle.py.
"""
import csv
import hashlib
import json
import os
import statistics
import subprocess
import sys
from datetime import datetime, timezone

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.lines import Line2D                                # noqa: E402
from matplotlib.ticker import FixedLocator, FuncFormatter          # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "doc", "writing", "plots"))
from paperstyle import (apply_design_rc, INK, LEGEND_KW_TIGHT,      # noqa: E402
                        fit_left_margin, frame_axes_design,
                        frame_legend_design, FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS, FS_D_ANNOT)

C_HIT, C_MISS = "#0072B2", "#52514e"
LW, ELW, CAPSIZE = 1.8, 0.9, 2.0
TOP_PAD_IN, BOTTOM_PAD_IN, RIGHT = 0.15, 0.64, 0.985


def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()


def pct(v, q):
    if not v:
        return float("nan")
    s = sorted(v)
    if len(s) == 1:
        return s[0]
    pos = (len(s) - 1) * q
    lo = int(pos)
    return s[lo] + (s[min(lo + 1, len(s) - 1)] - s[lo]) * (pos - lo)


def load(path):
    """One point per commanded rate, median over reps."""
    cells = {}
    for r in csv.DictReader(open(path)):
        if r.get("valid") != "1":
            continue
        c = cells.setdefault(r["rate_mops_target"],
                             {"bw": [], "hit": [], "miss": []})
        c["bw"].append(float(r["bw_total_gb_s"]))
        c["hit"].append(float(r["lat_p50_ns"]))
        c["miss"].append(float(r["warm_lat_p50_ns"]))
    out = []
    for k, c in cells.items():
        if not c["hit"]:
            continue
        out.append(dict(
            bw=statistics.median(c["bw"]),
            hit=statistics.median(c["hit"]),
            hit_lo=pct(c["hit"], .25), hit_hi=pct(c["hit"], .75),
            miss=statistics.median(c["miss"]), n=len(c["hit"])))
    out.sort(key=lambda d: d["bw"])
    return out


def fmt(v, _pos):
    return ("%g" % v) if v < 1 else "%d" % round(v)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        print("usage: plot_path1_device.py <run-dir>/<row>")
        return 2
    rowdir = sys.argv[1].rstrip("/")
    csvp = os.path.join(rowdir, "result.csv")
    if not os.path.exists(csvp):
        print("MISSING %s" % csvp)
        return 1
    pts = load(csvp)
    if not pts:
        print("EMPTY %s -- no valid cells" % csvp)
        return 1

    out_dir = os.path.join(os.path.dirname(rowdir), "analysis", "figs")
    os.makedirs(out_dir, exist_ok=True)

    apply_design_rc()
    fig, ax = plt.subplots(figsize=(FIG_W_DESIGN, FIG_H_PAIR))
    fig.subplots_adjust(top=1.0 - TOP_PAD_IN / FIG_H_PAIR,
                        bottom=BOTTOM_PAD_IN / FIG_H_PAIR, right=RIGHT)
    ax.set_xscale("log", base=2)
    ax.set_yscale("log", base=2)
    ax.grid(True, which="major", zorder=0)
    ax.set_axisbelow(True)

    xs = [p["bw"] for p in pts]
    ax.plot(xs, [p["miss"] for p in pts], color=C_MISS, lw=LW, marker="s",
            ms=3.4, zorder=4)
    ax.errorbar(xs, [p["hit"] for p in pts],
                yerr=[[p["hit"] - p["hit_lo"] for p in pts],
                      [p["hit_hi"] - p["hit"] for p in pts]],
                color=C_HIT, lw=LW, marker="o", ms=3.4, elinewidth=ELW,
                capsize=CAPSIZE, capthick=ELW, zorder=5)

    ax.set_xlabel("Device Access BW (GB/s)", fontsize=FS_D_X_AXIS)
    ax.set_ylabel("Read Latency (ns)", fontsize=FS_D_Y_AXIS)
    ax.xaxis.set_major_locator(FixedLocator([0.5, 2, 8, 32]))
    ax.xaxis.set_major_formatter(FuncFormatter(fmt))
    ax.yaxis.set_major_locator(FixedLocator([96, 192, 384, 768, 1536]))
    ax.yaxis.set_major_formatter(FuncFormatter(fmt))
    ax.tick_params(labelsize=FS_D_TICK)
    frame_axes_design(ax)

    handles = [Line2D([], [], color=C_HIT, lw=LW, marker="o", ms=3.4,
                      label="DCOH hit"),
               Line2D([], [], color=C_MISS, lw=LW, marker="s", ms=3.4,
                      label="Miss (flushed)")]
    # Lower right: the hit line runs along the bottom LEFT and the miss line
    # along the top, so the bottom-right quadrant is the only empty one.
    leg = ax.legend(handles=handles, loc="lower right", ncol=1,
                    **LEGEND_KW_TIGHT)
    frame_legend_design(leg)
    leg.set_zorder(10)
    fit_left_margin(fig, ax)

    base = os.path.join(out_dir, "path1_device_dcoh")
    fig.savefig(base + ".pdf")
    fig.savefig(base + ".png", dpi=300)

    prov = {
        "script": os.path.basename(__file__),
        "generated_utc": datetime.now(timezone.utc).isoformat(),
        "git_sha": subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                                  capture_output=True, text=True).stdout.strip(),
        "source": {"path": os.path.relpath(csvp, REPO), "sha256": sha256(csvp)},
        "points": len(pts),
        "reps_per_point": [p["n"] for p in pts],
        "gap_hit_vs_miss": [round(p["miss"] / p["hit"], 2) for p in pts],
        "note": "y is the FPGA-frame serialized victim latency; it contains no "
                "host timer floor and is not comparable to a host latency of "
                "the same magnitude.",
    }
    with open(base + "_provenance.json", "w") as f:
        json.dump(prov, f, indent=2)
    print("wrote %s.pdf / .png  (%d points)" % (base, len(pts)))
    for p in pts:
        print("  %8.2f GB/s   hit %7.1f   miss %7.1f   gap %.2fx"
              % (p["bw"], p["hit"], p["miss"], p["miss"] / p["hit"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
