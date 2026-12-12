#!/usr/bin/env python3
"""The two cliffs, against the two CHA capacity counters.

Drop curves on the left axis, SF_EVICTION and LLC_VICTIMS on the right (log).

READ THE TWO HALVES DIFFERENTLY — this figure shows one attribution and refuses
another:

  LEFT (the TD cliff).  LLC_VICTIMS moves x13.5 while SF_EVICTION moves x1.5,
  and the LLC-resident victim dies. That is a clean attribution.

  RIGHT (the ED cliff).  Both counters climb together at every rung where the
  SF-tracked victims actually die. SF_EVICTION IS visibly flat across
  2.753 -> 3.004 (bootstrap ratio 1.002, CI [0.985, 1.046]) while LLC_VICTIMS
  grows 5.2x and nothing dies — but that is a null, not a positive. There is no
  rung in this run where LLC_VICTIMS is flat, SF_EVICTION rises, and ED victims
  die, and SF_EVICTION even moves the WRONG WAY (x0.84) from 3.317 to 3.380
  while ED death goes 89 % -> 100 %. "ED victims die of LLC pressure at a higher
  threshold than TD victims" fits this data equally well. See
  doc/opened_issues/sf_ed_td_discrimination.md §7.6 item 3.

Usage: plot_sf_ed_td_attribution.py <run_dir> <out.png>
"""
import collections
import csv
import json
import statistics as st
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt


def main():
    run, out = sys.argv[1], sys.argv[2]
    man = json.load(open(f"{run}/manifest.json"))
    pairs = int(man["pressure_pairs"])
    rows = [r for r in csv.DictReader(open(f"{run}/result.csv")) if r["valid"] == "1"]

    by = collections.defaultdict(list)
    for r in rows:
        by[(float(r["host_ws_bytes"]), r["variant"])].append(r)
    ws = sorted({k[0] for k in by if k[0] > 0})
    xs = [w / (1 << 20) * pairs / 32 for w in ws]

    def drop(w, v):
        rs = by.get((w, v), [])
        g = lambda r: (float(r["drop_resident"])
                       if r["victim_arm"] == "host" and r["drop_resident"]
                       else 1 - float(r["probe_hit_rate"]))
        return 100 * st.median([g(r) for r in rs]) if rs else float("nan")

    def ctr(w, col):
        vals = [float(r[col]) for v in {k[1] for k in by} for r in by.get((w, v), [])]
        return st.median(vals) if vals else float("nan")

    fig, ax = plt.subplots(figsize=(8.2, 4.8))
    ax2 = ax.twinx()

    # counters first, so the drop curves draw on top
    ax2.plot(xs, [ctr(w, "cha_exp_sf_evict") for w in ws], color="#6a3d9a",
             lw=2.4, ls="--", marker="", alpha=0.55, label="SF_EVICTION (right)")
    ax2.plot(xs, [ctr(w, "cha_exp_llc_victims") for w in ws], color="#ff7f00",
             lw=2.4, ls=":", marker="", alpha=0.75, label="LLC_VICTIMS (right)")
    ax2.set_yscale("log")
    ax2.set_ylabel("CHA counter over the 5 s exposure (log)")

    for v, col, mk, lab in (
        ("host_llc", "#e31a1c", "^", "host_llc — LLC-resident (TD)"),
        ("host_e",   "#1f78b4", "o", "host_e  — SF-tracked (ED)"),
        ("host_m",   "#a6cee3", "s", "host_m  — SF-tracked (ED)"),
        ("device_s", "#33a02c", "D", "device_s — CXL device"),
        ("device_e", "#b2df8a", "P", "device_e — CXL device"),
    ):
        ax.plot(xs, [drop(w, v) for w in ws], color=col, marker=mk, ms=5,
                lw=1.8, label=lab, zorder=5)

    ax.set_ylim(-4, 104)
    ax.set_xlabel("host pressure working set (MB per CHA)")
    ax.set_ylabel("victims that left the on-chip hierarchy (%)")
    ax.grid(alpha=0.3, lw=0.6)

    ax.axvspan(2.500, 2.753, color="#e31a1c", alpha=0.07, zorder=0)
    ax.axvspan(3.004, 3.254, color="#1f78b4", alpha=0.07, zorder=0)
    ax.text(2.625, 40, "TD transition\nLLC_VICTIMS x13.5\nSF_EVICTION x1.5\n(attributed to LLC)",
            fontsize=7.5, ha="center", color="#a01015")
    ax.text(3.128, 74, "ED transition\nSF_EVICTION x26.6\nLLC_VICTIMS x4.9\n(BOTH rise: not attributed)",
            fontsize=7.5, ha="center", color="#14547f")
    ax.annotate("SF_EVICTION flat here (x1.00) while\nLLC_VICTIMS grows 5.2x — and nothing dies.\nA null, not a cause.",
                xy=(3.004, 0.6), xytext=(2.60, 14), fontsize=7.5,
                color="#333333",
                arrowprops=dict(arrowstyle="->", lw=0.8, color="#333333"))

    h1, l1 = ax.get_legend_handles_labels()
    h2, l2 = ax2.get_legend_handles_labels()
    ax.legend(h1 + h2, l1 + l2, fontsize=7.2, loc="lower right",
              framealpha=0.94, ncol=1)
    ax.set_title("Two cliffs 0.7 MB/CHA apart — one attributed, one not",
                 fontsize=10.5)
    fig.tight_layout()
    fig.savefig(out, dpi=160)
    print(f"[written] {out}")


if __name__ == "__main__":
    main()
