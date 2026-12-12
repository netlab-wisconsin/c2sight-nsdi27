#!/usr/bin/env python3
"""plot_dcoh_4corner — line chart of victim re-read mean latency vs fill N for the
dcoh_dir_probe 4-corner sweep (victim S0/S1 x writer S0/S1, all HDM).

Parses the machine-readable 'PT label=.. N=.. mean=.. med=.. p90=.. slow=..' lines
that dcoh_dir_probe emits. Usage: plot_dcoh_4corner.py <run.txt> <out.png>
"""
import re, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

def parse(path):
    series = {}
    pat = re.compile(r"PT label=(\S+) N=(\d+) mean=(\d+) med=(\d+) p90=(\d+) slow=([\d.]+)")
    for ln in open(path):
        m = pat.search(ln)
        if not m:
            continue
        lab, N, mean = m.group(1), int(m.group(2)), int(m.group(3))
        series.setdefault(lab, []).append((N, mean))
    for lab in series:
        series[lab].sort()
    return series

# nice labels + styles: same-socket solid, cross-socket dashed; device is on socket 1
STYLE = {
    "vS0_wS0": ("victim RS · writer RS  (same-sock, remote-to-dev)", "o-",  "#d62728"),
    "vS1_wS1": ("victim LS · writer LS  (same-sock, local-to-dev)",  "s-",  "#1f77b4"),
    "vS0_wS1": ("victim RS · writer LS  (cross-socket)",             "^--", "#ff7f0e"),
    "vS1_wS0": ("victim LS · writer RS  (cross-socket)",             "v--", "#2ca02c"),
}

def main(argv):
    if len(argv) != 3:
        print(__doc__); return 1
    series = parse(argv[1])
    fig, ax = plt.subplots(figsize=(9, 5.5))
    for lab in ["vS0_wS0", "vS1_wS1", "vS0_wS1", "vS1_wS0"]:
        if lab not in series:
            continue
        pts = [(N, m) for (N, m) in series[lab] if N > 0]   # drop N=0 for log-x
        xs = [N for N, _ in pts]; ys = [m for _, m in pts]
        name, fmt, col = STYLE[lab]
        ax.plot(xs, ys, fmt, color=col, label=name, linewidth=1.8, markersize=5)
    ax.set_xscale("log", base=2)
    ax.set_xlabel("N  =  distinct HDM lines the writer touches per iteration  (log2)")
    ax.set_ylabel("victim re-read mean latency (ns)")
    ax.set_title("Device HDM directory probe — victim eviction vs writer fill (4 corners, all HDM)\n"
                 "only same-socket-on-REMOTE-socket (vRS_wRS) evicts to the device (~850 ns); others stay cached")
    ax.axhline(500, color="grey", ls=":", lw=1)
    ax.text(ax.get_xlim()[0], 510, "  ~HDM device-fetch level", color="grey", fontsize=8, va="bottom")
    ax.grid(True, which="both", alpha=0.3)
    ax.legend(loc="upper left", fontsize=9)
    fig.tight_layout()
    fig.savefig(argv[2], dpi=130)
    print("wrote", argv[2])
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))
