#!/usr/bin/env python3
"""Analyze a percore_latency_probe run: per-core net latencies, the
bridge-path deltas (hdm-base, snoop-base), run-to-run jitter from the
rep2 cores, and the Phase-0 gate verdict
(spread > 2 x jitter ==> core position is a real signal).

Usage: python3 python/experiments/latency_breakdown/percore_analyze.py <run_dir>
"""

import csv, os, sys
from collections import defaultdict

CORNERS = ("base", "hdm", "snoop")


def load(run_dir):
    net = defaultdict(dict)   # net[(core, rep)][corner] = median - hot
    with open(os.path.join(run_dir, "summary.csv")) as f:
        for row in csv.DictReader(f):
            if not row["median_ns"]:
                continue
            net[(int(row["core"]), int(row["rep"]))][row["corner"]] = \
                float(row["median_ns"]) - float(row["hot_ns"])
    return net


def main():
    run_dir = sys.argv[1]
    net = load(run_dir)
    cores = sorted({c for (c, r) in net if r == 1})

    print(f"{'core':>4} {'base':>7} {'hdm':>7} {'snoop':>7} "
          f"{'hdm-base':>9} {'snoop-base':>11}")
    series = defaultdict(list)
    for c in cores:
        v = net[(c, 1)]
        if not all(k in v for k in CORNERS):
            print(f"{c:>4}  (incomplete)")
            continue
        dh, ds = v["hdm"] - v["base"], v["snoop"] - v["base"]
        for k in CORNERS:
            series[k].append(v[k])
        series["hdm-base"].append(dh)
        series["snoop-base"].append(ds)
        print(f"{c:>4} {v['base']:>7.1f} {v['hdm']:>7.1f} {v['snoop']:>7.1f} "
              f"{dh:>9.1f} {ds:>11.1f}")

    print("\nspread across cores (max - min):")
    for k, vals in series.items():
        print(f"  {k:>10}: {max(vals) - min(vals):6.1f} ns  "
              f"(min {min(vals):.1f}, max {max(vals):.1f})")

    jit = []
    for (c, r) in sorted(net):
        if r != 2 or (c, 1) not in net:
            continue
        for k in CORNERS:
            if k in net[(c, 1)] and k in net[(c, 2)]:
                d = net[(c, 2)][k] - net[(c, 1)][k]
                jit.append(abs(d))
                print(f"jitter cpu{c} {k:5s}: rep2-rep1 = {d:+.1f} ns")
    if jit:
        j = max(jit)
        print(f"\njitter estimate (max |rep2-rep1|): {j:.1f} ns; gate = 2x = {2*j:.1f} ns")
        for k in ("hdm-base", "snoop-base"):
            spread = max(series[k]) - min(series[k])
            verdict = "SIGNAL -> Phase 1" if spread > 2 * j else "FLAT -> stop"
            print(f"  {k}: spread {spread:.1f} ns vs gate {2*j:.1f} ns  =>  {verdict}")

    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        fig, axes = plt.subplots(2, 1, figsize=(10, 7), sharex=True)
        for k in CORNERS:
            axes[0].plot(cores, series[k], marker="o", label=k)
        axes[0].set_ylabel("net latency (ns)")
        axes[0].legend(); axes[0].grid(alpha=0.3)
        for k in ("hdm-base", "snoop-base"):
            axes[1].plot(cores, series[k], marker="o", label=k)
        axes[1].set_ylabel("bridge delta (ns)"); axes[1].set_xlabel("LS cpu")
        axes[1].legend(); axes[1].grid(alpha=0.3)
        fig.suptitle(os.path.basename(run_dir.rstrip("/")))
        png = os.path.join(run_dir, "percore.png")
        fig.savefig(png, dpi=120, bbox_inches="tight")
        print(f"plot: {png}")
    except ImportError:
        print("matplotlib unavailable; table only")


if __name__ == "__main__":
    main()
