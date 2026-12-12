#!/usr/bin/env python3
"""Figure 2 - device bandwidth and latency vs working set, with and without host pressure.

File:        python/experiments/sf_cliff_two_sided/plot_fig2_dev_victim.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Four lines on two y axes, from one dev_victim_sweep.py run:

        bandwidth  baseline   device alone                      (left axis)
        bandwidth  under host pressure                          (left axis)
        latency    baseline   device alone                      (right axis)
        latency    under host pressure                          (right axis)

    THE X AXIS CROSSES THE DEVICE'S OWN CAPACITY EDGE, WHICH IS WHY IT IS THE
    RIGHT AXIS FOR THIS QUESTION.  The DCOH host-memory cache is 256 KiB
    (2 slices x 512 sets x 4 ways x 64 B, IP User Guide p14).  The stream loops
    over its window, so below 256 KiB every op after the first lap is served
    from the device's own SRAM and never reaches the host; above it every op
    goes to the host.  Host snoop-filter pressure can only hurt the device by
    back-invalidating the lines the device is holding -- so the hit regime is
    exactly where the damage would appear, and a flat ratio there is a strong
    null rather than a weak one.

    BANDWIDTH IS THE HARDWARE-FRAME RATE (complete_mops: FPGA cycle counter,
    engine-busy time only), and LATENCY IS THE SERIALIZED PER-OP TIME
    (1000 / complete_mops on a --serialize row, one outstanding request).  They
    are two different runs of the same corner, never one derived from the other:
    bw = concurrency / latency and the concurrency term is invisible to both.

    THE LOWER PANEL IS THE RESULT: co / solo for both metrics.  Absolute rates
    below ~256 KiB carry a requeue artifact (a 128 KiB pass is ~330 ns of engine
    work against a ~10 us host requeue), but it is identical in both arms and
    divides out of the ratio.

Usage (as a NORMAL user, not sudo -- matplotlib is a --user install):
    python3 python/experiments/sf_cliff_two_sided/plot_fig2_dev_victim.py \
        log/sf_cliff_two_sided/<stamp>/B_dev_victim
"""
import argparse
import os
import pathlib
import statistics as st
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "bandwidth"))
from bw_sweep import parse_bw_csv  # noqa: E402

KiB = 1024
DCOH_KIB = 256          # DCOH host-memory cache, 2 slices (IP UG p14)

BW_SOLO = "#4C78A8"
BW_CO   = "#E45756"
LT_SOLO = "#54A24B"
LT_CO   = "#B279A2"


def load(run_dir, hint):
    """(mode, arm, host_f, window) -> [complete_mops]"""
    csv_path = pathlib.Path(run_dir) / "dev_victim.csv"
    if not csv_path.exists():
        sys.exit("no %s" % csv_path)
    by, dropped = {}, 0
    for r in parse_bw_csv(csv_path):
        if not r.get("case", "").startswith("dev."):
            continue
        kv = r.get("notes_kv", {})
        if kv.get("hint") != hint:
            continue
        mops = r.get("complete_mops")
        err = kv.get("err")
        if mops is None or mops <= 0 or err not in (None, "", "0"):
            dropped += 1
            continue
        try:
            key = (kv["mode"], kv["arm"], int(kv.get("hostF", 0)), int(kv["window"]))
        except (KeyError, ValueError):
            continue
        by.setdefault(key, []).append(mops)
    if dropped:
        print("[fig2] dropped %d failed cell(s)" % dropped)
    return by


def med(v):
    s = sorted(v)
    n = len(s)
    return None if not n else (s[n // 2] if n % 2 else 0.5 * (s[n // 2 - 1] + s[n // 2]))


def curve(by, mode, arm, host_f):
    ws = sorted({k[3] for k in by if k[0] == mode})
    xs, ys = [], []
    for w in ws:
        m = med(by.get((mode, arm, host_f, w), []))
        if m is None:
            continue
        xs.append(w / KiB)
        ys.append(m if mode == "bw" else 1000.0 / m)   # Mops/s or ns per op
    return xs, ys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--hint", default="shared",
                    help="device hint to plot (default shared: it allocates in "
                         "the DCOH, so it has a hit regime to lose)")
    ap.add_argument("--host-f", type=int, default=None,
                    help="host antagonist footprint per core in bytes "
                         "(default: the largest in the run)")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()

    run = pathlib.Path(a.run_dir)
    by = load(run, a.hint)
    if not by:
        sys.exit("no rows for hint=%s" % a.hint)
    hostfs = sorted({k[2] for k in by if k[1] == "co"})
    if not hostfs:
        sys.exit("no co rows")
    host_f = a.host_f if a.host_f is not None else hostfs[-1]

    fig, (ax, axr) = plt.subplots(
        2, 1, figsize=(8.0, 6.8), sharex=True,
        gridspec_kw={"height_ratios": [3.0, 1.3], "hspace": 0.08})
    axb = ax.twinx()

    xs, bw_s = curve(by, "bw", "solo", 0)
    _,  bw_c = curve(by, "bw", "co", host_f)
    xl, lt_s = curve(by, "lat", "solo", 0)
    _,  lt_c = curve(by, "lat", "co", host_f)

    ax.plot(xs, bw_s, "-o", color=BW_SOLO, ms=7.5, lw=3.2, mfc="white", mew=1.6,
            zorder=4)
    ax.plot(xs, bw_c, "-s", color=BW_CO, ms=4.4, lw=1.6, mfc="white", mew=1.4,
            zorder=5)
    axb.plot(xl, lt_s, "--^", color=LT_SOLO, ms=7.0, lw=3.0, mfc="white", mew=1.6,
             zorder=4)
    axb.plot(xl, lt_c, "--D", color=LT_CO, ms=4.2, lw=1.6, mfc="white", mew=1.4,
             zorder=5)

    ax.axvline(DCOH_KIB, color="0.35", ls=":", lw=1.5, zorder=1)
    ax.annotate("DCOH host-memory cache = 256 KiB", xy=(DCOH_KIB, 0.42),
                xycoords=("data", "axes fraction"), xytext=(7, 0),
                textcoords="offset points", ha="left", va="center",
                rotation=90, fontsize=8.5, color="0.35")

    ax.set_ylabel("device read rate  (Mops/s)   —— solid", color="0.15")
    axb.set_ylabel("serialized latency per op  (ns)   - - - dashed", color="0.15")
    ax.set_ylim(0, None)
    axb.set_ylim(0, None)
    ax.grid(alpha=0.3, lw=0.6, zorder=0)

    handles = [
        Line2D([], [], color=BW_SOLO, marker="o", ls="-", ms=7.5, lw=3.2,
               mfc="white", mew=1.6, label="bandwidth — device alone"),
        Line2D([], [], color=BW_CO, marker="s", ls="-", ms=4.4, lw=1.6,
               mfc="white", mew=1.4,
               label="bandwidth — with 32 host cores hot (%d KiB/core)"
                     % (host_f // KiB)),
        Line2D([], [], color=LT_SOLO, marker="^", ls="--", ms=7.0, lw=3.0,
               mfc="white", mew=1.6, label="latency — device alone"),
        Line2D([], [], color=LT_CO, marker="D", ls="--", ms=4.2, lw=1.6,
               mfc="white", mew=1.4, label="latency — with 32 host cores hot"),
    ]
    ax.legend(handles=handles, fontsize=8.4, loc="upper left",
          bbox_to_anchor=(0.015, 0.62), framealpha=0.93)
    # The title states what THIS hint's curve shows. `shared` allocates in the
    # DCOH, so it has a hit regime that host pressure can take away; `nc`
    # (RdCurr) allocates in neither device cache, so it has no hit regime, and
    # its flat offset is the CONTROL that says how much of any `shared` number
    # is just "the host path got busier".
    if a.hint == "nc":
        title = ("The control: RdCurr caches nowhere, so host pressure costs it "
                 "a FLAT ~20 %, with no capacity edge\n"
                 "device read stream, hint=nc, host-attached DRAM on the "
                 "device's own socket; every op goes to the host, at every "
                 "working set")
    else:
        title = ("Host L2 thrashing invalidates the device's cached lines: "
                 "device latency rises where the device was hitting\n"
                 "device read stream, hint=%s, host-attached DRAM on the "
                 "device's own socket; the window is walked in a loop, so it "
                 "is warm" % a.hint)
    ax.set_title(title, fontsize=10.5)

    # ---- lower panel: the ratio, which is the instrument -----------------
    #
    # BOTH SERIES POINT THE SAME WAY. A bandwidth ratio is "co rate / solo rate"
    # (worse = smaller) and a latency ratio is "co ns / solo ns" (worse =
    # bigger), so plotting them raw would put the two halves of one figure on
    # opposite sign conventions. Both are drawn here as a DEGRADATION FACTOR --
    # how many times worse the device got -- which is solo/co for a rate and
    # co/solo for a time. Above 1 always means the host hurt the device.
    axr.axhspan(0.97, 1.03, color="0.85", alpha=0.55, lw=0, zorder=0)
    axr.axhline(1.0, color="0.35", lw=1.0, zorder=1)
    axr.axvline(DCOH_KIB, color="0.35", ls=":", lw=1.5, zorder=1)
    rb = [s / c for c, s in zip(bw_c, bw_s)]
    rl = [c / s for c, s in zip(lt_c, lt_s)]
    axr.plot(xs, rb, "-s", color=BW_CO, ms=5.0, lw=1.8, mfc="white", mew=1.5,
             zorder=3, label="bandwidth degradation")
    axr.plot(xl, rl, "--D", color=LT_CO, ms=4.6, lw=1.8, mfc="white", mew=1.5,
             zorder=3, label="latency degradation")
    # The OTHER host footprints, faint. This is the discriminator and it has to
    # be on the page: the 2 MiB/core arm is the maximum snoop-filter OCCUPANCY
    # 32 cores can create (1 Mi entries) and it moves nothing, while the
    # 4 MiB/core arm has the SAME occupancy plus continuous L2 miss/evict churn
    # and moves the device a lot. Occupancy is not what costs the device; the
    # host's eviction activity is.
    for f in [x for x in hostfs if x != host_f]:
        xo, bo = curve(by, "bw", "co", f)
        xo2, lo = curve(by, "lat", "co", f)
        bs = dict(zip(xs, bw_s))
        ls = dict(zip(xl, lt_s))
        axr.plot([x for x in xo if x in bs],
                 [bs[x] / b for x, b in zip(xo, bo) if x in bs],
                 "-", color="0.55", lw=1.1, alpha=0.9, zorder=2,
                 label="both metrics, host %d KiB/core" % (f // KiB))
        axr.plot([x for x in xo2 if x in ls],
                 [l / ls[x] for x, l in zip(xo2, lo) if x in ls],
                 "--", color="0.55", lw=1.1, alpha=0.9, zorder=2)

    axr.set_ylim(0.7, 2.6)
    axr.set_ylabel("device slowdown\n(co ÷ solo, >1 = worse)", fontsize=9)
    axr.set_xlabel("device working set  (KiB)   — walked in a loop, so warm")
    axr.set_xscale("log", base=2)
    axr.set_xticks(xs)
    axr.set_xticklabels(["%g" % v for v in xs], fontsize=8.4)
    axr.get_xaxis().set_minor_locator(matplotlib.ticker.NullLocator())
    axr.grid(alpha=0.3, lw=0.6, zorder=0)
    axr.legend(fontsize=8.2, loc="upper left", framealpha=0.93, ncol=2)
    axr.text(0.985, 0.86, "grey band = ±3 %", transform=axr.transAxes,
             ha="right", va="bottom", fontsize=8, color="0.35")

    worst_b = max(rb) if rb else float("nan")
    worst_l = max(rl) if rl else float("nan")
    fig.text(0.012, 0.005,
             "run %s   |   host antagonist: 32 physical cores of socket 1, "
             "%d KiB each, re-read in place (no cold pass)   |   "
             "worst slowdown: bandwidth %.2fx, latency %.2fx"
             % (run.name, host_f // KiB, worst_b, worst_l),
             fontsize=7.6, color="0.35")

    out = a.out or (run / ("fig2_dev_victim_%s.png" % a.hint))
    fig.savefig(out, dpi=160, bbox_inches="tight")
    print(out)
    print("worst slowdown: bandwidth %.3fx, latency %.3fx" % (worst_b, worst_l))


if __name__ == "__main__":
    main()
