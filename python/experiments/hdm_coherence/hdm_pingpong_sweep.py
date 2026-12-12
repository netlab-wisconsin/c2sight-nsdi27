#!/usr/bin/env python3
"""hdm_pingpong_sweep — performance harness for the cross-socket HDM
ping-pong (OQ4). Two modes, each self-contained in ONE log/ directory:

  --mode bw  (default): sweep BANDWIDTH over a 1..32 thread-pair ladder, find
      the saturation plateau, and plot pairs vs bandwidth. Outputs land in
      log/pingpong_saturation_<timestamp>/.

  --mode lat: RANDOMIZED ping-pong. Each "test" pins a random S0 core + random S1
      core and a page on a random node (S0/S1 DRAM or HDM), then ping-pongs
      --iters random lines of that page (a short alternation each), and frees;
      repeated over --tests tests (total episodes = tests*iters). Per-test CHA
      counters + a per-origin (hdm/dram_s0/dram_s1) latency distribution land in
      log/pingpong_latency_<timestamp>/.

----------------------------------------------------------------------------
HOW TO RUN  (always sudo — the binary needs root for MMIO/MSR; run from repo root)
----------------------------------------------------------------------------

  # Bandwidth saturation sweep (default mode):
  sudo python3 python/experiments/hdm_coherence/hdm_pingpong_sweep.py --mode bw

  # Randomized latency with quick defaults (64 tests x 256 lines/test):
  sudo python3 python/experiments/hdm_coherence/hdm_pingpong_sweep.py --mode lat

  # FULL randomized latency — the main "where does the extra HDM time go" run.
  # More tests + lines + handoffs/line for tighter per-origin distributions and
  # counters; expect a few minutes:
  sudo python3 python/experiments/hdm_coherence/hdm_pingpong_sweep.py --mode lat --tests 256 --iters 512 --handoffs-per-line 128

Latency knobs: --tests M (independent random tests), --iters N (random lines /
episodes per test), --handoffs-per-line H (alternation length per line),
--cores-per-socket N (random core pool size per socket), --rand-nodes s0,s1,hdm
(which nodes a page may land on), --seed S (0 = time-based). The HitMe/OSB
diagnostic pass is ON by default; add --lat-primary-only for a faster run. Add
--dry-run to print the binary command without running anything.

Latency outputs (in log/pingpong_latency_<timestamp>/): master.csv (per-origin
summary), latency_sweep_analysis.txt (per-origin latency + per-handoff CHA
counters + latency-by-home-CHA), latency_by_cha.svg, the per-origin
latency_distribution.txt / latency_histogram.svg|png, latency_stats.csv, and the
binary's raw per-test lat_summary.csv.

Bandwidth notes below; the latency mode shares the same scenarios, cores, CLST
control, and one-directory / dependency-free-plot conventions.

Everything (per-point CSVs, raw latency samples, the binary's own rpt/clst
logs, the reduced master/stats CSV, the summary, the plot, and a copy of
stdout) lands in the single run directory.

This is the "how fast" companion to OQ3 (see doc/opened_issues/
hdm_pingpong_bandwidth_latency.md). For each pairs value it runs
bin/hdm_pingpong_perf once (all selected scenarios, --reps repeats),
reduces reps to a median, and derives net-handoff bandwidth from CHA
SNOOP_RESP.LND (WORK-IDLE) — NOT from store counts.

On this host (32 physical cores/socket: S0=cpu0-31, S1=cpu32-63) a 1..32 sweep
with --cpu-a 0 --cpu-b 32 uses only physical cores, no SMT siblings. The
default scenarios are the three that scale cleanly to 32 pairs; HDM.samesock is
a same-socket floor that can't reach 32 pairs and is left out of the plot.

The plot is written as a dependency-free SVG (always) and as a PNG if
matplotlib happens to be installed.

Run under sudo (the binary needs root for MMIO/MSR).
"""

import argparse
import csv
import datetime
import math
import os
import pathlib
import shlex
import statistics
import subprocess
import sys

# Reuse the reduction + plateau logic from the general sweeper.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hdm_pingpong_bw_ladder import reduce_point, find_plateau, chown_to_sudo_user  # noqa: E402

PLOT_SCENARIOS = ("HDM.xsock", "DRAM.s1home", "DRAM.s0home")
PALETTE = ("#1f77b4", "#d62728", "#2ca02c", "#9467bd", "#ff7f0e")


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def parse_args():
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter, description=__doc__)
    ap.add_argument("--mode", choices=("bw", "lat"), default="bw",
                    help="bw = pairs saturation sweep + bandwidth plot; "
                         "lat = many-sample latency run + distribution + histogram plot")
    ap.add_argument("--iters", type=int, default=256,
                    help="(lat) random lines (episodes) per test; total episodes = tests*iters")
    ap.add_argument("--hist-bins", type=int, default=80,
                    help="(lat) number of histogram bins for the 'hill' plot (default 80)")
    ap.add_argument("--tests", type=int, default=64,
                    help="(lat) independent random tests (default 64)")
    ap.add_argument("--handoffs-per-line", type=int, default=64,
                    help="(lat) ping-pong handoffs per random line (default 64)")
    ap.add_argument("--cores-per-socket", type=int, default=32,
                    help="(lat) physical cores/socket for the random core pool (default 32)")
    ap.add_argument("--rand-nodes", default="s0,s1,hdm",
                    help="(lat) random page-placement pool: comma list of s0,s1,hdm (default all)")
    ap.add_argument("--seed", type=int, default=0,
                    help="(lat) PRNG seed; 0 = time-based (default 0)")
    ap.add_argument("--full", action="store_true",
                    help="(bw) also run the BCST/DIRECT/HitMe diagnostic passes per point")
    ap.add_argument("--lat-primary-only", action="store_true",
                    help="(lat) skip the HitMe/OSB diagnostic pass B (faster; pass B is ON by default)")
    ap.add_argument("--max-pairs", type=int, default=32,
                    help="top of the thread-pair ladder (default 32)")
    ap.add_argument("--min-pairs", type=int, default=1)
    ap.add_argument("--step", type=int, default=1,
                    help="pair-count step (default 1 = every integer 1..max)")
    ap.add_argument("--lines-per-pair", type=int, default=4096,
                    help="lines each pair contends over (default 4096 = 256 KiB/pair)")
    ap.add_argument("--duration-ms", type=int, default=1000)
    ap.add_argument("--warmup-ms", type=int, default=50)
    ap.add_argument("--reps", type=int, default=3, help="reps per point; median used (default 3)")
    ap.add_argument("--scenarios", default=",".join(PLOT_SCENARIOS),
                    help="comma list to sweep/plot (default: the 3 cross-socket scenarios)")
    ap.add_argument("--cpu-a", type=int, default=0, help="socket-0 base core (default 0)")
    ap.add_argument("--cpu-b", type=int, default=32, help="socket-1 base core (default 32)")
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--clst", choices=("first", "all", "none"), default="first",
                    help="HDM CLST device-visibility capture: first point / every / never")
    ap.add_argument("--plateau-pct", type=float, default=0.05,
                    help="fractional gain below which a point is 'no gain' (default 0.05)")
    ap.add_argument("--plateau-runs", type=int, default=3,
                    help="consecutive no-gain points to call saturation (default 3)")
    ap.add_argument("--early-stop", action="store_true",
                    help="stop once the primary scenario saturates (+--overshoot points)")
    ap.add_argument("--overshoot", type=int, default=4,
                    help="extra points past saturation when --early-stop (default 4)")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    ap.add_argument("--dry-run", action="store_true")
    return ap.parse_args()


# ---------------------------------------------------------------------------
# stdout tee (so the run dir has a full transcript)
# ---------------------------------------------------------------------------
class _Tee:
    def __init__(self, *streams):
        self.streams = streams

    def write(self, s):
        for st in self.streams:
            st.write(s)
            st.flush()

    def flush(self):
        for st in self.streams:
            st.flush()


# ---------------------------------------------------------------------------
# One stress point -> list of per-rep CSV row dicts
# ---------------------------------------------------------------------------
def run_point(args, run_dir, pairs, do_clst):
    point_csv = run_dir / f"point_p{pairs:02d}.csv"
    cmd = [
        "sudo", os.path.join(args.bin_dir, "hdm_pingpong_perf"),
        "--mode", "bw",
        "--pairs", str(pairs),
        "--lines-per-pair", str(args.lines_per_pair),
        "--duration-ms", str(args.duration_ms),
        "--warmup-ms", str(args.warmup_ms),
        "--reps", str(args.reps),
        "--scenarios", args.scenarios,
        "--cpu-a", str(args.cpu_a),
        "--cpu-b", str(args.cpu_b),
        "--bdf", args.bdf,
        "--log-dir", str(run_dir),
        "--csv", str(point_csv),
    ]
    if args.full:
        cmd.append("--full")
    if not do_clst:
        cmd.append("--no-clst")

    print(f"[sat] pairs={pairs:2d}: {' '.join(shlex.quote(c) for c in cmd)}")
    if args.dry_run:
        return []
    try:
        subprocess.run(cmd, check=True)
    except subprocess.CalledProcessError as e:
        print(f"[sat] WARN: pairs={pairs} failed (rc={e.returncode}) — skipping point")
        return []
    if not point_csv.exists():
        print(f"[sat] WARN: no CSV for pairs={pairs}")
        return []
    with open(point_csv, newline="") as f:
        return list(csv.DictReader(f))


# ---------------------------------------------------------------------------
# Dependency-free SVG line chart
# ---------------------------------------------------------------------------
def _xml_escape(s):
    return (str(s).replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;"))


def _nice_ceil(v):
    if v <= 0:
        return 1.0
    exp = math.floor(math.log10(v))
    base = 10 ** exp
    for m in (1, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10):
        if v <= m * base:
            return m * base
    return 10 * base


# ── socket display remap (LABELS ONLY) ───────────────────────────────────────
# Compound legend tokens: s0 -> RS (remote socket), s1 -> LS (local socket).
# The dict KEYS ('DRAM.s0home'), CSV 'origin' values ('dram_s0') and sample
# filenames ('lat_samples_dram_s0_toS0.txt') are DATA and stay s0/s1 -- call this
# only on the copy of a string that gets drawn into a chart legend/label.
def disp_label(s):
    for a, b in (("s0home", "RShome"), ("s1home", "LShome"),
                 ("dram_s0", "dram_RS"), ("dram_s1", "dram_LS"),
                 ("toS0", "toRS"), ("toS1", "toLS")):
        s = s.replace(a, b)
    return s


def write_svg(path, series, sat, title, xlabel, ylabel):
    """series: {name: [(x, y), ...]}; sat: {name: (sat_x, sat_y)}."""
    W, H = 960, 580
    ml, mr, mt, mb = 84, 215, 56, 72
    pw, ph = W - ml - mr, H - mt - mb

    xs = [x for pts in series.values() for x, _ in pts]
    ys = [y for pts in series.values() for _, y in pts]
    if not xs or not ys:
        xs, ys = [1], [1]
    xmin, xmax = min(xs), max(xs)
    if xmax == xmin:
        xmax = xmin + 1
    ymax = _nice_ceil(max(ys) * 1.08)
    ymin = 0.0

    def sx(x):
        return ml + (x - xmin) / (xmax - xmin) * pw

    def sy(y):
        return mt + ph - (y - ymin) / (ymax - ymin) * ph

    out = []
    out.append(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" '
               f'viewBox="0 0 {W} {H}" font-family="DejaVu Sans, Arial, sans-serif">')
    out.append(f'<rect width="{W}" height="{H}" fill="white"/>')
    out.append(f'<text x="{W/2:.0f}" y="30" text-anchor="middle" font-size="19" '
               f'font-weight="bold">{_xml_escape(title)}</text>')

    # y gridlines + labels
    ydivs = 5
    for i in range(ydivs + 1):
        yv = ymax * i / ydivs
        py = sy(yv)
        out.append(f'<line x1="{ml}" y1="{py:.1f}" x2="{ml+pw}" y2="{py:.1f}" '
                   f'stroke="#e6e6e6" stroke-width="1"/>')
        out.append(f'<text x="{ml-10}" y="{py+4:.1f}" text-anchor="end" '
                   f'font-size="12" fill="#333">{yv:.2f}</text>')
    # x ticks
    step = 1 if (xmax - xmin) <= 12 else (2 if (xmax - xmin) <= 24 else 4)
    xt = xmin
    seen = set()
    while xt <= xmax:
        px = sx(xt)
        out.append(f'<line x1="{px:.1f}" y1="{mt}" x2="{px:.1f}" y2="{mt+ph}" '
                   f'stroke="#f2f2f2" stroke-width="1"/>')
        out.append(f'<text x="{px:.1f}" y="{mt+ph+20:.1f}" text-anchor="middle" '
                   f'font-size="12" fill="#333">{int(xt)}</text>')
        seen.add(xt)
        xt += step
    if xmax not in seen:
        px = sx(xmax)
        out.append(f'<text x="{px:.1f}" y="{mt+ph+20:.1f}" text-anchor="middle" '
                   f'font-size="12" fill="#333">{int(xmax)}</text>')

    # axes
    out.append(f'<line x1="{ml}" y1="{mt}" x2="{ml}" y2="{mt+ph}" stroke="#333" stroke-width="1.5"/>')
    out.append(f'<line x1="{ml}" y1="{mt+ph}" x2="{ml+pw}" y2="{mt+ph}" stroke="#333" stroke-width="1.5"/>')
    out.append(f'<text x="{ml+pw/2:.0f}" y="{H-22}" text-anchor="middle" font-size="14">{_xml_escape(xlabel)}</text>')
    out.append(f'<text x="22" y="{mt+ph/2:.0f}" text-anchor="middle" font-size="14" '
               f'transform="rotate(-90 22 {mt+ph/2:.0f})">{_xml_escape(ylabel)}</text>')

    # series
    legend_y = mt + 6
    for idx, (name, pts) in enumerate(series.items()):
        color = PALETTE[idx % len(PALETTE)]
        pts = sorted(pts, key=lambda t: t[0])
        if pts:
            poly = " ".join(f"{sx(x):.1f},{sy(y):.1f}" for x, y in pts)
            out.append(f'<polyline points="{poly}" fill="none" stroke="{color}" stroke-width="2.2"/>')
            for x, y in pts:
                out.append(f'<circle cx="{sx(x):.1f}" cy="{sy(y):.1f}" r="2.8" fill="{color}"/>')
        # saturation marker
        smark = ""
        if name in sat and sat[name][0] is not None:
            stx, sty = sat[name]
            out.append(f'<line x1="{sx(stx):.1f}" y1="{mt}" x2="{sx(stx):.1f}" y2="{mt+ph}" '
                       f'stroke="{color}" stroke-width="1.2" stroke-dasharray="5,4" opacity="0.6"/>')
            out.append(f'<rect x="{sx(stx)-4:.1f}" y="{sy(sty)-4:.1f}" width="8" height="8" '
                       f'fill="white" stroke="{color}" stroke-width="2"/>')
            smark = f"  (sat@{int(stx)}: {sty:.2f})"
        # legend entry
        ly = legend_y + idx * 22
        out.append(f'<line x1="{ml+pw+16}" y1="{ly}" x2="{ml+pw+40}" y2="{ly}" stroke="{color}" stroke-width="3"/>')
        out.append(f'<text x="{ml+pw+46}" y="{ly+4}" font-size="12.5" fill="#222">'
                   f'{_xml_escape(name + smark)}</text>')

    out.append('</svg>')
    with open(path, "w") as f:
        f.write("\n".join(out))


def write_png_if_possible(path, series, sat, title, xlabel, ylabel):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception:
        return False
    fig, ax = plt.subplots(figsize=(9.6, 5.8), dpi=120)
    for idx, (name, pts) in enumerate(series.items()):
        pts = sorted(pts, key=lambda t: t[0])
        if not pts:
            continue
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        c = PALETTE[idx % len(PALETTE)]
        lbl = name
        if name in sat and sat[name][0] is not None:
            stx, sty = sat[name]
            ax.axvline(stx, color=c, ls="--", lw=1, alpha=0.5)
            ax.scatter([stx], [sty], marker="s", facecolors="white", edgecolors=c, s=70, zorder=5)
            lbl = f"{name} (sat@{int(stx)})"
        ax.plot(xs, ys, "-o", color=c, ms=4, label=lbl)
    ax.set_title(title)
    ax.set_xlabel(xlabel)
    ax.set_ylabel(ylabel)
    ax.grid(True, alpha=0.3)
    ax.set_ylim(bottom=0)
    ax.legend(loc="lower right", fontsize=9)
    fig.tight_layout()
    fig.savefig(path)
    plt.close(fig)
    return True


# ---------------------------------------------------------------------------
# Latency distribution + histogram "hill" (dependency-free)
# ---------------------------------------------------------------------------
def read_samples(path):
    out = []
    try:
        with open(path) as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                out.append(int(line))
    except OSError:
        return []
    return out


def pctl(sorted_s, q):
    n = len(sorted_s)
    if n == 0:
        return 0
    return sorted_s[min(n - 1, int(q * (n - 1)))]


def dist_stats(sorted_s):
    n = len(sorted_s)
    mean = sum(sorted_s) / n
    std = (sum((x - mean) ** 2 for x in sorted_s) / n) ** 0.5
    return {"n": n, "min": sorted_s[0], "p1": pctl(sorted_s, .01), "p25": pctl(sorted_s, .25),
            "p50": pctl(sorted_s, .50), "p75": pctl(sorted_s, .75), "p90": pctl(sorted_s, .90),
            "p95": pctl(sorted_s, .95), "p99": pctl(sorted_s, .99), "max": sorted_s[-1],
            "mean": round(mean, 1), "std": round(std, 1)}


def ascii_hist(sorted_s, bins=20, width=48, cap_q=0.99):
    lo, hi = sorted_s[0], pctl(sorted_s, cap_q)
    if hi <= lo:
        hi = lo + 1
    bw = (hi - lo) / bins
    counts = [0] * bins
    over = 0
    for x in sorted_s:
        if x > hi:
            over += 1
            continue
        counts[min(bins - 1, int((x - lo) / bw))] += 1
    mx = max(counts) or 1
    lines = []
    for b in range(bins):
        a = lo + b * bw
        lines.append(f"    {a:8.0f}..{a + bw:8.0f} ns | {'#' * int(width * counts[b] / mx)} {counts[b]}")
    lines.append(f"    (> p{int(cap_q*100)}={hi:.0f} ns: {over} samples not shown)")
    return "\n".join(lines)


def _hist_density(sorted_s, lo, hi, bins):
    """Histogram of @sorted_s over [lo,hi] in @bins; returns (centers, fracs)
    where fracs[i] = fraction of ALL samples falling in bin i (so curves with
    the same bin width are directly comparable; the area under a curve is the
    in-range fraction)."""
    bw = (hi - lo) / bins if hi > lo else 1.0
    counts = [0] * bins
    for x in sorted_s:
        if x < lo or x > hi:
            continue
        counts[min(bins - 1, int((x - lo) / bw))] += 1
    n = len(sorted_s) or 1
    centers = [lo + (i + 0.5) * bw for i in range(bins)]
    fracs = [c / n for c in counts]
    return centers, fracs


def write_hist_svg(path, series, title, xlabel, xmin, xmax, bins=80):
    """The 'hill' plot: one overlaid frequency-polygon (filled, translucent) per
    series. series: list of (label, color, dash_bool, sorted_samples)."""
    W, H = 1000, 600
    ml, mr, mt, mb = 84, 300, 56, 76
    pw, ph = W - ml - mr, H - mt - mb
    if xmax <= xmin:
        xmax = xmin + 1.0

    hills, ymax = [], 0.0
    for (label, color, dash, s) in series:
        centers, fracs = _hist_density(s, xmin, xmax, bins)
        hills.append((label, color, dash, centers, fracs))
        ymax = max(ymax, max(fracs) if fracs else 0.0)
    ymax = _nice_ceil(ymax * 1.10) if ymax > 0 else 1.0

    def sx(x):
        return ml + (min(max(x, xmin), xmax) - xmin) / (xmax - xmin) * pw

    def sy(y):
        return mt + ph - (y / ymax) * ph

    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" '
           f'viewBox="0 0 {W} {H}" font-family="DejaVu Sans, Arial, sans-serif">',
           f'<rect width="{W}" height="{H}" fill="white"/>',
           f'<text x="{W/2:.0f}" y="30" text-anchor="middle" font-size="18" '
           f'font-weight="bold">{_xml_escape(title)}</text>']

    # y gridlines (fraction of samples per bin) + labels as percent
    for i in range(5):
        yv = ymax * i / 4.0
        py = sy(yv)
        out.append(f'<line x1="{ml}" y1="{py:.1f}" x2="{ml+pw}" y2="{py:.1f}" stroke="#e6e6e6"/>')
        out.append(f'<text x="{ml-10}" y="{py+4:.1f}" text-anchor="end" font-size="12" fill="#333">{yv*100:.1f}%</text>')
    # x ticks (nice steps spanning [xmin,xmax])
    step = _nice_ceil((xmax - xmin) / 7.0)
    xt = math.floor(xmin / step) * step
    while xt <= xmax + 1e-9:
        if xt >= xmin - 1e-9:
            px = sx(xt)
            out.append(f'<line x1="{px:.1f}" y1="{mt}" x2="{px:.1f}" y2="{mt+ph}" stroke="#f2f2f2"/>')
            out.append(f'<text x="{px:.1f}" y="{mt+ph+20:.1f}" text-anchor="middle" font-size="12" fill="#333">{xt:.0f}</text>')
        xt += step
    # axes + labels
    out.append(f'<line x1="{ml}" y1="{mt}" x2="{ml}" y2="{mt+ph}" stroke="#333" stroke-width="1.5"/>')
    out.append(f'<line x1="{ml}" y1="{mt+ph}" x2="{ml+pw}" y2="{mt+ph}" stroke="#333" stroke-width="1.5"/>')
    out.append(f'<text x="{ml+pw/2:.0f}" y="{H-22}" text-anchor="middle" font-size="14">{_xml_escape(xlabel)}</text>')
    out.append(f'<text x="22" y="{mt+ph/2:.0f}" text-anchor="middle" font-size="14" '
               f'transform="rotate(-90 22 {mt+ph/2:.0f})">fraction of samples per bin</text>')

    base = sy(0.0)
    for idx, (label, color, dash, centers, fracs) in enumerate(hills):
        da = ' stroke-dasharray="6,4"' if dash else ''
        # filled hill (drop to baseline at both ends)
        fill = (f"M {sx(centers[0]):.1f},{base:.1f} "
                + " ".join(f"L {sx(x):.1f},{sy(y):.1f}" for x, y in zip(centers, fracs))
                + f" L {sx(centers[-1]):.1f},{base:.1f} Z")
        out.append(f'<path d="{fill}" fill="{color}" fill-opacity="0.16" stroke="none"/>')
        # crisp top outline
        top = " ".join(f"{sx(x):.1f},{sy(y):.1f}" for x, y in zip(centers, fracs))
        out.append(f'<polyline points="{top}" fill="none" stroke="{color}" stroke-width="2"{da}/>')
        ly = mt + 6 + idx * 20
        out.append(f'<line x1="{ml+pw+16}" y1="{ly}" x2="{ml+pw+44}" y2="{ly}" stroke="{color}" stroke-width="3"{da}/>')
        out.append(f'<text x="{ml+pw+50}" y="{ly+4}" font-size="11.5" fill="#222">{_xml_escape(label)}</text>')

    out.append('</svg>')
    with open(path, "w") as f:
        f.write("\n".join(out))


def write_hist_png_if_possible(path, series, title, xlabel, xmin, xmax, bins=80):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception:
        return False
    fig, ax = plt.subplots(figsize=(10, 6), dpi=120)
    for label, color, dash, s in series:
        centers, fracs = _hist_density(s, xmin, xmax, bins)
        ax.fill_between(centers, fracs, color=color, alpha=0.16)
        ax.plot(centers, fracs, color=color, ls="--" if dash else "-", lw=1.8, label=label)
    ax.set_xlim(xmin, xmax)
    ax.set_ylim(bottom=0)
    ax.set_title(title)
    ax.set_xlabel(xlabel)
    ax.set_ylabel("fraction of samples per bin")
    ax.grid(True, alpha=0.3)
    ax.legend(loc="upper right", fontsize=8)
    fig.tight_layout()
    fig.savefig(path)
    plt.close(fig)
    return True


# ---------------------------------------------------------------------------
# Mode: bandwidth saturation sweep
# ---------------------------------------------------------------------------
def run_bw_mode(args, run_dir, scen_list, stamp):
    pairs_ladder = list(range(args.min_pairs, args.max_pairs + 1, args.step))
    if not pairs_ladder:
        print("[sat] empty pairs ladder", file=sys.stderr)
        return 2

    npts = len(pairs_ladder)
    per_pt = args.reps * len(scen_list) * 2 * (args.duration_ms / 1000.0 + args.warmup_ms / 1000.0 + 0.05)
    eta_min = (npts * per_pt + 5) / 60.0
    print(f"[sat] BANDWIDTH pairs ladder: {pairs_ladder[0]}..{pairs_ladder[-1]} step {args.step} ({npts} points)")
    print(f"[sat] scenarios: {scen_list}  lines_per_pair={args.lines_per_pair} "
          f"reps={args.reps} duration_ms={args.duration_ms}")
    print(f"[sat] cpu-a={args.cpu_a} (S0) cpu-b={args.cpu_b} (S1)  -> pairs use physical cores")
    print(f"[sat] rough ETA: ~{eta_min:.1f} min (excludes alloc/CLST overhead)\n")

    primary = scen_list[0]
    master = []
    sat_hit_at = None
    first_point = True

    for pairs in pairs_ladder:
        do_clst = (args.clst == "all") or (args.clst == "first" and first_point)
        rows = run_point(args, run_dir, pairs, do_clst)
        first_point = False
        for scen in scen_list:
            red = reduce_point(rows, scen)
            if red:
                master.append(red)

        # progress line + early-stop check on the primary scenario
        prim_series = sorted(
            [(r["pairs"], r["median_coh_bandwidth_GiBs"]) for r in master if r["scenario"] == primary],
            key=lambda t: t[0])
        if prim_series:
            cur = prim_series[-1]
            print(f"[sat]   {primary}: pairs={cur[0]} -> {cur[1]:.3f} GiB/s "
                  f"(net_handoffs/s={[r for r in master if r['scenario']==primary and r['pairs']==cur[0]][0]['median_handoff_rate']:.3e})")
        if args.early_stop and not args.dry_run:
            sp, _, note = find_plateau(prim_series, args.plateau_pct, args.plateau_runs)
            if "saturated" in note and sat_hit_at is None:
                sat_hit_at = len([p for p in pairs_ladder if p <= pairs])
            if sat_hit_at is not None:
                done = len([p for p in pairs_ladder if p <= pairs])
                if done - sat_hit_at >= args.overshoot:
                    print(f"[sat] early stop: {primary} saturated, +{args.overshoot} overshoot points done")
                    break

    # ---- master CSV ----
    cols = ["scenario", "pairs", "lines_per_pair", "total_lines", "working_set_bytes",
            "reps", "median_net_snoop_resp_lnd", "median_handoff_rate",
            "median_coh_bandwidth_GiBs", "median_store_attempts_total",
            "median_net_snoops_sent", "home_socket", "top_cha",
            "clst_h2d", "clst_positive_control"]
    master_csv = run_dir / "master.csv"
    if master:
        with open(master_csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
            w.writeheader()
            for r in master:
                w.writerow(r)
        print(f"\n[sat] master CSV: {master_csv}")

    # ---- saturation analysis + plot data ----
    series = {}
    sat = {}
    summary_lines = []
    summary_lines.append(f"OQ4 HDM ping-pong BANDWIDTH saturation sweep — {stamp}")
    summary_lines.append(f"pairs {pairs_ladder[0]}..{pairs_ladder[-1]} (step {args.step}), "
                         f"lines_per_pair={args.lines_per_pair}, reps={args.reps}, "
                         f"duration_ms={args.duration_ms}, cpu-a={args.cpu_a}, cpu-b={args.cpu_b}")
    summary_lines.append("=" * 78)
    for scen in scen_list:
        pts = sorted([(r["pairs"], r["median_coh_bandwidth_GiBs"])
                      for r in master if r["scenario"] == scen], key=lambda t: t[0])
        series[scen] = pts
        sp, sm, note = find_plateau(pts, args.plateau_pct, args.plateau_runs)
        sat[scen] = (sp, sm)
        # offered-load sanity: is store-attempts/s still rising near the plateau?
        ol = sorted([(r["pairs"], r["median_store_attempts_total"])
                     for r in master if r["scenario"] == scen], key=lambda t: t[0])
        ol_note = ""
        if len(ol) >= 2 and ol[-1][1] <= ol[-2][1]:
            ol_note = "  [offered load flat at tail — may be CPU/scheduler-bound, not coherence]"
        curve = "  ".join(f"{p}:{m:.2f}" for p, m in pts) or "(no data)"
        sat_str = (f"pairs={sp}  ~{sm:.3f} GiB/s" if sm is not None else "n/a (no data)")
        summary_lines.append(f"\n[{scen}]")
        summary_lines.append(f"  GiB/s by pairs: {curve}")
        summary_lines.append(f"  -> saturated @ {sat_str}   [{note}]{ol_note}")
        if scen == primary:
            cl = [(r["clst_h2d"], r["clst_positive_control"]) for r in master if r["scenario"] == scen]
            if cl:
                h2d, ctrl = cl[0]
                gate = "PASS" if ctrl and ctrl > 0 else "FAIL/absent"
                summary_lines.append(f"  CLST device-visibility: h2d={h2d:.0f} beats, "
                                     f"positive_control={ctrl:.0f} [{gate}] "
                                     f"(zero h2d is only meaningful when control PASSes)")

    summary_txt = "\n".join(summary_lines)
    with open(run_dir / "saturation_summary.txt", "w") as f:
        f.write(summary_txt + "\n")
    print("\n" + "=" * 78)
    print(summary_txt)
    print("=" * 78)

    # ---- plot ----
    title = (f"CXL HDM cross-socket ping-pong: net-handoff bandwidth vs thread pairs "
             f"(lpp={args.lines_per_pair})")
    xlabel = "thread pairs (one worker per socket)"
    ylabel = "coherence bandwidth  net(SNOOP_RESP.LND)*64/s  [GiB/s]"
    svg_path = run_dir / "pair_bandwidth.svg"
    # display-only: remap socket tokens in the legend keys (data dicts stay s0/s1)
    disp_series = {disp_label(k): v for k, v in series.items()}
    disp_sat = {disp_label(k): v for k, v in sat.items()}
    write_svg(svg_path, disp_series, disp_sat, title, xlabel, ylabel)
    print(f"\n[sat] plot (SVG): {svg_path}")
    png_path = run_dir / "pair_bandwidth.png"
    if write_png_if_possible(png_path, disp_series, disp_sat, title, xlabel, ylabel):
        print(f"[sat] plot (PNG): {png_path}")
    else:
        print("[sat] (matplotlib not installed — SVG only; `pip install matplotlib` for PNG)")
    return 0


# ---------------------------------------------------------------------------
# Mode: latency distribution + histogram "hill"
# ---------------------------------------------------------------------------
# (scenario-relative) direction tags emitted by the C binary.
LAT_DIRS = [("toS0", "S1->S0 (acq by S0)", False),
            ("toS1", "S0->S1 (acq by S1)", True)]

# origin classes the randomized binary places pages on (its sample-file prefix).
ORIGINS = ["hdm", "dram_s0", "dram_s1"]

# per-handoff CHA-counter columns emitted by the C binary (lat_summary.csv).
PH_COLS = ["snoop_resp_lnd_ph", "snoops_sent_all_ph", "dir_update_ph", "dir_lookup_snp_ph",
           "hitme_lookup_ph", "hitme_hit_ph", "osb_bcst_ph", "dir_lookup_nosnp_ph"]


def _f(x, d=0.0):
    try:
        return float(x)
    except (TypeError, ValueError):
        return d


def _i(x, d=-1):
    try:
        return int(x)
    except (TypeError, ValueError):
        return d


def _lat_rows(summ_csv):
    """Per-(test,direction) rows from the binary, minus the TOKEN_ONLY baseline."""
    if not summ_csv.exists():
        return []
    out = []
    with open(summ_csv, newline="") as f:
        for r in csv.DictReader(f):
            if r.get("notes") == "baseline" or r.get("origin") in ("n/a", "", None):
                continue
            out.append(r)
    return out


def lat_origin_summary(rows):
    """origin -> {n_tests, median/p95/p99 ns, mean per-handoff counters}. A test's
    two direction rows carry the same counters, so a row-mean equals a test-mean."""
    d = {}
    for r in rows:
        d.setdefault(r["origin"], []).append(r)
    out = {}
    for o, rs in d.items():
        rec = {"origin": o,
               "n_tests": len({r.get("test_idx") for r in rs}),
               "n_rows": len(rs),
               "median_ns": round(statistics.median([_f(r["median_ns"]) for r in rs]), 1),
               "p95_ns": round(statistics.median([_f(r["p95_ns"]) for r in rs]), 1),
               "p99_ns": round(statistics.median([_f(r["p99_ns"]) for r in rs]), 1)}
        for c in PH_COLS:
            rec[c] = round(statistics.fmean([_f(r[c]) for r in rs]), 4)
        out[o] = rec
    return out


def lat_by_cha(rows):
    """origin -> home_cha -> [median_ns] (one entry per test/direction row)."""
    d = {}
    for r in rows:
        d.setdefault(r["origin"], {}).setdefault(_i(r.get("home_cha")), []).append(_f(r["median_ns"]))
    return d


def lat_random_analysis(rows, origins):
    """The 'where does the extra HDM time go' tables: per-origin latency + mean
    per-handoff counters, then latency grouped by observed home CHA."""
    summ = lat_origin_summary(rows)
    bc = lat_by_cha(rows)
    out = ["OQ4 randomized latency — per-origin latency + per-handoff CHA counters",
           "=" * 96,
           "\nPer-origin median latency + mean per-handoff CHA counters "
           "(counts per cross-socket handoff):",
           f"{'origin':<10}{'tests':>6}{'med_ns':>8}{'p95':>7}{'p99':>7}{'resp':>7}{'sent':>7}"
           f"{'dirUpd':>8}{'dirSnp':>8}{'hitL':>7}{'hitH':>7}{'osb':>7}{'dirNoSnp':>9}"]
    for o in origins:
        c = summ.get(o)
        if not c:
            continue
        out.append(f"{o:<10}{c['n_tests']:>6}{c['median_ns']:>8.0f}{c['p95_ns']:>7.0f}{c['p99_ns']:>7.0f}"
                   f"{c['snoop_resp_lnd_ph']:>7.2f}{c['snoops_sent_all_ph']:>7.2f}"
                   f"{c['dir_update_ph']:>8.2f}{c['dir_lookup_snp_ph']:>8.2f}"
                   f"{c['hitme_lookup_ph']:>7.2f}{c['hitme_hit_ph']:>7.2f}"
                   f"{c['osb_bcst_ph']:>7.2f}{c['dir_lookup_nosnp_ph']:>9.2f}")
    out.append("\nMedian latency by observed home CHA  (CHA:median_ns(n)):")
    for o in origins:
        chad = bc.get(o)
        if not chad:
            continue
        cells = "  ".join(f"CHA{cha}:{statistics.median(v):.0f}({len(v)})"
                          for cha, v in sorted(chad.items()) if cha >= 0)
        out.append(f"  [{o}] {cells or '(no cross-socket home CHA observed)'}")
    return "\n".join(out)


def run_lat_mode(args, run_dir, scen_list, stamp):
    print(f"[sat] RANDOMIZED LATENCY: tests={args.tests} iters(lines/test)={args.iters} "
          f"handoffs/line={args.handoffs_per_line} cores/socket={args.cores_per_socket}")
    print(f"[sat] rand-nodes={args.rand_nodes} seed={args.seed} cpu-a={args.cpu_a} cpu-b={args.cpu_b}  "
          f"(total episodes = {args.tests * args.iters})\n")

    summ_csv = run_dir / "lat_summary.csv"
    cmd = [
        "sudo", os.path.join(args.bin_dir, "hdm_pingpong_perf"),
        "--mode", "lat",
        "--tests", str(args.tests),
        "--iters", str(args.iters),
        "--handoffs-per-line", str(args.handoffs_per_line),
        "--cores-per-socket", str(args.cores_per_socket),
        "--rand-nodes", args.rand_nodes,
        "--seed", str(args.seed),
        "--cpu-a", str(args.cpu_a),
        "--cpu-b", str(args.cpu_b),
        "--bdf", args.bdf,
        "--log-dir", str(run_dir),
        "--csv", str(summ_csv),
        "--samples-dir", str(run_dir),
    ]
    if not args.lat_primary_only:
        cmd.append("--full")
    if args.clst == "none":
        cmd.append("--no-clst")
    print(f"[sat] {' '.join(shlex.quote(c) for c in cmd)}")
    if not args.dry_run:
        try:
            subprocess.run(cmd, check=True)
        except subprocess.CalledProcessError as e:
            print(f"[sat] WARN: latency run failed (rc={e.returncode})")

    # ---- per-origin aggregation ----
    rows = _lat_rows(summ_csv)
    origins = [o for o in ORIGINS if any(r["origin"] == o for r in rows)]
    if rows:
        summ_by_o = lat_origin_summary(rows)
        mcols = ["origin", "n_tests", "n_rows", "median_ns", "p95_ns", "p99_ns"] + PH_COLS
        with open(run_dir / "master.csv", "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=mcols, extrasaction="ignore")
            w.writeheader()
            for o in origins:
                if o in summ_by_o:
                    w.writerow(summ_by_o[o])
        analysis = lat_random_analysis(rows, origins)
        with open(run_dir / "latency_sweep_analysis.txt", "w") as f:
            f.write(analysis + "\n")
        print("\n" + "=" * 96)
        print(analysis)
        print("=" * 96)
        # by-home-CHA scatter (one point per origin,CHA = median over its tests)
        cha_series = {}
        bc = lat_by_cha(rows)
        for o in origins:
            pts = sorted((cha, statistics.median(v)) for cha, v in bc.get(o, {}).items() if cha >= 0)
            if pts:
                cha_series[o] = pts
        if cha_series:
            cha_svg = run_dir / "latency_by_cha.svg"
            write_svg(cha_svg, {disp_label(k): v for k, v in cha_series.items()}, {},
                      "CXL HDM randomized ping-pong: median latency by home CHA",
                      "observed home CHA index", "median store+mfence latency [ns]")
            print(f"[sat] by-CHA plot (SVG): {cha_svg}")
    else:
        print("[sat] no per-test latency rows (dry-run or run failed) — no analysis")

    # ---- per-origin distribution from the sample files ----
    hist_series, stats_rows, caps, mins = [], [], [], []
    samples = {}
    for oi, origin in enumerate(origins):
        color = PALETTE[oi % len(PALETTE)]
        for dtag, dname, dash in LAT_DIRS:
            s = read_samples(run_dir / f"lat_samples_{origin}_{dtag}.txt")
            if not s:
                continue
            s.sort()
            st = dist_stats(s)
            stats_rows.append({"origin": origin, "direction": dtag, **st})
            caps.append(pctl(s, 0.995))
            mins.append(s[0])
            samples[(origin, dtag, dname, dash, color)] = (s, st)

    if not samples:
        print("[sat] no latency samples found (dry-run or run failed) — no histogram/plot")
        return 0

    # x-window = [min .. p99.5]; the thin tail beyond p99.5 folds into the last bin.
    xmin = min(mins) if mins else 0.0
    xmax = max(caps) if caps else 1.0
    for (origin, dtag, dname, dash, color), (s, st) in samples.items():
        label = f"{disp_label(origin)} {disp_label(dtag)}  p50={st['p50']:.0f} p99={st['p99']:.0f} ns"
        hist_series.append((label, color, dash, s))

    # ---- stats CSV ----
    stat_cols = ["origin", "direction", "n", "min", "p1", "p25", "p50", "p75",
                 "p90", "p95", "p99", "max", "mean", "std"]
    with open(run_dir / "latency_stats.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=stat_cols, extrasaction="ignore")
        w.writeheader()
        for r in stats_rows:
            w.writerow(r)

    # ---- distribution summary (table + ascii histograms) ----
    lines = [f"OQ4 randomized HDM ping-pong LATENCY distribution — {stamp}",
             f"tests={args.tests}, iters(lines/test)={args.iters}, "
             f"handoffs/line={args.handoffs_per_line}; per-episode median latency, ns.",
             "direction toS0 = transfer S1->S0 (acquired by S0); toS1 = S0->S1.",
             "=" * 92,
             f"{'origin':<10}{'dir':<6}{'n':>8}{'min':>7}{'p50':>7}{'p90':>7}"
             f"{'p95':>7}{'p99':>7}{'max':>8}{'mean':>8}{'std':>7}"]
    for r in stats_rows:
        lines.append(f"{r['origin']:<10}{r['direction']:<6}{r['n']:>8}{r['min']:>7}"
                     f"{r['p50']:>7}{r['p90']:>7}{r['p95']:>7}{r['p99']:>7}{r['max']:>8}"
                     f"{r['mean']:>8.0f}{r['std']:>7.0f}")
    lines.append("")
    for r in stats_rows:
        key = next(k for k in samples if k[0] == r["origin"] and k[1] == r["direction"])
        s = samples[key][0]
        lines.append(f"[{r['origin']} {r['direction']}] histogram (n={len(s)}):")
        lines.append(ascii_hist(s))
        lines.append("")
    summary_txt = "\n".join(lines)
    with open(run_dir / "latency_distribution.txt", "w") as f:
        f.write(summary_txt + "\n")
    print("\n" + "=" * 92)
    print(summary_txt)
    print("=" * 92)

    # ---- histogram ("hill") plot ----
    title = (f"CXL HDM randomized ping-pong: per-episode latency distribution "
             f"(episodes={args.tests * args.iters})")
    xlabel = "ownership-transfer latency  store+mfence  [ns]   (x: min .. p99.5)"
    svg_path = run_dir / "latency_histogram.svg"
    write_hist_svg(svg_path, hist_series, title, xlabel, xmin, xmax, bins=args.hist_bins)
    print(f"\n[sat] histogram plot (SVG): {svg_path}")
    png_path = run_dir / "latency_histogram.png"
    if write_hist_png_if_possible(png_path, hist_series, title, xlabel, xmin, xmax, bins=args.hist_bins):
        print(f"[sat] histogram plot (PNG): {png_path}")
    else:
        print("[sat] (matplotlib not installed — SVG only; `pip install matplotlib` for PNG)")
    return 0


# ---------------------------------------------------------------------------
def main():
    args = parse_args()
    if os.geteuid() != 0 and not args.dry_run:
        print("[sat] WARN: not root — the binary needs sudo for MMIO/MSR.", file=sys.stderr)

    scen_list = [s for s in args.scenarios.split(",") if s.strip()]
    if not scen_list:
        print("[sat] no scenarios", file=sys.stderr)
        return 2

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    tag = "saturation" if args.mode == "bw" else "latency"
    run_dir = pathlib.Path(args.out_dir) / f"pingpong_{tag}_{stamp}"
    run_dir.mkdir(parents=True, exist_ok=True)

    log_fp = open(run_dir / "sweep.log", "w")
    sys.stdout = _Tee(sys.__stdout__, log_fp)
    print(f"[sat] argv: {' '.join(shlex.quote(a) for a in sys.argv)}")
    print(f"[sat] mode={args.mode}  run dir: {run_dir}\n")

    rc = run_bw_mode(args, run_dir, scen_list, stamp) if args.mode == "bw" \
        else run_lat_mode(args, run_dir, scen_list, stamp)

    log_fp.flush()
    chown_to_sudo_user(str(run_dir))
    print(f"\n[sat] all outputs in: {run_dir}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
