#!/usr/bin/env python3
"""Does the local snoop filter share a physical array with the Remote SF?

    Owner doc : doc/opened_issues/sf_rsf_shared_structure.md
    Input     : the *.log files written by `bin/sf_rsf_share_probe --label <arm>`

THE FIGURE IS TWO PANELS BECAUSE THE CLAIM NEEDS TWO POPULATIONS SIDE BY SIDE

    LEFT  - socket-0's HDM victims.  A remote host copy of device memory is
            tracked by the Remote SF, so this panel says whether the fill
            actually loaded the Remote SF.  It is the POSITIVE CONTROL: if it
            does not climb under the HDM fill, that arm applied no pressure and
            its right-hand panel proves nothing.
    RIGHT - a socket-1 core's own private-cache lines, i.e. the LOCAL SF.  If
            the two filters share one array, the Remote-SF pressure on the left
            must show up as eviction on the right.

    Three curves in each panel, one per fill target.  `fill_dram1` is the arm
    that carries the argument: it puts identical request load on the identical
    socket-1 CHAs but is tracked by the home's in-memory directory rather than
    the Remote SF, so it separates "the Remote SF evicted the local SF" from
    "any heavy remote traffic evicts the local SF".

READ THE s1 PANEL AS A CHANGE FROM ITS OWN N=0 VALUE, NOT AS AN ABSOLUTE

    A few of the 64 victim lines sit above the threshold in every window,
    including the zero-fill window where nothing can have evicted them.  That
    is a fixed floor of the victim layout, not an eviction, so what carries
    information is whether the curve RISES above where it starts.  The plot
    draws each arm's N=0 value as a faint horizontal rule for exactly that
    reason.
"""
import argparse
import glob
import os
import re
import sys

MiB = 1024 * 1024
LINE = 64
INK, INK_SOFT = "#0b0b0b", "#52514e"
DPI = 150

STYLE = {
    "fill_hdm":   ("#2a78d6", "o", "-",  "s0 fills HDM (Remote-SF pressure)"),
    "fill_dram1": ("#eb6834", "s", "--", "s0 fills DRAM node 1 (same CHAs, no RSF)"),
    "fill_dram0": ("#1baf7a", "^", ":",  "s0 fills DRAM node 0 (socket-0 local)"),
}
ORDER = ["fill_hdm", "fill_dram1", "fill_dram0"]

PT = re.compile(
    r"PT label=(\S+) N=(\d+) s0_med=(\d+) s0_p25=(\d+) s0_p75=(\d+) "
    r"s0_evict=([\d.]+) s1_med=(\d+) s1_p25=(\d+) s1_p75=(\d+) s1_evict=([\d.]+)")


def load(paths):
    series = {}
    for path in paths:
        with open(path) as f:
            for line in f:
                m = PT.search(line)
                if not m:
                    continue
                lab = m.group(1)
                g = [int(m.group(i)) for i in (2, 3, 4, 5)]
                series.setdefault(lab, []).append({
                    "n": g[0], "s0_med": g[1],
                    "s0_evict": float(m.group(6)), "s1_med": int(m.group(7)),
                    "s1_evict": float(m.group(10)),
                })
    for lab in series:
        series[lab].sort(key=lambda p: p["n"])
    return series


def baseline(pts, key):
    for p in pts:
        if p["n"] == 0:
            return p[key]
    return 0.0


def verdict(series):
    """The three-way read described in the module docstring."""
    hdm = series.get("fill_hdm")
    if not hdm:
        return "no fill_hdm arm — cannot conclude"
    s0_base, s0_max = baseline(hdm, "s0_evict"), max(p["s0_evict"] for p in hdm)
    if s0_max - s0_base < 30.0:
        return ("INVALID: the HDM arm's s0 column only reached %.1f%% (from "
                "%.1f%%), so the fill never loaded the Remote SF and the s1 "
                "column says nothing." % (s0_max, s0_base))
    s1_base = baseline(hdm, "s1_evict")
    s1_rise = max(p["s1_evict"] for p in hdm) - s1_base
    ctrl = series.get("fill_dram1")
    ctrl_rise = (max(p["s1_evict"] for p in ctrl) - baseline(ctrl, "s1_evict")
                 ) if ctrl else None
    out = ["Remote SF was loaded: s0 %.1f%% -> %.1f%% under the HDM fill (positive control OK)"
           % (s0_base, s0_max),
           "local SF under that pressure: s1 %.1f%% -> %.1f%% (rise %.1f pp)"
           % (s1_base, s1_base + s1_rise, s1_rise)]
    if ctrl_rise is not None:
        out.append("same measure under the no-RSF control fill: rise %.1f pp" % ctrl_rise)
    if s1_rise < 5.0:
        out.append("=> NO CAPACITY INTERFERENCE. Thrashing the Remote SF to "
                   "%.0f%% evicts nothing from the local SF, so they do not "
                   "compete for the same entries." % s0_max)
        out.append("   LIMIT: this rules out a SHARED CAPACITY POOL. It cannot "
                   "distinguish two separate arrays from one array that is "
                   "hard-partitioned by way, because neither leaks capacity.")
    elif ctrl_rise is not None and s1_rise > ctrl_rise + 10.0:
        out.append("=> SHARED: the local SF loses entries under Remote-SF "
                   "pressure and not under the matched control fill.")
    else:
        out.append("=> INCONCLUSIVE: the local SF moves under the control fill "
                   "too, so this is generic traffic/LLC pressure, not the RSF.")
    return "\n".join(out)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--out", default=None)
    args = ap.parse_args(argv)

    paths = sorted(glob.glob(os.path.join(args.run_dir, "*.log")))
    series = load(paths)
    if not series:
        print("no PT lines in %s" % args.run_dir)
        return 2

    print("Local SF vs Remote SF — shared array?")
    print("%-11s %9s %7s %10s %10s %10s %10s"
          % ("arm", "fill N", "MiB", "s0 med", "s0 evict", "s1 med", "s1 evict"))
    for lab in sorted(series, key=lambda l: (ORDER.index(l) if l in ORDER else 9, l)):
        for p in series[lab]:
            print("%-11s %9d %7.1f %9dns %9.1f%% %9dns %9.1f%%"
                  % (lab, p["n"], p["n"] * LINE / MiB, p["s0_med"],
                     p["s0_evict"], p["s1_med"], p["s1_evict"]))
        print("")
    print("VERDICT")
    print("\n".join("  " + l for l in verdict(series).split("\n")))
    print("")

    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib missing (run as non-root: it is a --user install)")
        return 0

    out = args.out or os.path.join(args.run_dir, "sf_rsf_share.png")
    fig, (ax0, ax1) = plt.subplots(1, 2, figsize=(14.0, 5.8), sharey=True)

    def frame(ax, title, sub):
        ax.grid(True, alpha=0.3, linewidth=0.7, color="#c9c8c3")
        ax.set_axisbelow(True)
        for s in ("top", "right"):
            ax.spines[s].set_visible(False)
        for s in ("left", "bottom"):
            ax.spines[s].set_color("#c9c8c3")
        ax.tick_params(colors=INK_SOFT, labelsize=9)
        ax.set_xlabel("s0 fill working set (MiB)   [64 B lines]",
                      fontsize=10, color=INK_SOFT)
        # pad leaves room for the sub-caption to sit BELOW the title instead of
        # printing on top of it.
        ax.set_title(title, fontsize=11, color=INK, pad=24)
        ax.annotate(sub, (0.5, 1.012), xycoords="axes fraction", fontsize=8.5,
                    color=INK_SOFT, ha="center", va="bottom")

    ordered = [l for l in ORDER if l in series] + \
              [l for l in series if l not in ORDER]
    for lab in ordered:
        pts = [p for p in series[lab] if p["n"] > 0]
        if not pts:
            continue
        color, marker, ls, name = STYLE.get(lab, (INK_SOFT, "o", "-", lab))
        xs = [p["n"] * LINE / MiB for p in pts]
        for ax, key in ((ax0, "s0_evict"), (ax1, "s1_evict")):
            ax.plot(xs, [p[key] for p in pts], color=color, marker=marker,
                    linestyle=ls, linewidth=2.0, markersize=6,
                    markeredgecolor="white", markeredgewidth=1.1, label=name)
        # the zero-fill floor: what the arm reads when nothing can have evicted
        ax1.axhline(baseline(series[lab], "s1_evict"), color=color,
                    linewidth=0.9, alpha=0.35, linestyle=(0, (1, 2)))

    ax0.set_ylim(-4, 104)
    frame(ax0, "socket-0's HDM victims  —  the REMOTE SF",
          "positive control: this must climb, or the arm applied no pressure")
    frame(ax1, "a socket-1 core's own lines  —  the LOCAL SF",
          "faint rules = each arm's zero-fill floor; read the RISE above it")
    ax0.set_ylabel("victim lines invalidated (%)", fontsize=10, color=INK_SOFT)
    ax0.legend(frameon=False, fontsize=8.5, loc="upper left")

    fig.suptitle("Thrash the Remote SF — does the local snoop filter lose "
                 "anything?", fontsize=13, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.92))
    fig.savefig(out, dpi=DPI)
    plt.close(fig)
    print("figure -> %s" % out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
