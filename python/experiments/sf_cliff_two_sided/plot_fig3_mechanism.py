#!/usr/bin/env python3
"""Figure 3 (supplementary) - the mechanism, in counted snoops.

File:        python/experiments/sf_cliff_two_sided/plot_fig3_mechanism.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Figures 1 and 2 answer the two questions that were asked.  This one answers
    "how do you know it is back-invalidation", and it does so with a counter
    rather than an argument.

    LEFT: every witness cell at the 256 KiB device window -- a working set the
    device holds entirely in its own DCOH cache, so a cell with no host
    interference never reaches the host at all.  x is the measured number of
    CXL.cache H2D requests (snoops toward the device) per device op; y is that
    same cell's serialized latency.  Nine cells: three reps x {solo, host
    2 MiB/core, host 4 MiB/core}.

    They lie on a straight line through the device's own hit latency, and the
    slope is the price of one back-invalidation.

    RIGHT: how the snoop rate depends on how much the device is holding, at a
    fixed host antagonist.  It rises with the device's working set and
    saturates below 1 -- and note that the two right-hand points are in the
    regime where the device was MISSING anyway, which is why more snoops there
    make it FASTER, not slower (results doc section 2.4).

Usage (as a NORMAL user, not sudo):
    python3 python/experiments/sf_cliff_two_sided/plot_fig3_mechanism.py \
        log/sf_cliff_two_sided/<stamp>
"""
import argparse
import json
import os
import pathlib
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "bandwidth"))
from bw_sweep import parse_bw_csv  # noqa: E402

KiB = 1024
ARM_STYLE = {
    "solo":     ("#4C78A8", "o", "device alone"),
    "co2048K":  ("#54A24B", "^", "host 2 MiB/core  (max SF occupancy)"),
    "co4096K":  ("#E45756", "s", "host 4 MiB/core  (L2 thrash)"),
}


def cells(run, sub):
    """[(arm, rep, snoops_per_op, latency_ns)] for one witness directory."""
    d = pathlib.Path(run) / sub
    jp, cp = d / "h2d_witness.json", d / "h2d_witness.csv"
    if not jp.exists() or not cp.exists():
        return []
    lat = {}
    for r in parse_bw_csv(cp):
        if not r.get("case", "").startswith("h2d.shared"):
            continue
        kv = r["notes_kv"]
        m = r.get("complete_mops") or 0
        if m > 0:
            lat[(int(kv.get("rep", 0)), kv.get("arm"))] = 1000.0 / m
    out = []
    for row in json.load(open(jp))["rows"]:
        ops = row.get("ops") or 0
        c = row["counts"].get("uncore_cxldp")
        k = (row["rep"], row["arm"])
        if ops and c is not None and k in lat:
            out.append((row["arm"], row["rep"], c / ops, lat[k]))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    run = pathlib.Path(a.run_dir)

    left = cells(run, "C3a_h2d")
    if not left:
        sys.exit("no C3a_h2d witness data under %s" % run)

    # window -> [snoops/op] for the co4096K arm
    right = {}
    for sub, w in [("C3b_h2d_w65536", 64 * KiB), ("C3a_h2d", 256 * KiB),
                   ("C3b_h2d_w1048576", 1024 * KiB),
                   ("C3b_h2d_w4194304", 4096 * KiB)]:
        v = [s for arm, _, s, _ in cells(run, sub) if arm == "co4096K"]
        if v:
            right[w] = v

    fig, (axl, axr) = plt.subplots(1, 2, figsize=(11.2, 4.6))

    # ---- left: the law -------------------------------------------------
    for arm, (c, mk, lab) in ARM_STYLE.items():
        pts = [(s, l) for aa, _, s, l in left if aa == arm]
        if not pts:
            continue
        axl.plot([p[0] for p in pts], [p[1] for p in pts], mk, color=c, ms=9,
                 mfc="white", mew=2.0, ls="none", label=lab, zorder=4)

    # Least squares through all nine cells. The intercept is not fitted to the
    # hit latency -- it lands there, which is the point.
    xs = [s for _, _, s, _ in left]
    ys = [l for _, _, _, l in left]
    n = len(xs)
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx
    icept = my - slope * mx
    gx = [0.0, max(xs) * 1.08]
    axl.plot(gx, [icept + slope * v for v in gx], "-", color="0.4", lw=1.4,
             zorder=2,
             label="fit:  %.0f ns  +  %.0f ns x snoops/op" % (icept, slope))
    axl.set_xlabel("CXL.cache H2D requests per device op\n"
                   "(snoops the host sent to the device — measured, not modelled)")
    axl.set_ylabel("device serialized latency  (ns)")
    axl.set_xlim(-0.02, max(xs) * 1.08)
    axl.set_ylim(0, max(ys) * 1.12)
    axl.grid(alpha=0.3, lw=0.6, zorder=0)
    axl.legend(fontsize=8.4, loc="upper left", framealpha=0.93)
    axl.set_title("Every nanosecond the host costs the device\n"
                  "is a snoop it sent  (256 KiB device window)", fontsize=10.5)

    # ---- right: snoop rate vs how much the device holds ----------------
    ws = sorted(right)
    axr.plot(ws and [w / KiB for w in ws], [max(right[w]) for w in ws],
             "-", color="#E45756", lw=1.0, alpha=0.35, zorder=2)
    axr.plot([w / KiB for w in ws], [min(right[w]) for w in ws],
             "-", color="#E45756", lw=1.0, alpha=0.35, zorder=2)
    axr.fill_between([w / KiB for w in ws], [min(right[w]) for w in ws],
                     [max(right[w]) for w in ws], color="#E45756", alpha=0.15,
                     lw=0, zorder=1)
    axr.plot([w / KiB for w in ws],
             [sum(right[w]) / len(right[w]) for w in ws],
             "-s", color="#E45756", ms=7, lw=2.0, mfc="white", mew=1.7,
             zorder=4, label="host 4 MiB/core  (L2 thrash)")
    # The 2 MiB/core arm ONLY at the windows where it was actually run. It was
    # measured at 256 KiB and nowhere else, and drawing a flat zero across the
    # whole axis would be inventing three points that agree with the story.
    z_w, z_v = [], []
    for sub, w in [("C3b_h2d_w65536", 64 * KiB), ("C3a_h2d", 256 * KiB),
                   ("C3b_h2d_w1048576", 1024 * KiB),
                   ("C3b_h2d_w4194304", 4096 * KiB)]:
        v = [s for arm, _, s, _ in cells(run, sub) if arm == "co2048K"]
        if v:
            z_w.append(w / KiB)
            z_v.append(sum(v) / len(v))
    axr.plot(z_w, z_v, "^", color="#54A24B", ms=9, mfc="white", mew=2.0,
             ls="none", zorder=3,
             label="host 2 MiB/core  (max SF occupancy) — measured 0.000")
    axr.axvline(256, color="0.35", ls=":", lw=1.5, zorder=1)
    axr.annotate("DCOH capacity = 256 KiB", xy=(256, 0.55),
                 xycoords=("data", "axes fraction"), xytext=(7, 0),
                 textcoords="offset points", ha="left", va="center",
                 rotation=90, fontsize=8.5, color="0.35")
    axr.set_xscale("log", base=2)
    axr.set_xticks([w / KiB for w in ws])
    axr.set_xticklabels(["%g" % (w / KiB) for w in ws], fontsize=8.6)
    axr.get_xaxis().set_minor_locator(matplotlib.ticker.NullLocator())
    axr.set_xlabel("device working set  (KiB)")
    axr.set_ylabel("snoops per device op")
    axr.set_ylim(-0.04, 1.0)
    axr.grid(alpha=0.3, lw=0.6, zorder=0)
    axr.legend(fontsize=8.4, loc="upper left", framealpha=0.93)
    axr.set_title("A host core that fits in its L2 sends ZERO;\n"
                  "one that does not sends up to 0.8 per device op",
                  fontsize=10.5)

    fig.tight_layout()
    out = a.out or (run / "fig3_mechanism_snoop_witness.png")
    fig.savefig(out, dpi=160, bbox_inches="tight")
    print(out)
    print("fit: latency_ns = %.1f + %.0f * snoops_per_op   (n=%d cells)"
          % (icept, slope, n))
    for arm, rep, s, l in sorted(left):
        print("   %-9s rep%d  %.4f snoops/op  %6.1f ns  (residual %+.1f ns)"
              % (arm, rep, s, l, l - (icept + slope * s)))


if __name__ == "__main__":
    main()
