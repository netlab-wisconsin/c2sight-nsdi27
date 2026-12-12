#!/usr/bin/env python3
"""Plot the dcoh_dir_probe --sf-pmon sweep: victim latency vs N with the two candidate
PMON mechanisms (SF_EVICTION = the SF hypothesis, LLC_VICTIMS = the LLC-QoS hypothesis).
Two panels: socket-0 (remote, victim evicts) and socket-1 (local, victim survives).
If SF_EVICTION tracked the eviction it would spike with the latency knee; it does not."""
import re, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

def parse(path):
    rows = []
    for ln in open(path):
        if not ln.startswith("PT "):
            continue
        d = dict(re.findall(r"(\w+)=([-\d.]+)", ln))
        rows.append(d)
    return rows

def panel(ax, rows, sock, title):
    N   = [int(r["N"]) or 512 for r in rows]           # 0 -> 512 so log axis works
    lat = [float(r["mean"]) for r in rows]
    sfe = [int(r[f"sf_evict_s{sock}"]) + 1 for r in rows]   # +1 for log
    llc = [int(r[f"llc_vic_s{sock}"]) + 1 for r in rows]
    ax.set_xscale("log", base=2)
    l1, = ax.plot(N, lat, "o-", color="crimson", lw=2.2, label="victim mean latency (ns)")
    ax.set_ylabel("victim re-read latency (ns)", color="crimson")
    ax.tick_params(axis="y", labelcolor="crimson")
    ax.set_xlabel("N = distinct HDM lines the writer touches per iteration")
    ax.set_title(title)
    ax.grid(True, which="both", ls=":", alpha=0.4)
    ax2 = ax.twinx()
    ax2.set_yscale("log")
    l2, = ax2.plot(N, llc, "s--", color="steelblue", label="LLC_VICTIMS (per window)")
    l3, = ax2.plot(N, sfe, "^--", color="darkorange", label="SF_EVICTION (per window)")
    ax2.set_ylabel("CHA counter delta (log, +1)", color="black")
    ax.legend(handles=[l1, l2, l3], loc="upper left", fontsize=8)

def main():
    d = sys.argv[1].rstrip("/")
    out = sys.argv[2] if len(sys.argv) > 2 else d + "/dcoh_sf.png"
    fig, (a0, a1) = plt.subplots(1, 2, figsize=(15, 6))
    panel(a0, parse(d + "/s0.txt"), 0,
          "RS REMOTE (victim evicts ~18 MiB)\nSF_EVICTION flat at noise while latency knees -> NOT the SF")
    panel(a1, parse(d + "/s1.txt"), 1,
          "LS LOCAL (victim survives to LLC)\nSF_EVICTION even higher here, yet no eviction")
    fig.suptitle("HDM cache cap: is it the CHA snoop filter (SF_EVICTION) or the LLC (LLC_VICTIMS)?",
                 fontsize=13, fontweight="bold")
    fig.tight_layout(rect=[0, 0, 1, 0.96])
    fig.savefig(out, dpi=110)
    print("wrote", out)

if __name__ == "__main__":
    main()
