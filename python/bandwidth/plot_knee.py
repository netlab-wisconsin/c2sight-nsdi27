#!/usr/bin/env python3
"""plot_knee - the DCOH capacity knee: device rate vs working set.

File:        python/bandwidth/plot_knee.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    One focused figure: x = working set (bytes, log2), y = device transaction
    rate (Mops/s), showing the 256 KiB device-cache capacity knee.

    WHY A SEPARATE FIGURE FROM bw_window_bend.png.  That plot draws the whole
    4 KiB..64 MiB ladder, and its LEFT half is the per-task ramp - the
    generator has no address wrap, so a small window means short tasks, and
    each task pays one full per-op latency on top of its issue cycles; the
    curve rises there for a reason that has nothing to do with the cache.  A
    reader looking for "the knee" sees a rise, a peak and a fall, and can
    easily read the whole hump as the result.  It is not: the finding is the
    CLIFF on the right, which this figure annotates directly.

    WHY THE `nc` CONTROL CARRIES THE ARGUMENT.  RdCurr never allocates in the
    DCOH, so it cannot show a cache-capacity effect.  It is drawn on the same
    axes and it does NOT fall at 256 KiB - it keeps climbing to the 400 Mops/s
    issue ceiling.  That is what makes the shared/owned collapse a device-cache
    result rather than some size-dependent property of the harness: the same
    harness, the same sizes, the same engine, one hint that allocates and one
    that does not.

    The knee is corroborated by a second, independent instrument at the same
    size: the SERIALIZED latency ladder (bw_dcoh_knee.png) steps 133 -> 610
    ns/op across the same edge with one outstanding request, where the requeue
    artifact cannot exist at all.  The two are deliberately NOT drawn on one
    axis - open-loop and serialized are different concurrency regimes and
    mixing their rates on a shared y would be meaningless.

    RUN AS NON-ROOT (matplotlib is a --user install here).

Usage:
    python3 python/bandwidth/plot_knee.py \
        --csv results/bw_sweep_main/window_bend.csv \
        --out-dir log/<run>/plots
"""
from __future__ import annotations

import argparse
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt              # noqa: E402
from matplotlib.lines import Line2D          # noqa: E402
from matplotlib.ticker import NullFormatter   # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bw_sweep import parse_bw_csv, fmt_size  # noqa: E402

C_BLUE, C_ORANGE, C_AQUA = "#2a78d6", "#eb6834", "#1baf7a"
INK, INK_SOFT, GRID = "#0b0b0b", "#52514e", "#d8d7d2"

# The measured device host-memory cache: 2 slices x 512 sets x 4 ways x 64 B.
DCOH_BYTES = 256 * 1024

SERIES = [
    ("RD_NC",     C_BLUE,   "nc (RdCurr) — control: never allocates", (0, (5, 2))),
    ("RD_SHARED", C_ORANGE, "shared (RdShared) — allocates",          "-"),
    ("RD_OWNED",  C_AQUA,   "owned (RdOwn) — allocates",              (0, (1, 1.6))),
]


def collect(rows):
    out = {}
    for r in rows:
        case = r.get("case", "")
        mops = r.get("complete_mops")
        ws = r.get("working_set_bytes")
        if mops is None or not ws:
            continue
        for key, _, _, _ in SERIES:
            if "." + key + "." in case or case.startswith("device." + key + "."):
                out.setdefault(key, []).append((int(ws), mops))
    for k in out:
        out[k].sort()
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--csv", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--name", default="bw_capacity_knee.png")
    args = ap.parse_args(argv)

    if not os.path.isfile(args.csv):
        print("[plot_knee] no such CSV: %s" % args.csv)
        return 2
    data = collect(parse_bw_csv(args.csv))
    if not data:
        print("[plot_knee] %s carries no window_stream rows" % args.csv)
        return 1
    os.makedirs(args.out_dir, exist_ok=True)

    fig, ax = plt.subplots(figsize=(11.2, 6.2))

    xs_all = sorted({w for v in data.values() for w, _ in v})

    # The capacity edge.
    ax.axvline(DCOH_BYTES, color=INK_SOFT, linestyle=(0, (6, 3)), linewidth=1.4, zorder=2)
    ax.text(DCOH_BYTES * 1.12, 486,
            "device cache = 256 KiB\n(2 slices x 512 sets x 4 ways x 64 B)",
            fontsize=9, color=INK, va="top", ha="left")

    handles = []
    for key, color, label, ls in SERIES:
        pts = data.get(key)
        if not pts:
            continue
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        ax.plot(xs, ys, color=color, linestyle=ls, linewidth=2.2, zorder=4)
        for w, m in pts:
            ax.plot([w], [m], marker="o", markersize=7, color=color, zorder=5,
                    markerfacecolor=color, markeredgecolor=color,
                    markeredgewidth=1.6)
        handles.append(Line2D([0], [0], color=color, linestyle=ls, linewidth=2.2,
                              marker="o", markersize=7, label=label))

    # Annotate the cliff itself with the two numbers that define it.
    # Two numbers, kept distinct on purpose. The EDGE-TO-FLOOR ratio spans
    # three ladder points (256K -> 384K -> 512K -> 1M), so calling it "one
    # step" would overstate the cliff; the single-step drop at the edge is the
    # 256K -> 384K one. Both belong on the figure, neither should be quoted as
    # the other.
    sh = {w: m for w, m in data.get("RD_SHARED", [])}
    if DCOH_BYTES in sh and 1024 * 1024 in sh:
        top, bot = sh[DCOH_BYTES], sh[1024 * 1024]
        step = sh.get(384 * 1024)
        ax.annotate("", xy=(1024 * 1024, bot), xytext=(DCOH_BYTES, top),
                    arrowprops=dict(arrowstyle="->", color=INK, linewidth=1.8,
                                    connectionstyle="arc3,rad=-0.32"), zorder=6)
        txt = "THE KNEE\n%.0f → %.0f Mops/s   (%.2fx)\nedge to floor, 256K → 1M" % (
            top, bot, top / bot)
        if step:
            txt += "\n\nfirst step 256K → 384K: %.2fx" % (top / step)
        ax.text(1024 * 1024 * 1.6, 300, txt,
                fontsize=10.5, color=INK, va="center", ha="left", fontweight="bold")

    for y, lab in ((397.6, "TGEN issue ceiling ~398 Mops/s"),
                   (127.0, "DCOH allocation rate ~127 Mops/s")):
        ax.axhline(y, color=INK_SOFT, linestyle=":", linewidth=1.1, zorder=1)
        ax.text(min(xs_all) * 0.9, y + 6, lab, fontsize=8, color=INK_SOFT)

    ax.set_xscale("log", base=2)
    major = [w for w in xs_all if (w // 4096) and (w & (w - 1)) == 0
             and (w.bit_length() - 13) % 2 == 0]
    if DCOH_BYTES in xs_all and DCOH_BYTES not in major:
        major.append(DCOH_BYTES)
    major = sorted(set(major))
    ax.set_xticks(major)
    ax.set_xticklabels([fmt_size(w) for w in major], fontsize=9.5)
    ax.set_xticks(xs_all, minor=True)          # every measured point still ticks
    # ...but unlabelled. matplotlib's log formatter otherwise writes the minor
    # ticks as 2^13 / 1.5 x 2^19, which is both unreadable and inconsistent
    # with the KiB/MiB labels on the majors.
    ax.xaxis.set_minor_formatter(NullFormatter())
    ax.tick_params(axis="x", which="minor", length=3, colors=INK_SOFT)
    ax.set_xlim(min(xs_all) * 0.82, max(xs_all) * 1.25)
    ax.set_ylim(0, 500)
    ax.set_xlabel("working set — walked window (bytes, log2); "
                  "allocation always >= 2 MiB", fontsize=10.5, color=INK)
    ax.set_ylabel("device transaction rate (Mops/s, hardware frame)",
                  fontsize=10.5, color=INK)
    ax.set_title("The DCOH capacity knee — device read rate vs working set\n"
                 "`nc` never allocates and does NOT fall at the edge: that is what "
                 "makes the collapse a device-cache result",
                 fontsize=12.5, color=INK, pad=14)
    ax.grid(True, color=GRID, linewidth=0.8, alpha=0.85)
    ax.set_axisbelow(True)
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(GRID)
    ax.tick_params(colors=INK_SOFT, labelsize=9)

    ax.legend(handles=handles, fontsize=9, frameon=False, loc="upper left",
              bbox_to_anchor=(0.545, 0.47))

    fig.tight_layout()
    p = os.path.join(args.out_dir, args.name)
    fig.savefig(p, dpi=150, facecolor="white")
    plt.close(fig)
    print("[plot_knee] wrote %s" % p)
    return 0


if __name__ == "__main__":
    sys.exit(main())
