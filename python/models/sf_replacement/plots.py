#!/usr/bin/env python3
"""Analysis figures for the SF replacement-policy model.

File:        python/models/sf_replacement/plots.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
  Called by run_model.py; writes PNGs into the run directory under log/.
  These are ANALYSIS plots, not paper figures -- doc/writing/plots/PLOT_STYLE.md
  and paperstyle.py govern doc/writing/plots/ only, and their rules (fixed
  canvas, no bbox_inches="tight") would be wrong here.

  The one rule carried over from the repo's plotting habits: every figure
  states its own provenance and the thing the reader must not over-read.
Usage:
  imported by run_model.py; or
  python3 python/models/sf_replacement/plots.py <run_dir>   (redraw from JSON)
"""

from __future__ import annotations

import json
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

MEAS_C = "#111111"
DEV_C = "#E45756"
HOST_C = "#4C78A8"
MODEL_C = "#59A14F"
FAINT = ["#9C755F", "#B279A2", "#EDC948", "#76B7B2", "#FF9DA7", "#BAB0AC"]


def _foot(fig, run_dir, note):
    fig.text(0.005, 0.005,
             f"{os.path.basename(run_dir)} — {note}",
             fontsize=6.5, color="#555555", ha="left", va="bottom")


def draw(out, verdict, rungsA, ev_meas, drop_host, drop_dev, stageA, stageA2,
         stageB, stageC, stageD, cl_rungs, cl_meas, missA):
    x = [r.mb_per_cha for r in rungsA]
    made = []

    # -- fig 1: the SF_EVICTION ladder -------------------------------
    fig, ax = plt.subplots(figsize=(7.2, 4.4))
    ax.semilogy(x, ev_meas, "o-", color=MEAS_C, lw=2.2, ms=7,
                label="MEASURED SF_EVICTION (run A)", zorder=5)
    for i, (name, b) in enumerate(sorted(stageA.items(),
                                         key=lambda kv: kv[1]["rmse"])):
        ax.semilogy(x, b["sf_eviction"], "--", color=FAINT[i % len(FAINT)],
                    lw=1.3,
                    label=f"{name} (rho={b['rho']:g}, RMSE {b['rmse']:.2f})")
    bp = min(stageA2.items(), key=lambda kv: kv[1]["rmse"])
    ax.semilogy(x, bp[1]["sf_eviction"], ":", color=DEV_C, lw=2.4,
                label=f"{bp[0]}, rho PINNED to the measured miss ratio "
                      f"(RMSE {bp[1]['rmse']:.2f})")
    ax.set_xlabel("host pressure (MiB per CHA)")
    ax.set_ylabel("SF_EVICTION over the 5 s exposure (all 32 CHAs)")
    ax.set_title("Every policy fits the eviction ladder — but only with a\n"
                 "release probability the SF_E counter forbids", fontsize=10)
    ax.grid(True, which="both", alpha=0.25)
    ax.legend(fontsize=7, loc="upper left")
    _foot(fig, out, "dashed = each policy at its own best (rho, dispersion); "
                    "dotted = the physically legal rho. Not a capacity measurement.")
    p = os.path.join(out, "fig1_sf_eviction_ladder.png")
    fig.savefig(p, dpi=150, bbox_inches="tight")
    plt.close(fig)
    made.append(p)

    # -- fig 2: the drop curves --------------------------------------
    fig, ax = plt.subplots(figsize=(7.2, 4.4))
    ax.plot(x, [d * 100 for d in drop_dev], "o-", color=DEV_C, lw=2.2, ms=7,
            label="MEASURED device_s (0 of 4096 survive at 2.75+)")
    ax.plot(x, [d * 100 for d in drop_host], "s-", color=HOST_C, lw=2.2, ms=7,
            label="MEASURED host_e (776-1507 of 4096 survive)")
    for i, (name, b) in enumerate(sorted(stageB.items(),
                                         key=lambda kv: kv[1]["rmse_host"])):
        ax.plot(x, [d * 100 for d in b["drops"]], "--",
                color=FAINT[i % len(FAINT)], lw=1.3,
                label=f"model {name} (agent-blind)")
    ax.set_xlabel("host pressure (MiB per CHA)")
    ax.set_ylabel("one-shot victim drop after 5 s (%)")
    ax.set_ylim(-3, 105)
    ax.set_title("One agent-blind curve cannot be both arms", fontsize=10)
    ax.grid(True, alpha=0.25)
    ax.legend(fontsize=7, loc="upper left")
    _foot(fig, out, "drop is a LATENCY threshold, not a state query: a host "
                    "victim demoted to the LLC also scores as dropped.")
    p = os.path.join(out, "fig2_drop_curves.png")
    fig.savefig(p, dpi=150, bbox_inches="tight")
    plt.close(fig)
    made.append(p)

    # -- fig 3: the hazard ratio, and why a scalar cannot do it ------
    fig, ax = plt.subplots(figsize=(7.2, 4.4))
    for run, mark, col in (("A_contig", "o", DEV_C), ("B_frag", "s", HOST_C)):
        pts = [c for c in verdict["c_dev_measured"] if c["run"] == run]
        ax.semilogy([c["mb_per_cha"] for c in pts],
                    [c["c_dev"] for c in pts], mark + "-", color=col, lw=2.0,
                    ms=6, label=f"MEASURED c_dev, run {run}")
        for c in pts:
            if c["censored"]:
                ax.annotate("", xy=(c["mb_per_cha"], c["c_dev"] * 1.7),
                            xytext=(c["mb_per_cha"], c["c_dev"]),
                            arrowprops=dict(arrowstyle="->", color=col, lw=1.0))
    for i, s in enumerate(verdict["scalar_penalty_arms"]):
        if s["penalty"] in (0.0,):
            continue
        ax.semilogy(x, [max(v, 1e-3) for v in s["c_dev"]], "--",
                    color=FAINT[i % len(FAINT)], lw=1.2,
                    label=f"model, scalar penalty {s['penalty']:g}")
    if verdict.get("ed_td_arm"):
        ax.semilogy(x, [max(v, 1e-3) for v in verdict["ed_td_arm"]["c_dev"]],
                    "-", color=MODEL_C, lw=2.2,
                    label="model, ED/TD residence (ED=9, TD=15)")
    ax.axhline(1.0, color="#888888", lw=1.0, ls=":")
    ax.text(x[0], 1.06, "device and host equally exposed", fontsize=7,
            color="#666666")
    ax.set_xlabel("host pressure (MiB per CHA)")
    ax.set_ylabel("c_dev = H_device / H_host   (hazard ratio)")
    ax.set_title("The device term is a SHAPE, not a scalar: c_dev crosses 1",
                 fontsize=10)
    ax.grid(True, which="both", alpha=0.25)
    ax.legend(fontsize=7, loc="upper left")
    _foot(fig, out, "arrows = the device arm is censored at 0 survivors, so "
                    "those c_dev values are lower bounds.")
    p = os.path.join(out, "fig3_hazard_ratio.png")
    fig.savefig(p, dpi=150, bbox_inches="tight")
    plt.close(fig)
    made.append(p)

    # -- fig 4: the consistency contradiction ------------------------
    fig, ax = plt.subplots(figsize=(7.2, 4.0))
    names = [r["policy"] for r in verdict["policy_ranking"]]
    rhos = [r["rho"] for r in verdict["policy_ranking"]]
    ax.bar(range(len(names)), rhos, color=MODEL_C, alpha=0.85,
           label="rho required to fit SF_EVICTION")
    ax.plot(range(len(names)),
            [verdict["measured_miss_ratio_bound"]] * len(names), "r--", lw=2,
            label=f"measured upper bound on the directory miss ratio "
                  f"({verdict['measured_miss_ratio_bound']:.4f})")
    ax.set_yscale("log")
    ax.set_xticks(range(len(names)))
    ax.set_xticklabels(names, rotation=30, ha="right", fontsize=8)
    ax.set_ylabel("clean-victim release probability rho\n(= the directory miss "
                  "ratio in equilibrium)")
    ax.set_title("Why the single-level 24-way model is excluded:\n"
                 "the fit needs a miss ratio the same CSV row forbids",
                 fontsize=10)
    ax.grid(True, axis="y", which="both", alpha=0.25)
    ax.legend(fontsize=8)
    _foot(fig, out, "bound = 1 - LLC_LOOKUP.SF_E/accesses at 3.00 MiB/CHA, "
                    "where the 2 MiB L2 cannot hold the 3.1 MiB working set.")
    p = os.path.join(out, "fig4_rho_consistency.png")
    fig.savefig(p, dpi=150, bbox_inches="tight")
    plt.close(fig)
    made.append(p)

    # -- fig 5: the closed loop and the cross-run offset --------------
    fig, ax = plt.subplots(figsize=(7.2, 4.4))
    cx = [d["mb_per_cha"] for d in stageD]
    ax.semilogy(cx, [max(d["meas_h2d"], 1e-9) for d in stageD], "o-",
                color=MEAS_C, lw=2.2, ms=6, label="MEASURED h2d/op (closed loop)")
    ax.semilogy(cx, [max(d["model_h2d"], 1e-9) for d in stageD], "--",
                color=MODEL_C, lw=1.8, label="model h2d/op, same parameters")
    ax.set_xlabel("host pressure (MiB per CHA)")
    ax.set_ylabel("back-invalidations per device op")
    ax.set_ylim(1e-8, 3)
    offs = [d["offset"] for d in verdict["cross_run_alignment"]
            if d["offset"] is not None]
    off = sum(offs) / len(offs) if offs else float("nan")
    ax.set_title("Closed-loop arm; the two detectors' ladders are "
                 f"{off:+.2f} MiB/CHA apart\n"
                 "when aligned on SF_EVICTION alone (no model)", fontsize=10)
    ax.grid(True, which="both", alpha=0.25)
    ax.legend(fontsize=8, loc="upper left")
    _foot(fig, out, "the 82-128x 'recency ratio' compares these two ladders at "
                    "the same x LABEL, not at the same pressure.")
    p = os.path.join(out, "fig5_closed_loop.png")
    fig.savefig(p, dpi=150, bbox_inches="tight")
    plt.close(fig)
    made.append(p)

    for f in made:
        print(f)
    return made


if __name__ == "__main__":
    run = sys.argv[1]
    with open(os.path.join(run, "verdict.json")) as fh:
        json.load(fh)
    print("redraw needs run_model.py's in-memory state; "
          "re-run run_model.py --out-dir " + run)
