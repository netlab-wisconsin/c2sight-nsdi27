#!/usr/bin/env python3
"""
quicklook.py -- first-look plots for a home_interference run.

Reads <run>/result.csv (schema HI_CSV_HEADER, see
src/experiments/home_interference/hi_plan.h) and writes to <run>/analysis/:

  contention.png  x = interferer achieved GiB/s, y = delta_p50 (co - solo).
                  One line per paced group (unrel_rd/wr, behind_rd/wr) plus a
                  horizontal reference at the `none` group's delta.  That
                  reference IS the ring-vs-single-pass shape offset described
                  in doc/specs/2026-08-18-home-interference-ds.zh.md section 3;
                  only the distance from it is attributable to interferer
                  traffic.

  entangle.png    co_p50 bars for none / ahead_rd / ahead_wr.  The ahead groups
                  are slaved to the victim, so they have no rung to sweep --
                  a bar chart is the honest shape for them.

Every title says which --row the data came from, and no title names a socket
id: the rows disagree on them.  On h_hdm and h_s1dram the victim + pressure are
on s1 and the interferer on s0; h_s0dram is the mirror and flips both.  Reading
"s1 pressure" off an h_s0dram plot would be exactly backwards.

Both faceted by victim_target (the victim-socket pressure rung).  Point = median over
reps, whisker = min..max over reps.  This is NOT a paper figure: it does not
use doc/writing/plots/paperstyle.py and must not be published as one.

Usage:  python3 python/experiments/home_interference/quicklook.py <run-dir>
"""
import csv
import os
import sys
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

PACED = ["unrel_rd", "unrel_wr", "behind_rd", "behind_wr", "inwin_rd", "inwin_wr", "behind_flush_rd", "behind_flush_wr", "inwin_flush_rd", "inwin_flush_wr"]
AHEAD = ["ahead_rd", "ahead_wr"]
# Per-figure series colors.  Read/write pairs share a hue so the eye groups
# them; unrel vs behind separates by hue.  Checked for CVD safety by keeping
# the two hues far apart in both lightness and hue angle.
COLOR = {
    "unrel_rd": "#4C72B0", "unrel_wr": "#A3B8DC",
    "behind_rd": "#C44E52", "behind_wr": "#E4A3A5",
    "inwin_rd": "#8172B2", "inwin_wr": "#C0B6DA",
    "behind_flush_rd": "#5A7247", "behind_flush_wr": "#A9BE9A",
    "inwin_flush_rd": "#937860", "inwin_flush_wr": "#D3B7A5",
    "none": "#666666", "ahead_rd": "#55A868", "ahead_wr": "#8CCBA1",
}
GATE_NAMES = [
    (0x01, "OVERSHOOT"), (0x02, "SATURATED"), (0x04, "EXHAUSTED"),
    (0x08, "FEW_SAMPLES"), (0x10, "OVERRUN"), (0x20, "COVERAGE"),
    (0x40, "NO_RECOVERY"), (0x80, "PRESS_OVR"), (0x100, "PARK_TIMEOUT"),
]


def fnum(s, default=float("nan")):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default


def load(run):
    path = os.path.join(run, "result.csv")
    with open(path, newline="") as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        sys.exit(f"{path}: no data rows")
    return rows


def median(xs):
    xs = sorted(xs)
    n = len(xs)
    if n == 0:
        return float("nan")
    return xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])


def group_by_reps(rows, keyfn, valfn):
    """-> {key: [values across reps]} skipping non-finite values."""
    out = defaultdict(list)
    for r in rows:
        v = valfn(r)
        if v == v:  # not NaN
            out[keyfn(r)].append(v)
    return out


def gate_summary(flags):
    if flags == 0:
        return "-"
    return "|".join(name for bit, name in GATE_NAMES if flags & bit)


def print_table(rows):
    vts = sorted({fnum(r["victim_target_gib_s"]) for r in rows})
    print(f"{'vt':>5}  {'group':10} {'rung':>8} {'achieved':>9} "
          f"{'delta_p50':>10} {'co_p50':>9} {'reps':>4}  gates")
    for vt in vts:
        sub = [r for r in rows if fnum(r["victim_target_gib_s"]) == vt]
        keyed = defaultdict(list)
        for r in sub:
            keyed[(r["group"], fnum(r["interf_target_gib_s"]))].append(r)
        for (grp, rung), rs in sorted(keyed.items(), key=lambda kv: (kv[0][0], kv[0][1])):
            ach = median([fnum(r["interf_achieved_gib_s"]) for r in rs])
            dl = median([fnum(r["delta_p50_ns"]) for r in rs])
            co = median([fnum(r["co_p50_ns"]) for r in rs])
            allg = 0
            for r in rs:
                allg |= int(fnum(r["gate_flags"], 0))
            rung_s = {0.0: "-", -1.0: "unpaced", -2.0: "slaved"}.get(rung, f"{rung:.0f}")
            print(f"{vt:5.0f}  {grp:10} {rung_s:>8} {ach:9.2f} "
                  f"{dl:10.1f} {co:9.1f} {len(rs):4d}  {gate_summary(allg)}")
        print()


def plot_contention(rows, vts, out, row_name):
    fig, axes = plt.subplots(1, len(vts), figsize=(5.2 * len(vts), 4.2), squeeze=False)
    for ax, vt in zip(axes[0], vts):
        sub = [r for r in rows if fnum(r["victim_target_gib_s"]) == vt]

        base = group_by_reps([r for r in sub if r["group"] == "none"],
                             lambda r: "none", lambda r: fnum(r["delta_p50_ns"]))
        if base["none"]:
            b = median(base["none"])
            ax.axhline(b, color=COLOR["none"], ls="--", lw=1.2, zorder=1)
            ax.annotate(f"none (shape offset) {b:+.0f} ns", (0.02, b),
                        xycoords=("axes fraction", "data"), va="bottom",
                        fontsize=8, color=COLOR["none"])

        for grp in PACED:
            g = [r for r in sub if r["group"] == grp]
            if not g:
                continue
            by_rung = defaultdict(list)
            for r in g:
                by_rung[fnum(r["interf_target_gib_s"])].append(r)
            xs, ys, lo, hi = [], [], [], []
            for rung in sorted(by_rung):
                rs = by_rung[rung]
                ach = [fnum(r["interf_achieved_gib_s"]) for r in rs]
                dl = [fnum(r["delta_p50_ns"]) for r in rs]
                if not dl:
                    continue
                xs.append(median(ach))
                ys.append(median(dl))
                lo.append(median(dl) - min(dl))
                hi.append(max(dl) - median(dl))
            if not xs:
                continue
            ax.errorbar(xs, ys, yerr=[lo, hi], marker="o", ms=4, lw=1.4,
                        capsize=3, color=COLOR[grp], label=grp, zorder=3)

        ax.set_xlabel("interferer achieved (GiB/s)")
        ax.set_ylabel("delta p50 = co - solo (ns)")
        ax.set_title(f"victim-socket pressure target = {vt:.0f} GiB/s")
        ax.grid(True, alpha=0.3)
        ax.legend(fontsize=8)
    fig.suptitle(f"home_interference [{row_name}] / contention: "
                 f"interferer traffic vs victim gdir latency", fontsize=11)
    fig.tight_layout()
    fig.savefig(out, dpi=130)
    plt.close(fig)


def plot_entangle(rows, vts, out, row_name):
    groups = ["none"] + AHEAD
    fig, ax = plt.subplots(figsize=(1.9 * len(vts) * len(groups) + 2, 4.2))
    width = 0.8 / len(groups)
    xticks, xlabels = [], []
    for i, vt in enumerate(vts):
        sub = [r for r in rows if fnum(r["victim_target_gib_s"]) == vt]
        for j, grp in enumerate(groups):
            vals = [fnum(r["co_p50_ns"]) for r in sub if r["group"] == grp]
            vals = [v for v in vals if v == v]
            if not vals:
                continue
            x = i + (j - (len(groups) - 1) / 2) * width
            m = median(vals)
            ax.bar(x, m, width=width * 0.9, color=COLOR[grp],
                   label=grp if i == 0 else None, zorder=2)
            ax.errorbar(x, m, yerr=[[m - min(vals)], [max(vals) - m]],
                        fmt="none", ecolor="#222222", capsize=3, lw=1, zorder=3)
        xticks.append(i)
        xlabels.append(f"vt={vt:.0f}")
    ax.set_xticks(xticks)
    ax.set_xticklabels(xlabels)
    ax.set_ylabel("co-run p50 (ns)")
    ax.set_title(f"home_interference [{row_name}] / entanglement: "
                 f"victim co-run latency by group")
    ax.grid(True, axis="y", alpha=0.3)
    ax.legend(fontsize=8)
    fig.tight_layout()
    fig.savefig(out, dpi=130)
    plt.close(fig)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    run = sys.argv[1].rstrip("/")
    rows = load(run)
    analysis = os.path.join(run, "analysis")
    os.makedirs(analysis, exist_ok=True)

    vts = sorted({fnum(r["victim_target_gib_s"]) for r in rows})
    print_table(rows)

    # The row is in the CSV, one value for the whole run; every title carries
    # it because the socket placement differs per row (see the module docstring).
    row_name = rows[0].get("row") or "?"
    c = os.path.join(analysis, "contention.png")
    e = os.path.join(analysis, "entangle.png")
    plot_contention(rows, vts, c, row_name)
    plot_entangle(rows, vts, e, row_name)
    print(f"wrote {c}")
    print(f"wrote {e}")


if __name__ == "__main__":
    main()
