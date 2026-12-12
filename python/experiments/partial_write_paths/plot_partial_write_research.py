#!/usr/bin/env python3
"""Research figures for the partial-write remeasurement (plan §8.2).

NOT paper figures. They go to <campaign>/plots/ and nowhere else, each as
PDF + PNG + the exact CSV it drew + a caption.md naming the source run, the
masks, hints, target/holder, ports, valid reps, frames and evidence limits.

    python3 plot_partial_write_research.py --campaign log/partial_write_paths/<stamp>_remeasure

Reads analysis/*.csv, which analyze_partial_write.py writes from the phase
attempts run_index.json selects. Never reads raw/ and never computes a number
the analysis did not.

  partial_write_saturation  offered -> achieved Mops/s per profile x hint,
                            ladder per partial mask, unpaced 2p/1p anchors
                            drawn as separate points (never at offered = 0)
  partial_write_latency     p50 / p95 / p99 per topology x hint x mask,
                            plain and fenced, three reps' spread
  partial_write_payload     useful GB/s, line-equivalent GB/s and Mops/s
                            against payload; full64 is a separate point, NOT
                            joined to the partial line (an opcode change)
  partial_write_controls    holder shard vs split, HB I 8 MiB repeat vs
                            128 MiB stream, active vs wall useful BW + duty
"""
import argparse
import csv
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

try:
    from . import plan as P
except ImportError:
    import plan as P

REPO = Path(__file__).resolve().parents[3]
MASK_COLOR = {"lo8": "#1f77b4", "lo32": "#2ca02c", "lo63": "#d62728",
              "full64": "#555555"}
HINT_STYLE = {"nc": dict(ls="-", marker="o"), "nc_push": dict(ls="--", marker="s")}
GEN_CAP = 800.0


def f(x):
    try:
        v = float(x)
        return v if v == v else None
    except (TypeError, ValueError):
        return None


def read(path):
    with open(path) as h:
        return list(csv.DictReader(h))


def save(fig, out, name, rows, caption):
    for ext in ("pdf", "png"):
        fig.savefig(out / f"{name}.{ext}", dpi=150 if ext == "png" else None)
    plt.close(fig)
    if rows:
        keys = []
        for r in rows:
            keys.extend(k for k in r if k not in keys)
        with open(out / f"{name}_data.csv", "w", newline="") as h:
            w = csv.DictWriter(h, fieldnames=keys)
            w.writeheader()
            w.writerows(rows)
    (out / f"{name}.caption.md").write_text(caption)
    print("wrote", out / f"{name}.pdf")


def err(lo, mid, hi):
    if None in (lo, mid, hi):
        return None
    return [[mid - lo], [hi - mid]]


# ------------------------------------------------------------ saturation
def fig_saturation(A, out, run):
    bw = [r for r in read(A / "bw_summary.csv") if r["phase"] == "bw"
          and r["rung_mops"] == "0"]
    lad = read(A / "ladder_summary.csv")
    sat = {(r["profile_id"], r["hint"], r["mask_id"]): r
           for r in read(A / "saturation_status.csv")}
    fig, axes = plt.subplots(4, 4, figsize=(16, 14))
    used = []
    x_unp1, x_unp2 = 900, 980
    for i, prof in enumerate(P.PROFILES):
        for j, hint in enumerate(P.HINTS):
            ax = axes.flat[2 * i + j]
            for m in P.PARTIAL_MASKS:
                pts = sorted((int(r["rung_mops"]), r) for r in lad
                             if r["profile_id"] == prof and r["hint"] == hint
                             and r["mask_id"] == m)
                xs = [x for x, r in pts if f(r["achieved_mops_median"]) is not None]
                ys = [f(r["achieved_mops_median"]) for x, r in pts
                      if f(r["achieved_mops_median"]) is not None]
                ax.plot(xs, ys, color=MASK_COLOR[m], marker="o", ms=4, lw=1.2,
                        label=f"{m} ladder (2p)")
                for x, r in pts:
                    e = err(f(r["achieved_mops_min"]), f(r["achieved_mops_median"]),
                            f(r["achieved_mops_max"]))
                    if e:
                        ax.errorbar([x], [f(r["achieved_mops_median"])], yerr=e,
                                    color=MASK_COLOR[m], capsize=2, lw=0.8)
                    used.append(dict(profile_id=prof, hint=hint, mask_id=m,
                                     kind="ladder", rung_mops=x,
                                     achieved_mops_median=r["achieved_mops_median"],
                                     achieved_mops_min=r["achieved_mops_min"],
                                     achieved_mops_max=r["achieved_mops_max"],
                                     valid_reps=r["valid_reps"],
                                     source_run=r["source_run"]))
            for m in P.MAIN_MASKS:
                for ports, x, filled in (("2", x_unp1, True), ("1", x_unp2, False)):
                    r = next((r for r in bw if r["profile_id"] == prof
                              and r["hint"] == hint and r["mask_id"] == m
                              and r["ports"] == ports), None)
                    if not r or f(r["achieved_mops_median"]) is None:
                        continue
                    y = f(r["achieved_mops_median"])
                    ax.errorbar([x + (P.MAIN_MASKS.index(m) - 1.5) * 10], [y],
                                yerr=err(f(r["achieved_mops_min"]), y,
                                         f(r["achieved_mops_max"])),
                                fmt="D" if filled else "d", color=MASK_COLOR[m],
                                mfc=MASK_COLOR[m] if filled else "white", ms=5,
                                capsize=2, lw=0.8)
                    used.append(dict(profile_id=prof, hint=hint, mask_id=m,
                                     kind="unpaced_%sp" % ports, rung_mops=0,
                                     achieved_mops_median=y,
                                     achieved_mops_min=r["achieved_mops_min"],
                                     achieved_mops_max=r["achieved_mops_max"],
                                     valid_reps=r["valid_reps"],
                                     source_run=r["source_run"]))
            ax.plot([0, 796], [0, 796], color="#999999", lw=0.8, ls=":",
                    label="offered = achieved")
            ax.axhline(GEN_CAP, color="#999999", lw=0.8, ls="-.",
                       label="2-port generator cap")
            ax.axvline(850, color="#cccccc", lw=0.6)
            stat = "; ".join("%s %s" % (m, sat.get((prof, hint, m), {}).get(
                "saturation_status", "?")) for m in P.MAIN_MASKS)
            ax.set_title(f"{prof} {hint}\n{stat}", fontsize=8)
            ax.set_xlim(0, 1010)
            ax.set_xticks([0, 200, 400, 600, 796, x_unp1, x_unp2])
            ax.set_xticklabels(["0", "200", "400", "600", "796", "unp\n2p", "unp\n1p"],
                               fontsize=7)
            ax.set_ylim(0, None)
            ax.grid(True, lw=0.3)
            if j == 0:
                ax.set_ylabel("Achieved (Mops/s)")
            if i >= 6:
                ax.set_xlabel("Offered, 2 ports (Mops/s)")
    axes.flat[0].legend(fontsize=7, loc="upper left")
    fig.suptitle("Partial-write saturation: offered -> achieved, device writes, "
                 "median of valid reps with min-max bars", fontsize=11)
    fig.tight_layout(rect=(0, 0, 1, 0.975))   # room for the suptitle
    save(fig, out, "partial_write_saturation", used, f"""# partial_write_saturation

Source run: `{run}` (analysis/ladder_summary.csv, bw_summary.csv,
saturation_status.csv). One panel per bandwidth profile x hint.

- Lines: the 2-port offered-load ladder (50, 100, 200, 400, 600, 796 Mops/s
  aggregate) for the three PARTIAL masks, median of the valid reps, min-max bars.
- Diamonds right of the grey divider: the UNPACED anchors, filled = 2 ports,
  hollow = 1 port, for all four masks (full64 = the same-image full-line
  control, grey). Unpaced is a separate category; it is not offered load 0.
- Dotted: offered = achieved. Dash-dot: the 2-port generator cap, 800 Mops/s.
- Panel titles carry the ds §5 verdict per mask (analyze_partial_write.py).

Frame: FPGA task-active time. Host-DRAM rows are named by the IP mapping
(WOWrInv / WrInv partial, WOWrInvF / ItoMWr full64); HDM rows by the interface
only. Holder profiles are repeated single-pass service rates over a rebuilt
start state; see partial_write_controls for duty. Mops/s is not wire
throughput.
""")


# --------------------------------------------------------------- latency
def fig_latency(A, out, run):
    lat = read(A / "latency_summary.csv")
    fig, axes = plt.subplots(7, 2, figsize=(11, 22), sharex=True)
    used = []
    for i, topo in enumerate(P.TOPOLOGIES):
        for j, hint in enumerate(P.HINTS):
            ax = axes[i][j]
            for k, mode in enumerate(P.TIMING_MODES):
                for mi, m in enumerate(P.MAIN_MASKS):
                    r = next((r for r in lat if r["topology_id"] == topo
                              and r["hint"] == hint and r["mask_id"] == m
                              and r["timing_mode"] == mode), None)
                    if not r or f(r["lat_p50_ns_median"]) is None:
                        continue
                    x = mi + (k - 0.5) * 0.3
                    c = MASK_COLOR[m]
                    y50 = f(r["lat_p50_ns_median"])
                    ax.errorbar([x], [y50], yerr=err(f(r["lat_p50_ns_min"]), y50,
                                                     f(r["lat_p50_ns_max"])),
                                fmt="o" if mode == "plain" else "s", color=c,
                                mfc=c if mode == "plain" else "white", ms=6,
                                capsize=2)
                    for q, mk in (("p95", "_"), ("p99", "^")):
                        v = f(r[f"lat_{q}_ns_median"])
                        if v is not None:
                            ax.plot([x], [v], mk, color=c, ms=6)
                    used.append(dict(topology_id=topo, hint=hint, mask_id=m,
                                     timing_mode=mode,
                                     **{k2: r[k2] for k2 in r if k2.startswith("lat_")},
                                     valid_reps=r["valid_reps"],
                                     timer_frame=r["timer_frame"],
                                     source_run=r["source_run"]))
            ax.set_title(f"{topo}  {hint}", fontsize=9)
            ax.grid(True, lw=0.3)
            ax.set_ylim(0, None)
            if j == 0:
                ax.set_ylabel("Latency (ns)")
    for ax in axes[-1]:
        ax.set_xticks(range(4))
        ax.set_xticklabels(["8 B", "32 B", "63 B", "64 B\n(full)"])
    fig.suptitle("Partial-write unloaded latency: circle = plain, square = "
                 "fenced (write + barrier task); p50 median with min-max over "
                 "reps, '_' p95, '^' p99", fontsize=10)
    fig.tight_layout(rect=(0, 0, 1, 0.975))   # room for the suptitle
    save(fig, out, "partial_write_latency", used, f"""# partial_write_latency

Source run: `{run}` (analysis/latency_summary.csv). Seven topologies (rows) x
two hints (columns); four masks on the x axis, 64 B being the same-image
full-line control.

- Filled circle: `plain` -- each write is its own traffic-generator task.
- Hollow square: `fenced` -- the write task plus a Write-Barrier task.
- Error bar: the p50 over the valid reps, median [min, max]; `_` = p95, `^` = p99
  (medians over reps). 10,240 single-op samples per rep.

TIMER FRAME: `task_cycles` -- the FPGA task envelope around AW->B, NOT a
calibrated AW->B (ds §5); analysis/timer_calibration.csv compares it with the
TGEN trace on the I-state DRAM topologies. The two old Path 3s stay separate:
`ls_rs_m` (far home, RS holder) and `rs_rs_m` (near home, RS holder). 64/latency
is not a bandwidth. Unloaded: one write outstanding.
""")


# --------------------------------------------------------------- payload
def fig_payload(A, out, run):
    bw = [r for r in read(A / "bw_summary.csv") if r["phase"] == "bw"
          and r["rung_mops"] == "0" and r["ports"] == "2"]
    fig, axes = plt.subplots(4, 4, figsize=(16, 13))
    used = []
    for i, prof in enumerate(P.PROFILES):
        a_gb, a_mo = axes.flat[2 * i], axes.flat[2 * i + 1]
        for hint in P.HINTS:
            st = HINT_STYLE[hint]
            rows = {r["mask_id"]: r for r in bw if r["profile_id"] == prof
                    and r["hint"] == hint}
            xs = [P.write_bytes(m) for m in P.PARTIAL_MASKS if m in rows]
            for key, ax, alpha, lab in (("useful_GBps", a_gb, 1.0, "useful"),
                                        ("line_equiv_GBps", a_gb, 0.35, "line-equiv"),
                                        ("achieved_mops", a_mo, 1.0, "Mops/s")):
                ys = [f(rows[m][key + "_median"]) for m in P.PARTIAL_MASKS if m in rows]
                ax.plot(xs, ys, color="k", alpha=alpha, ls=st["ls"],
                        marker=st["marker"], ms=5, label=f"{hint} {lab}")
                if "full64" in rows:
                    ax.plot([64], [f(rows["full64"][key + "_median"])], ls="none",
                            marker=st["marker"], color="#d62728", alpha=alpha,
                            ms=7, mfc="white")
            for m, r in rows.items():
                used.append(dict(profile_id=prof, hint=hint, mask_id=m,
                                 write_bytes=P.write_bytes(m),
                                 useful_GBps_median=r["useful_GBps_median"],
                                 line_equiv_GBps_median=r["line_equiv_GBps_median"],
                                 achieved_mops_median=r["achieved_mops_median"],
                                 valid_reps=r["valid_reps"],
                                 source_run=r["source_run"]))
        for ax, lab in ((a_gb, "GB/s (SI)"), (a_mo, "Mops/s")):
            ax.axvline(63.5, color="#cccccc", lw=0.8)
            ax.set_xticks([8, 32, 63, 64])
            ax.set_xticklabels(["8", "32", "63", "\n64"])
            ax.set_ylim(0, None)
            ax.grid(True, lw=0.3)
            ax.set_ylabel(lab)
            ax.set_title(f"{prof}", fontsize=9)
        a_gb.legend(fontsize=6)
    fig.suptitle("Payload: useful GB/s (solid), line-equivalent GB/s (faint) and "
                 "Mops/s; 2 ports unpaced; red hollow = full64 control, NOT joined",
                 fontsize=10)
    fig.tight_layout(rect=(0, 0, 1, 0.975))   # room for the suptitle
    save(fig, out, "partial_write_payload", used, f"""# partial_write_payload

Source run: `{run}` (analysis/bw_summary.csv, phase bw, 2 ports, unpaced).
Per profile: left panel GB/s, right panel Mops/s; nc solid / nc_push dashed.

- useful GB/s = completed x popcount(wstrb) / active s -- the bytes that changed.
- line-equivalent GB/s (faint) = completed x 64 / active s -- only for putting a
  partial row beside a full-line one. Neither is wire bandwidth.
- The 8/32/63 B points are the PARTIAL opcode; the red hollow point at 64 B is
  the full-line control (WOWrInvF / ItoMWr on DRAM), separated by the grey
  divider and NOT joined: lo63 -> full64 changes the opcode, and under nc_push
  also where the data lands. It is not "one more byte".
""")


# -------------------------------------------------------------- controls
def fig_controls(A, out, run):
    bw = read(A / "bw_summary.csv")

    def grp(phase, prof, hint, mask, ports="2", placement=None):
        return next((r for r in bw if r["phase"] == phase and r["profile_id"] == prof
                     and r["hint"] == hint and r["mask_id"] == mask
                     and r["ports"] == ports and r["rung_mops"] == "0"
                     and (placement is None or r["placement"] == placement)), None)

    fig, axes = plt.subplots(1, 3, figsize=(18, 5.5))
    used = []
    # (a) holder supply: shard 2 MiB vs split 16 MiB, lo8, 2p
    ax = axes[0]
    labels, xs = [], 0
    for prof in P.HOLDER_PROFILES:
        for hint in P.HINTS:
            a, b = grp("bw", prof, hint, "lo8"), grp("holder", prof, hint, "lo8")
            for k, (r, c, nm) in enumerate(((a, "#1f77b4", "shard 2 MiB"),
                                            (b, "#ff7f0e", "split 16 MiB"))):
                if r and f(r["achieved_mops_median"]) is not None:
                    ax.bar(xs + k * 0.4, f(r["achieved_mops_median"]), 0.38, color=c,
                           label=nm if xs == 0 else None)
                    ax.text(xs + k * 0.4, f(r["achieved_mops_median"]),
                            "duty %.2f" % (f(r["duty_median"]) or 0), ha="center",
                            va="bottom", fontsize=6, rotation=90)
                    used.append(dict(panel="holder", profile_id=prof, hint=hint,
                                     placement=r["placement"],
                                     window_bytes=r["window_bytes"],
                                     achieved_mops_median=r["achieved_mops_median"],
                                     duty_median=r["duty_median"],
                                     valid_reps=r["valid_reps"],
                                     source_run=r["source_run"]))
            labels.append(f"{prof}\n{hint}")
            xs += 1
    ax.set_xticks([i + 0.2 for i in range(len(labels))])
    ax.set_xticklabels(labels, fontsize=7)
    ax.set_ylim(0, ax.get_ylim()[1] * 1.25)     # room for the duty labels
    ax.set_ylabel("Achieved (Mops/s), lo8, 2 ports")
    ax.set_title("(a) holder supply: 16 holders, 2 MiB shard vs 16 x 1 MiB split")
    ax.legend(fontsize=7)
    # (b) HB I: 8 MiB repeated pass vs 128 MiB stream
    ax = axes[1]
    labels, xs = [], 0
    for hint in P.HINTS:
        for m in P.MAIN_MASKS:
            a = grp("bw", "hb_hdm_i", hint, m)
            b = grp("hb_stream", "hb_hdm_i", hint, m)
            for k, (r, c, nm) in enumerate(((a, "#1f77b4", "8 MiB, 50 x rebuild+pass"),
                                            (b, "#2ca02c", "128 MiB continuous"))):
                if r and f(r["useful_GBps_median"]) is not None:
                    ax.bar(xs + k * 0.4, f(r["useful_GBps_median"]), 0.38, color=c,
                           label=nm if xs == 0 else None)
                    used.append(dict(panel="hb_i_window", hint=hint, mask_id=m,
                                     phase=r["phase"], window_bytes=r["window_bytes"],
                                     useful_GBps_median=r["useful_GBps_median"],
                                     achieved_mops_median=r["achieved_mops_median"],
                                     valid_reps=r["valid_reps"],
                                     source_run=r["source_run"]))
            labels.append(f"{hint}\n{m}")
            xs += 1
    ax.set_xticks([i + 0.2 for i in range(len(labels))])
    ax.set_xticklabels(labels, fontsize=7)
    ax.set_ylabel("Useful GB/s, 2 ports")
    ax.set_title("(b) HB HDM I: table window vs stream window")
    ax.legend(fontsize=7)
    # (c) active vs wall useful BW on the repeat profiles
    ax = axes[2]
    labels, xs = [], 0
    for prof in ("p1", "p3", "p3_lat_control", "hb_hdm_m", "hb_hdm_i", "hb_dram_m"):
        for m in ("lo8", "full64"):
            r = grp("bw", prof, "nc", m)
            if not r:
                continue
            for k, (key, c, nm) in enumerate((("useful_GBps", "#1f77b4", "active"),
                                              ("wall_useful_GBps", "#9467bd", "wall"))):
                v = f(r[key + "_median"])
                if v is not None:
                    ax.bar(xs + k * 0.4, v, 0.38, color=c, label=nm if xs == 0 else None)
            used.append(dict(panel="active_wall", profile_id=prof, hint="nc",
                             mask_id=m, useful_GBps_median=r["useful_GBps_median"],
                             wall_useful_GBps_median=r["wall_useful_GBps_median"],
                             duty_median=r["duty_median"], valid_reps=r["valid_reps"],
                             source_run=r["source_run"]))
            labels.append(f"{prof}\n{m}")
            xs += 1
    ax.set_xticks([i + 0.2 for i in range(len(labels))])
    ax.set_xticklabels(labels, fontsize=6, rotation=45, ha="right")
    ax.set_yscale("log")
    ax.set_ylabel("Useful GB/s (log), nc, 2 ports")
    ax.set_title("(c) active-frame vs wall-frame useful BW")
    ax.legend(fontsize=7)
    fig.tight_layout(rect=(0, 0, 1, 0.975))   # room for the suptitle
    save(fig, out, "partial_write_controls", used, f"""# partial_write_controls

Source run: `{run}` (analysis/bw_summary.csv: phases bw, holder, hb_stream).

(a) Holder supply control, lo8, 2 ports, unpaced: the table's 16-holder 2 MiB
    SHARD against 16 holders on contiguous 1 MiB slices of a 16 MiB window.
    A rate that moves with placement is the holder's supply, not the path's.
    Numbers above the bars: duty = active / wall.
(b) Host Bias HDM I: the table's 8 MiB window, rebuilt (host flush + HDM
    device-cache purge) and consumed once per round, 50 rounds, against one
    continuous 128 MiB cold stream. The table keeps the 8 MiB value.
(c) Repeat profiles: useful GB/s in the FPGA active frame against the wall
    frame of the measured rounds (rebuild included). The active rate is a
    service rate; the wall rate is what a workload that rebuilds the state
    would see.
""")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--campaign", type=Path, required=True)
    ap.add_argument("--only", nargs="*")
    a = ap.parse_args()
    root = a.campaign if a.campaign.is_absolute() else REPO / a.campaign
    A, out = root / "analysis", root / "plots"
    out.mkdir(exist_ok=True)
    for name, fn in (("saturation", fig_saturation), ("latency", fig_latency),
                     ("payload", fig_payload), ("controls", fig_controls)):
        if a.only and name not in a.only:
            continue
        fn(A, out, str(a.campaign))


if __name__ == "__main__":
    sys.exit(main())
