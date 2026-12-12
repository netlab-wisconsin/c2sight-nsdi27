#!/usr/bin/env python3
"""Three-panel figure for one osb_upi_bwlat run.

  (a) p_osb against the DRIVEN direction's RETURNED-DATA TxL_FLITS.ALL_DATA
      event rate.
      Both regimes, because the HitMe arm's baseline is about 2 per op --
      its construction adds an S1-local request of its own -- so backoff is
      a fall relative to each regime's OWN parked value.
  (b) the witnesses that say the snoop is still there: p_snoop and, per
      regime, p_dir / p_hitme. If p_snoop leaves 1, the transaction changed
      and "backoff" is the wrong word for whatever happened.
  (c) delta_gdir, delta_hitme and their difference exposed_gdir_ns. The first
      two rise under EVERY hypothesis (the link queues the snoop and the data
      response); only the difference can separate the directory becoming
      visible from the link getting slower.

The x axis is the ACHIEVED counter rate, never the rung's target fraction,
and it is a RAW EVENT RATE: TxL_FLITS.ALL_DATA opens all three flit slots, so
one data flit contributes 0 to 3 counts. It is not flits/s and not bytes/s.

WHICH SOCKET THAT COUNTER IS READ ON, because the pressure is a peer-memory
COLD READ and `fwd`/`rev` name the REQUEST direction while the data comes
back the other way:

    fwd   S1 readers cold-read S0 memory;  x = S0 Tx returned data
    rev   S0 readers cold-read S1 memory;  x = S1 Tx returned data

The request/header witness is the NON_DATA rate at the READER's socket and is
a column in result.csv, not a panel here.

AND ONE THING THIS FIGURE CANNOT SHOW. Panel (c)'s exposed_gdir_ns is not by
itself a directory result any more. A peer-memory read loads the TARGET
socket's memory controller, and `rev` therefore loads S1 -- where the
directory lives. The HitMe arm never reads the directory, so a busy S1 iMC
lifts exposed_gdir with no OSB involved. Read panel (a) FIRST: if p_osb is
flat, panel (c) is queueing (H5'), not backoff.

Style: doc/writing/plots/PLOT_STYLE.md governs the PAPER figures; this is a
run-time diagnostic and only borrows the rules that keep it readable (axes
anchored at 0, grid on every tick, SI-prefixed ticks).
"""

import argparse
import csv
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

DIR_COLOR = {"off": "#6b7280", "fwd": "#1f6feb", "rev": "#d1651a",
             "bidir": "#2f8f5b"}
REG_MARK = {"gdir": "o", "hitme": "s"}


def load_summary(run):
    p = os.path.join(run, "analysis", "summary.csv")
    if not os.path.exists(p):
        sys.exit(f"{p} not found -- run reduce_osb_upi_bwlat.py first")
    with open(p, newline="") as fh:
        rows = list(csv.DictReader(fh))
    out = []
    for r in rows:
        d = {}
        for k, v in r.items():
            if k in ("pressure_dir", "rate_level"):
                d[k] = v
            else:
                d[k] = float(v) if v not in ("", None) else None
        out.append(d)
    return out


def series(rows, d):
    s = [r for r in rows if r["pressure_dir"] == d and r["x_driven"] is not None]
    return sorted(s, key=lambda r: r["x_driven"])


def frame(ax, xlabel, ylabel):
    ax.set_xlabel(xlabel)
    ax.set_ylabel(ylabel)
    ax.grid(True, which="both", lw=0.4, alpha=0.4)
    for sp in ("top", "right"):
        ax.spines[sp].set_visible(False)
    ax.set_xlim(left=0)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", required=True)
    ap.add_argument("--out", default=None, help="output png (default: in the run)")
    a = ap.parse_args(argv)

    rows = load_summary(a.run)
    if not rows:
        sys.exit("no admitted rows to plot")
    dirs = sorted({r["pressure_dir"] for r in rows})

    fig, axes = plt.subplots(1, 3, figsize=(13.5, 4.2))
    ax0, ax1, ax2 = axes

    for d in dirs:
        s = series(rows, d)
        if not s:
            continue
        x = [r["x_driven"] for r in s]
        c = DIR_COLOR.get(d, "#444444")
        for reg, key in (("gdir", "p_osb_gdir"), ("hitme", "p_osb_hitme")):
            y = [r[key] for r in s]
            if all(v is None for v in y):
                continue
            ax0.plot(x, y, marker=REG_MARK[reg], color=c,
                     ls="-" if reg == "gdir" else "--",
                     label=f"{d} / {reg}")
        ax1.plot(x, [r["p_snoop_gdir"] for r in s], marker="o", color=c,
                 label=f"{d} p_snoop (gdir)")
        ax1.plot(x, [r["p_dir_gdir"] for r in s], marker="^", ls=":", color=c,
                 label=f"{d} p_dir (gdir)")
        ax2.plot(x, [r["delta_gdir_ns"] for r in s], marker="o", color=c,
                 label=f"{d} delta gdir")
        ax2.plot(x, [r["delta_hitme_ns"] for r in s], marker="s", ls="--",
                 color=c, label=f"{d} delta hitme")
        ax2.plot(x, [r["exposed_gdir_ns"] for r in s], marker="D", ls="-.",
                 color=c, lw=2.0, label=f"{d} exposed_gdir")

    XLAB = ("driven returned-data TxL_FLITS.ALL_DATA raw events/s\n"
            "(fwd: S1 cold-reads S0 memory, x = S0 Tx;  "
            "rev: S0 cold-reads S1 memory, x = S1 Tx)")
    frame(ax0, XLAB, "OSB.LOCAL_READ per probe op")
    ax0.set_title("(a) does the broadcast back off?  READ THIS PANEL FIRST")
    ax0.set_ylim(bottom=0)
    frame(ax1, XLAB, "per probe op")
    ax1.set_title("(b) is the snoop still there?")
    ax1.set_ylim(bottom=0)
    frame(ax2, XLAB, "ns")
    ax2.set_title("(c) loaded - solo, and the GDir excess\n"
                  "(only a directory result if (a) moved)")
    ax2.axhline(0.0, color="#999999", lw=0.8)

    for ax in axes:
        ax.legend(fontsize=7, frameon=False, loc="best")

    fig.suptitle("UPI directional pressure x OSB probability  -- "
                 f"{os.path.basename(os.path.normpath(a.run))}   "
                 "pressure = peer-memory COLD READ; x is a RAW event rate "
                 "(one data flit may add 0-3 counts)",
                 fontsize=9)
    fig.tight_layout(rect=(0, 0, 1, 0.94))
    out = a.out or os.path.join(a.run, "analysis", "osb_upi_bwlat.png")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    fig.savefig(out, dpi=140)
    print(f"wrote {out}")

    # THE MIXTURE DIAGNOSTIC. At an intermediate p_osb the latency
    # distribution is a mixture of the taken and the gated path, and a moving
    # median would report a population that never exists. The C side runs the
    # detector; this only surfaces what it found, and never claims a mode the
    # detector did not set.
    res = os.path.join(a.run, "result.csv")
    if os.path.exists(res):
        with open(res, newline="") as fh:
            bim = [r for r in csv.DictReader(fh) if r.get("bimodal") == "1"]
        if bim:
            print(f"BIMODAL cells ({len(bim)}); report the MODE, not the p50:")
            for r in bim[:20]:
                print(f"  {r['logical_cell_id']:<34} lo={r['mode_lo_ns']:>8} "
                      f"hi={r['mode_hi_ns']:>8} lo_frac={r['mode_lo_frac']}")
        else:
            print("no cell was flagged bimodal")
    return 0


if __name__ == "__main__":
    sys.exit(main())
