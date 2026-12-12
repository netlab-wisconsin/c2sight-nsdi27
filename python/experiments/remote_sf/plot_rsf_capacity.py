#!/usr/bin/env python3
"""Remote-SF capacity: victim eviction rate vs fill working-set size.

    Owner doc : doc/opened_issues/hdm_remote_socket_cache_cap.md
                doc/opened_issues/bandwidth/hdm_access.md §3.5
    Input     : the *.log files written by `bin/dcoh_dir_probe --sweep ...
                --label <name>`, one machine-readable "PT label=... N=..." line
                per point.

THE MAIN PANEL IS THE MEASUREMENT: x = fill working set, y = the fraction of
victim lines that were back-invalidated.

    Hold V victim lines on one socket-0 core, have a second socket-0 core fill N
    OTHER lines, then re-read the victims.  A victim that is still tracked
    answers at cache speed; one whose Remote-SF entry was reclaimed had to be
    back-invalidated first, so it refetches across CXL.mem ~5x slower.  Each
    victim is therefore one binary vote, and the curve is the eviction rate.

WHY THE PAGE SIZE IS ON THE LEGEND, NOT IN A FOOTNOTE

    The tracker is PHYSICALLY indexed, so what fills its sets is the fill's PA
    layout, not its VA layout.  On 4 KiB pages a VA-contiguous walk is chopped
    into 64-line pieces scattered over physical memory: the sets fill
    BINOMIALLY, the unlucky ones overflow long before the structure is full,
    and the transition smears into a ramp whose midpoint moves with whatever
    threshold you pick.  On 2 MiB pages each chunk is 32768 physically
    consecutive lines, so every set of any tracker with <= 32768 sets is
    covered once per chunk -- a uniform walk, every set hits its way limit at
    the same N, and the transition is one way wide.  Comparing the two curves
    on one axis is the evidence for that claim, so both are plotted.

THE SECOND PANEL IS THE COUNTER, AND IT IS THE ONE THAT GIVES A SINGLE NUMBER

    `--bi-pmon` counts the back-invalidations directly: the home (socket 1,
    where the HDM's home agent lives) SENDS an invalidating snoop and the
    caching socket RECEIVES it.  The vote can only see the V victims, so it
    reports a fraction and needs a threshold.  The counter sees every
    back-invalidation the fill causes -- including the fill evicting its own
    earlier lines -- so above the capacity C the count grows as (N - C) and the
    x-intercept of that line IS C.

READING THE CONTROLS: USE THE MEDIAN, NOT %slow, UNLESS --slow-ns WAS FIXED

    dcoh_dir_probe derives its slow-threshold as hot + 0.6*(cold-hot).  On HDM
    that lands cleanly between the survivor and the ~1000 ns refetch.  On host
    DRAM `cold` is only ~150-190 ns, so the threshold degenerates below what a
    surviving victim costs and the column reads 80-100% at every N including
    N=0.  That is a thresholding artifact, not an eviction.  Pass an explicit
    `--slow-ns` to every arm of a comparison and the column becomes comparable
    across memory types; this script flags arms that look degenerate.
"""
import argparse
import glob
import os
import re
import sys

MiB = 1024 * 1024
LINE = 64
C_BLUE, C_ORANGE, C_AQUA, C_PLUM = "#2a78d6", "#eb6834", "#1baf7a", "#8b5fbf"
INK, INK_SOFT = "#0b0b0b", "#52514e"
DPI = 150

PT = re.compile(r"PT label=(\S+) N=(\d+) mean=(\d+) med=(\d+) p90=(\d+) slow=([\d.]+)")
KV = re.compile(r"(\w+)=(-?[\d.]+)")

# label -> (colour, marker, linestyle, display name).  Labels not listed here
# still plot; they fall through to a neutral style and their own name.
STYLE = {
    "hdm_2m":        (C_BLUE,   "o", "-",  "HDM, 2 MiB pages, 13-step ladder"),
    "hdm_2m_sparse": ("#c0392b", "*", "-", "HDM, 2 MiB pages, 4-step ladder"),
    "hdm_4k":        (C_PLUM,   "D", "--", "HDM, 4 KiB pages, 13-step ladder"),
    "dram_s1_2m":    (C_ORANGE, "s", "--", "DRAM s1 control (remote host)"),
    "dram_s0_2m":    (C_AQUA,   "^", ":",  "DRAM s0 control (local host)"),
    # older 4 KiB-only run
    "hdm":        (C_PLUM,   "D", "--", "HDM, 4 KiB pages"),
    "hdm_fine":   (C_PLUM,   "D", "--", "HDM, 4 KiB pages (fine)"),
    "dram_s1":    (C_ORANGE, "s", "--", "DRAM s1 control"),
    "dram_s0":    (C_AQUA,   "^", ":",  "DRAM s0 control"),
}
ORDER = ["hdm_2m", "hdm_2m_sparse", "hdm_4k", "hdm_fine", "hdm",
         "dram_s1_2m", "dram_s0_2m", "dram_s1", "dram_s0"]


def style_for(lab):
    if lab in STYLE:
        return STYLE[lab]
    return (INK_SOFT, "o", "-", lab)


class Point(object):
    __slots__ = ("n", "mean", "med", "p90", "slow", "kv")

    def __init__(self, n, mean, med, p90, slow, kv):
        self.n, self.mean, self.med, self.p90, self.slow, self.kv = \
            n, mean, med, p90, slow, kv

    def bi(self, key):
        """A --bi-pmon counter, or None when the run had no witness."""
        return self.kv.get(key)

    def bi_per_fill(self, key):
        """Counter normalised per filled line: raw / (N * reps)."""
        raw, reps = self.kv.get(key), self.kv.get("reps")
        if raw is None or not reps or self.n == 0:
            return None
        return raw / (self.n * reps)


def load(paths):
    series = {}
    for path in paths:
        with open(path) as f:
            for line in f:
                m = PT.search(line)
                if not m:
                    continue
                lab, n, mean, med, p90, slow = m.groups()
                kv = {}
                for k, v in KV.findall(line[m.end():]):
                    kv[k] = float(v)
                series.setdefault(lab, []).append(
                    Point(int(n), int(mean), int(med), int(p90), float(slow), kv))
    for lab in series:
        series[lab].sort(key=lambda p: p.n)
    return series


def degenerate(points):
    """True when %slow is a thresholding artifact rather than an eviction rate.

    The tell is the N=0 cell: with no fill at all, nothing can have been
    back-invalidated, so a nonzero rate there means the threshold sits below
    what a SURVIVING victim costs (see the module docstring).
    """
    for p in points:
        if p.n == 0:
            return p.slow > 20.0
    return False


def crossing(points, level=50.0):
    """Interpolate the fill N at which the eviction rate crosses @level.

    Returns (n_at_level, lo, hi) where lo/hi bracket it, or None.  On a sharp
    (2 MiB) curve lo and hi are adjacent ladder steps and the interpolation is
    worth quoting; on a smeared (4 KiB) curve they are far apart, which is
    itself the result -- so the bracket is always returned alongside.
    """
    pts = [p for p in points if p.n > 0]
    for a, b in zip(pts, pts[1:]):
        if a.slow < level <= b.slow:
            if b.slow == a.slow:
                return b.n, a.n, b.n
            f = (level - a.slow) / (b.slow - a.slow)
            return a.n + f * (b.n - a.n), a.n, b.n
    return None


def transition_width(points, lo_level=10.0, hi_level=90.0):
    """(N at 10%, N at 90%, ratio) -- how many ways wide the transition is.

    A uniform walk over a W-way structure crosses in one way, so the ratio
    should be about (W+1)/W.  A ratio of 2x or more means the sets are NOT
    filling uniformly, i.e. the layout is scattering the walk.
    """
    a, b = crossing(points, lo_level), crossing(points, hi_level)
    if not a or not b or a[0] <= 0:
        return None
    return a[0], b[0], b[0] / a[0]


# A fit is only allowed to name a capacity if it actually looks like the model.
# Measured 2026-08-11 (log/rsf_capacity_v2): the all-CHA counter sum swings
# 300x non-monotonically across the ladder and both HDM fits come back with
# R2 0.27 / 0.55 and, for the 2 MiB arm, a NEGATIVE x-intercept.  An
# x-intercept read off that is a number with no measurement behind it, so the
# gate below refuses to report one -- the raw
# sum cannot work here: summing ~34 CHAs over a multi-second window is where
# the noise lives, and this arm has neither single-CHA localisation nor a
# matched IDLE subtraction.
FIT_MIN_R2 = 0.80


def capacity_from_counter(points, key="snp_snt_s1", min_rate=0.05):
    """Least-squares x-intercept of the back-invalidation count vs N.

    Model: below the capacity C the fill installs entries into free ways and
    evicts nothing; above it every further line must reclaim one, so the count
    over a fill of N lines is max(0, N - C) per rep.  Fit the rising region and
    read C off the x-intercept -- one number, no threshold.

    Only points whose per-fill-line rate is already above @min_rate join the
    fit, so the flat pre-capacity region cannot drag the slope down.
    """
    usable = [p for p in points
              if p.n > 0 and p.bi(key) is not None and p.kv.get("reps")]
    if len(usable) < 3:
        return None
    rising = [p for p in usable if (p.bi_per_fill(key) or 0) > min_rate]
    if len(rising) < 2:
        return None
    xs = [float(p.n) for p in rising]
    ys = [p.bi(key) / p.kv["reps"] for p in rising]
    n = len(xs)
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    if sxx == 0:
        return None
    slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx
    if slope <= 0:
        return None
    intercept = mx - my / slope
    ss_tot = sum((y - my) ** 2 for y in ys)
    pred = [my + slope * (x - mx) for x in xs]
    ss_res = sum((y - q) ** 2 for y, q in zip(ys, pred))
    r2 = 1.0 - ss_res / ss_tot if ss_tot > 0 else float("nan")
    ok = r2 >= FIT_MIN_R2 and intercept > 0
    return intercept, slope, r2, len(rising), ok


def report(series):
    print("Remote-SF capacity -- victim eviction rate vs fill working set")
    print("%-12s %10s %8s %9s %9s %10s %10s"
          % ("label", "fill N", "MiB", "med ns", "evict %", "snpSnt/fil", "snpRcv/fil"))
    for lab in sorted(series, key=lambda l: (ORDER.index(l) if l in ORDER else 99, l)):
        pts = series[lab]
        deg = degenerate(pts)
        for p in pts:
            snt = p.bi_per_fill("snp_snt_s1")
            rcv = p.bi_per_fill("snp_rcv_s0")
            print("%-12s %10d %8.1f %9d %8.0f%% %10s %10s"
                  % (lab, p.n, p.n * LINE / MiB, p.med, p.slow,
                     "%.3f" % snt if snt is not None else "-",
                     "%.3f" % rcv if rcv is not None else "-"))
        if deg:
            print("  ^^ %s: %%slow is DEGENERATE (nonzero at N=0) -- threshold "
                  "sits below a surviving victim; read this arm on the median."
                  % lab)
        print("")

    print("CAPACITY")
    for lab in sorted(series, key=lambda l: (ORDER.index(l) if l in ORDER else 99, l)):
        pts = series[lab]
        if degenerate(pts):
            continue
        c = crossing(pts)
        if c:
            mid, lo, hi = c
            print("  %-12s vote 50%% crossing = %.0f lines (%.2f MiB), "
                  "bracket %d..%d" % (lab, mid, mid * LINE / MiB, lo, hi))
            w = transition_width(pts)
            if w:
                print("  %-12s   transition 10%%->90%%: %.0f -> %.0f lines "
                      "= %.2fx wide%s"
                      % (lab, w[0], w[1], w[2],
                         "  (one way => uniform fill)" if w[2] < 1.5
                         else "  (SMEARED: sets are not filling uniformly)"))
        fit = capacity_from_counter(pts)
        if fit:
            c0, slope, r2, npt, ok = fit
            if ok:
                print("  %-12s counter x-intercept = %.0f lines (%.2f MiB)  "
                      "[slope %.3f snoops/line, R2 %.4f, %d pts]"
                      % (lab, c0, c0 * LINE / MiB, slope, r2, npt))
            else:
                print("  %-12s counter: NO USABLE FIT (R2 %.2f, x-intercept "
                      "%.0f lines) -- the all-CHA sum does not follow the "
                      "(N-C) model here; see FIT_MIN_R2." % (lab, r2, c0))
    print("")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir", help="dir holding the dcoh_dir_probe *.log files")
    ap.add_argument("--out", default=None, help="PNG path")
    args = ap.parse_args(argv)

    paths = sorted(glob.glob(os.path.join(args.run_dir, "*.log")))
    if not paths:
        print("no *.log in %s" % args.run_dir)
        return 2
    series = load(paths)
    if not series:
        print("no PT lines found")
        return 2
    report(series)

    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib missing (run as non-root: it is a --user install)")
        return 0

    have_counter = any(p.bi("snp_snt_s1") is not None
                       for pts in series.values() for p in pts)
    out = args.out or os.path.join(args.run_dir, "rsf_capacity_latency.png")
    if have_counter:
        fig, (axv, axc) = plt.subplots(1, 2, figsize=(14.4, 5.8))
    else:
        fig, axv = plt.subplots(1, 1, figsize=(8.4, 5.8))
        axc = None

    def frame(ax, xlabel, ylabel, title):
        ax.grid(True, alpha=0.3, linewidth=0.7, color="#c9c8c3")
        ax.set_axisbelow(True)
        for side in ("top", "right"):
            ax.spines[side].set_visible(False)
        for side in ("left", "bottom"):
            ax.spines[side].set_color("#c9c8c3")
        ax.tick_params(colors=INK_SOFT, labelsize=9)
        ax.set_xlabel(xlabel, fontsize=10, color=INK_SOFT)
        ax.set_ylabel(ylabel, fontsize=10, color=INK_SOFT)
        ax.set_title(title, fontsize=10.5, color=INK)

    # ---- MAIN PANEL: the requested measurement ----------------------------
    # A degenerate arm is DROPPED rather than drawn flat at 90%: plotting a
    # thresholding artifact next to a real eviction rate on one y axis is the
    # single most misreadable thing this figure could do.
    ordered = sorted(series, key=lambda l: (ORDER.index(l) if l in ORDER else 99, l))
    dropped, cross_notes = [], []
    for lab in ordered:
        pts = [p for p in series[lab] if p.n > 0]
        if not pts:
            continue
        if degenerate(series[lab]):
            dropped.append(lab)
            continue
        color, marker, ls, name = style_for(lab)
        axv.plot([p.n * LINE / MiB for p in pts], [p.slow for p in pts],
                 color=color, marker=marker, linestyle=ls, linewidth=2.0,
                 markersize=6, markeredgecolor="white", markeredgewidth=1.1,
                 label=name)
        c = crossing(series[lab])
        if c and lab.startswith("hdm"):
            axv.axvline(c[0] * LINE / MiB, color=color, linestyle=(0, (1, 3)),
                        linewidth=1.2, alpha=0.8)
            cross_notes.append((color, name, c[0]))
    # The crossings land within ~1.4 MiB of each other, so annotating each at
    # its own vline overprints them into an unreadable smear.  Stack them in
    # one corner instead -- and that near-coincidence, across arms whose curve
    # SHAPES differ a lot, is itself worth being able to read.
    if cross_notes:
        txt = "50% crossings:\n" + "\n".join(
            "  %.1f MiB (%.0f Ki lines)" % (n * LINE / MiB, n / 1024.0)
            for _c, _nm, n in cross_notes)
        axv.annotate(txt, (0.58, 0.42), xycoords="axes fraction", fontsize=8.5,
                     color=INK_SOFT, va="top", ha="left")
    axv.axhline(50.0, color=INK_SOFT, linestyle=(0, (2, 3)), linewidth=1.0)
    axv.set_ylim(-3, 103)
    frame(axv, "fill working set (MiB)   [64 B lines]",
          "victim lines back-invalidated (%)",
          "victim eviction rate vs fill size")
    axv.legend(frameon=False, fontsize=8.5, loc="upper left")
    if dropped:
        axv.annotate("omitted (degenerate threshold): " + ", ".join(dropped),
                     (0.02, 0.02), xycoords="axes fraction", fontsize=7.5,
                     color=INK_SOFT)

    # ---- COUNTER PANEL: the direct back-invalidation witness ---------------
    if axc is not None:
        for lab in ordered:
            pts = [p for p in series[lab]
                   if p.n > 0 and p.bi_per_fill("snp_snt_s1") is not None]
            if not pts:
                continue
            color, marker, ls, name = style_for(lab)
            axc.plot([p.n * LINE / MiB for p in pts],
                     [p.bi_per_fill("snp_snt_s1") for p in pts],
                     color=color, marker=marker, linestyle=ls, linewidth=2.0,
                     markersize=6, markeredgecolor="white", markeredgewidth=1.1,
                     label=name)
            fit = capacity_from_counter(series[lab])
            if fit and fit[4] and lab.startswith("hdm"):
                c0 = fit[0]
                axc.axvline(c0 * LINE / MiB, color=color, linestyle=(0, (1, 3)),
                            linewidth=1.2, alpha=0.8)
                axc.annotate("x-intercept\n%.1f MiB" % (c0 * LINE / MiB),
                             (c0 * LINE / MiB, 0.02), fontsize=8.5, color=color,
                             ha="left", va="bottom", fontweight="bold",
                             xytext=(4, 0), textcoords="offset points")
        bad = [l for l in ordered
               if capacity_from_counter(series[l]) and
               not capacity_from_counter(series[l])[4] and l.startswith("hdm")]
        if bad:
            axc.annotate("NO CAPACITY READ HERE: the all-CHA sum swings 300x "
                         "non-monotonically\nand fits the (N-C) model with "
                         "R2 < 0.6, so no x-intercept is drawn.\nA usable "
                         "witness needs single-CHA localisation + a matched "
                         "IDLE arm.",
                         (0.03, 0.97), xycoords="axes fraction", fontsize=8.5,
                         color="#b03030", va="top", ha="left")
        frame(axc, "fill working set (MiB)   [64 B lines]",
              "snoops sent by the home, per filled line",
              "the direct counter -- CONTAMINATED, see the note")
        axc.legend(frameon=False, fontsize=8.5, loc="lower left")

    fig.suptitle("Remote-SF capacity: do victim HDM lines survive a fill of N "
                 "other lines?", fontsize=13, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.93))
    fig.savefig(out, dpi=DPI)
    plt.close(fig)
    print("figure -> %s" % out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
