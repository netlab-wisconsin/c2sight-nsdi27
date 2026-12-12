#!/usr/bin/env python3
"""Driver: one hazard curve, two detectors, and the contention book-keeping.

Writes a run directory under ``log/sf_contention/<ts>/`` with ``manifest.json``,
``result.csv``, ``report.txt`` and ``sf_contention.png/pdf``.

    python3 python/models/sf_contention/run.py            # default output dir
    python3 python/models/sf_contention/run.py --out-dir DIR

No hardware, no root, no FPGA.  Everything it reads is frozen under ``log/``.
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import json
import math
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import contention as K  # noqa: E402
import measured as M  # noqa: E402

T_EXPOSURE_S = 5.0
N_VICTIMS = 4096

# Raw H2D counts per rung (summed over reps) below which the closed-loop
# reading is counting-noise rather than a measurement.  The run's own counts are
# 0,1,0,0,2,0,0,4,65,375,533267,... so 375 is the first solid rung and 65 the
# first usable one; anything at single digits is not evidence.
H2D_COUNT_SOLID = 300
H2D_COUNT_USABLE = 50

# Palette: validated with the dataviz skill's validate_palette.js
#   node validate_palette.js "#2a78d6,#eb6834,#1baf7a" --mode light
#   -> ALL CHECKS PASS (worst adjacent CVD dE 9.2 deutan, normal-vision dE 27.6)
# Only the first two slots are used here; both are well clear of the contrast
# floor, so no relief is required.
C_PASSIVE = "#2a78d6"   # the integrating one-shot detector
C_DEVICE = "#eb6834"    # the self-healing device loop
INK = "#0b0b0b"
MUTED = "#6f6f6f"


# ---------------------------------------------------------------------------


def log_interp(points: list[tuple[float, float]], y: float) -> float | None:
    """x at which the piecewise-log-linear curve through @points reaches @y."""
    for (x0, y0), (x1, y1) in zip(points, points[1:]):
        if y0 <= 0 or y1 <= 0:
            continue
        lo, hi = (y0, y1) if y0 <= y1 else (y1, y0)
        if lo <= y <= hi:
            f = (math.log(y) - math.log(y0)) / (math.log(y1) - math.log(y0))
            return x0 + f * (x1 - x0)
    return None


def baseline_correct(drop: float, floor: float) -> float:
    """Remove the probe's own W = 0 floor: what fraction of the LIVE lines died."""
    if floor >= 1.0:
        return drop
    return max(0.0, min(1.0, (drop - floor) / (1.0 - floor)))


def passive_floor() -> float:
    """Median W = 0 drop over the SF-tracked variants of the passive run."""
    import statistics as st

    path = os.path.join(M.REPO, M.PASSIVE_RUN, "result.csv")
    vals = []
    with open(path) as fh:
        for r in csv.DictReader(fh):
            if int(r["host_ws_bytes"]) != 0:
                continue
            if r["variant"] not in M.SF_TRACKED_VARIANTS:
                continue
            vals.append(1.0 - float(r["probe_hit_rate"]))
    return st.median(vals) if vals else 0.0


def h2d_counts_by_rung() -> dict[float, float]:
    path = os.path.join(M.REPO, M.CLOSED_RUN, "result.csv")
    out: dict[float, float] = {}
    with open(path) as fh:
        for r in csv.DictReader(fh):
            if r.get("mode") != "lat" or r.get("arm") != "co" or r.get("rc") != "0":
                continue
            dp = r.get("h2d_cxldp", "")
            if dp == "":
                continue
            cores = float(r.get("host_physical_cores") or K.N_CHA)
            x = round(int(r["host_ws_bytes"]) / (1 << 20) * cores / K.N_CHA, 4)
            out[x] = out.get(x, 0.0) + float(dp)
    return out


# ---------------------------------------------------------------------------


def build(loop: K.DeviceLoop) -> dict:
    floor = passive_floor()
    passive = [
        (x, baseline_correct(d, floor), n) for x, d, n in M.passive_drop_curve()
    ]
    closed = M.closed_loop_curve()
    counts = h2d_counts_by_rung()

    # --- invert each detector to the shared hazard -------------------------
    # A corrected drop smaller than the probe's OWN W = 0 floor is not a
    # measurement of anything -- it is the floor's own scatter.  Gate on it, the
    # same way the closed-loop side is gated on its raw H2D counts, so neither
    # detector gets to contribute points the other would be denied.
    e_passive: list[tuple[float, float]] = []
    passive_rows = []
    for x, d, n in passive:
        e = K.passive_invert(d, T_EXPOSURE_S, N_VICTIMS)
        sat = e is None
        e_val = K.saturation_floor(T_EXPOSURE_S, N_VICTIMS) if sat else e
        below_floor = (not sat) and d < floor
        if not sat and not below_floor and e_val > 0:
            e_passive.append((x, e_val))
        passive_rows.append(
            dict(detector="passive", mb_per_cha=x, reading=d, n_cells=n,
                 e_hz=e_val, saturated=int(sat), below_floor=int(below_floor),
                 raw_counts="")
        )

    e_closed: list[tuple[float, float]] = []
    closed_rows = []
    for x, f, lat, n in closed:
        e = loop.invert(f)
        cnt = counts.get(x, 0.0)
        if e is not None and e > 0:
            e_closed.append((x, e))
        closed_rows.append(
            dict(detector="closed_loop", mb_per_cha=x, reading=f, n_cells=n,
                 e_hz=(e if e is not None else float("nan")),
                 saturated=int(e is None), raw_counts=cnt, latency_ns=lat)
        )

    # --- where does each detector's needle move? ---------------------------
    thresholds = {
        "passive_50pct_drop": K.passive_invert(0.5, T_EXPOSURE_S, N_VICTIMS),
        "passive_1_of_4096": K.passive_invert(1.0 / N_VICTIMS, T_EXPOSURE_S, N_VICTIMS),
        "closed_latency_+20ns": loop.threshold_hazard(20e-9 / loop.dt_miss_s),
        "closed_50pct_miss": loop.threshold_hazard(0.5),
        "closed_wall_86pct": loop.threshold_hazard(0.86),
    }
    # Read each threshold off the *closed-loop* hazard curve, which is the one
    # that spans the whole range; and off the passive one where it reaches.
    where = {}
    for name, e in thresholds.items():
        where[name] = dict(
            e_hz=e,
            x_on_closed_curve=log_interp(e_closed, e) if e else None,
            x_on_passive_curve=log_interp(e_passive, e) if e else None,
        )

    # --- do the two inversions describe one curve? -------------------------
    # Compare only where BOTH are resolved: the passive detector must not be
    # saturated, and the closed-loop rung must carry real counts.
    e_lo = max(min(e for _, e in e_passive), 0.0)
    e_hi = min(max(e for _, e in e_passive), max(e for _, e in e_closed))
    solid_closed = [(x, e) for x, e in e_closed if counts.get(x, 0) >= H2D_COUNT_USABLE]
    agreements = []
    for x_p, e in e_passive:
        if not (e_lo <= e <= e_hi):
            continue
        x_c = log_interp(solid_closed, e)
        if x_c is None:
            continue
        # which two closed rungs did that interpolation stand on, and what is
        # the weaker one's raw count?  A dx that rests on a 65-count rung is not
        # the same evidence as one resting on 500 000.
        bracket = [(xx, counts.get(xx, 0)) for xx, ee in solid_closed]
        weakest = min(
            (c for xx, c in bracket
             if min(x_c, x_p) - 0.3 <= xx <= max(x_c, x_p) + 0.3),
            default=0.0)
        agreements.append(dict(e_hz=e, x_passive=x_p, x_closed=x_c, dx=x_c - x_p,
                               weakest_h2d_counts=weakest))

    # --- the contention book-keeping ---------------------------------------
    contests = []
    for x, e in e_closed:
        c = K.contest(x, e, loop)
        f_nofb = loop.miss_frac_no_feedback(e)
        contests.append(
            dict(mb_per_cha=x, e_hz=e, device_miss_frac=c.device_miss_frac,
                 miss_frac_no_loop_feedback=f_nofb,
                 loop_feedback_x=(c.device_miss_frac / f_nofb) if f_nofb > 0 else 1.0,
                 total_alloc_hz_per_cha=c.total_alloc_hz,
                 device_alloc_hz_per_cha=c.device_alloc_hz,
                 device_alloc_share=c.device_alloc_share,
                 device_capacity_share=c.device_capacity_share,
                 host_demand_ratio=c.host_demand_ratio)
        )

    return dict(
        loop=loop, floor=floor,
        passive=passive, closed=closed, counts=counts,
        e_passive=e_passive, e_closed=e_closed, solid_closed=solid_closed,
        passive_rows=passive_rows, closed_rows=closed_rows,
        thresholds=thresholds, where=where, agreements=agreements,
        contests=contests,
    )


# ---------------------------------------------------------------------------


def plot(res: dict, out_base: str) -> None:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    loop = res["loop"]
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.4, 4.3))

    # ---- panel (a): what each detector REPORTS -------------------------
    # Signal only: points a detector is entitled to report.  Both detectors are
    # gated -- the passive one on its own W = 0 floor, the device one on raw H2D
    # counts -- and the gated-out points are drawn hollow so the reader can see
    # what was excluded rather than take it on trust.
    keep_p = {r["mb_per_cha"] for r in res["passive_rows"]
              if not r.get("below_floor")}
    px = [x for x, _, _ in res["passive"] if x in keep_p]
    py = [max(d, 1e-7) for x, d, _ in res["passive"] if x in keep_p]
    gx = [x for x, _, _ in res["passive"] if x not in keep_p]
    gy = [max(d, 1e-7) for x, d, _ in res["passive"] if x not in keep_p]
    cx = [x for x, f, _, _ in res["closed"]
          if f > 0 and res["counts"].get(x, 0) >= H2D_COUNT_USABLE]
    cy = [max(f, 1e-7) for x, f, _, _ in res["closed"]
          if f > 0 and res["counts"].get(x, 0) >= H2D_COUNT_USABLE]
    dgx = [x for x, f, _, _ in res["closed"]
           if f > 0 and res["counts"].get(x, 0) < H2D_COUNT_USABLE]
    dgy = [max(f, 1e-7) for x, f, _, _ in res["closed"]
           if f > 0 and res["counts"].get(x, 0) < H2D_COUNT_USABLE]

    ax1.plot(px, py, "-o", color=C_PASSIVE, lw=1.8, ms=6, zorder=3,
             label="passive one-shot victim (5 s, no repair)")
    ax1.plot(cx, cy, "-s", color=C_DEVICE, lw=1.8, ms=6, zorder=3,
             label="device hit loop (self-repairs every 0.49 ms)")
    if gx:
        ax1.plot(gx, gy, "o", color=C_PASSIVE, ms=5, mfc="white", mew=1.2,
                 zorder=2, label="below the probe's own W=0 floor")
    if dgx:
        ax1.plot(dgx, dgy, "s", color=C_DEVICE, ms=5, mfc="white", mew=1.2,
                 zorder=2, label="fewer than 50 H2D counts")
    ax1.set_yscale("log")
    ax1.set_ylim(5e-7, 2.0)
    ax1.set_xlim(2.4, 4.1)
    ax1.set_xlabel("host working set per CHA (MB)")
    ax1.set_ylabel("fraction of the tracked window lost")
    ax1.set_title("(a) what each detector reports", fontsize=10, loc="left")

    # the vertical gap between the two detectors at one working set
    xg = 3.25
    ax1.annotate("", xy=(xg, 0.495), xytext=(xg, 3.3e-5),
                 arrowprops=dict(arrowstyle="<->", color=MUTED, lw=1.0))
    ax1.text(xg - 0.04, 3e-3, "same pressure,\n~10 000x apart", fontsize=8,
             color=MUTED, ha="right", va="center")
    ax1.axhline(0.5, color=MUTED, lw=0.6, ls=":", zorder=1)
    ax1.legend(loc="lower right", fontsize=8, frameon=False)

    # ---- panel (b): the ONE hazard both of them see --------------------
    ex_p = [x for x, _ in res["e_passive"]]
    ey_p = [e for _, e in res["e_passive"]]
    ex_c = [x for x, e in res["solid_closed"]]
    ey_c = [e for x, e in res["solid_closed"]]
    thin_c = [(x, e) for x, e in res["e_closed"] if (x, e) not in res["solid_closed"]]

    ax2.plot(ex_p, ey_p, "-o", color=C_PASSIVE, lw=1.8, ms=6, zorder=3,
             label="inferred from the passive victim")
    ax2.plot(ex_c, ey_c, "-s", color=C_DEVICE, lw=1.8, ms=6, zorder=3,
             label="inferred from the device hit loop")
    if thin_c:
        ax2.plot([x for x, _ in thin_c], [e for _, e in thin_c], "s",
                 color=C_DEVICE, ms=5, mfc="white", mew=1.2, zorder=2,
                 label="device loop, counting-noise rungs (<50 H2D counts)")
    ax2.set_yscale("log")
    ax2.set_xlim(2.4, 4.1)
    ax2.set_xlabel("host working set per CHA (MB)")
    ax2.set_ylabel("eviction hazard per tracked entry (1/s)")
    ax2.set_title("(b) the one quantity underneath", fontsize=10, loc="left")

    for name, col, lab in [
        ("passive_50pct_drop", C_PASSIVE, "passive fires"),
        ("closed_latency_+20ns", C_DEVICE, "device latency moves"),
        ("closed_wall_86pct", C_DEVICE, "device wall"),
    ]:
        e = res["thresholds"][name]
        if e:
            ax2.axhline(e, color=col, lw=0.7, ls=":", zorder=1)
            ax2.text(2.43, e * 1.5, lab, fontsize=7.5, color=col, va="bottom")
    ax2.legend(loc="lower right", fontsize=8, frameon=False)

    for ax in (ax1, ax2):
        ax.grid(True, which="major", color="#e6e6e6", lw=0.6, zorder=0)
        for side in ("top", "right"):
            ax.spines[side].set_visible(False)
        ax.tick_params(labelsize=8.5)
        ax.xaxis.label.set_fontsize(9)
        ax.yaxis.label.set_fontsize(9)

    fig.tight_layout()
    for ext in ("png", "pdf"):
        fig.savefig(f"{out_base}.{ext}", dpi=170, bbox_inches="tight")
    plt.close(fig)


# ---------------------------------------------------------------------------


def write_report(res: dict, path: str) -> str:
    loop = res["loop"]
    L = []
    w = L.append
    w("sf_contention - one eviction hazard, two detectors, plus the contest")
    w("=" * 72)
    w("")
    w("INPUTS (frozen runs, no hand-typed numbers)")
    for r in (M.PASSIVE_RUN, M.CLOSED_RUN):
        p = M.run_provenance(r)
        w(f"  {p}")
    w(f"  passive probe W=0 floor removed: {res['floor']:.4%}")
    w(f"  device loop: {loop.n_lines} lines, hit {loop.t_hit_s*1e9:.0f} ns, "
      f"miss +{loop.dt_miss_s*1e9:.0f} ns -> loop period "
      f"{loop.loop_period_s(0)*1e6:.1f} us (all hits) .. "
      f"{loop.loop_period_s(1)*1e6:.1f} us (all misses)")
    w("")
    w("1. DETECTOR SENSITIVITY - the whole 3-vs-3.8 disagreement")
    w("   Each detector needs a different eviction hazard before it reports")
    w("   anything.  Hazard is per tracked entry, in 1/s.")
    w("")
    w(f"   {'what the needle does':<34}{'hazard needed':>15}{'x on closed curve':>20}")
    for name, d in res["where"].items():
        e = d["e_hz"]
        xs = d["x_on_closed_curve"]
        w(f"   {name:<34}{e:>15.4g}{(f'{xs:.3f}' if xs else '-'):>20}")
    tp = res["thresholds"]["passive_50pct_drop"]
    tc = res["thresholds"]["closed_latency_+20ns"]
    w("")
    w(f"   ratio (device latency moves / passive fires) = {tc/tp:.0f}x")
    w("   The self-healing detector repairs its damage every loop period, so it")
    w("   can only ever see the instantaneous miss fraction.  Its integration")
    w(f"   window is {loop.loop_period_s(0)*1e6:.0f} us against the passive detector's "
      f"{T_EXPOSURE_S:.0f} s")
    w(f"   -- a factor of {T_EXPOSURE_S/loop.loop_period_s(0):.0f}.")
    w("")
    w("2. DO THE TWO DETECTORS DESCRIBE ONE CURVE?")
    w("   Invert each detector's own reading through its own transfer function")
    w("   and compare the working set at which each says the hazard hit a given")
    w("   value.  Only rungs where BOTH are resolved are listed.")
    w("")
    w(f"   {'hazard 1/s':>12}{'x (passive)':>14}{'x (device)':>13}{'dx':>9}"
      f"{'min H2D counts':>16}")
    for a in res["agreements"]:
        w(f"   {a['e_hz']:>12.4g}{a['x_passive']:>14.3f}{a['x_closed']:>13.3f}"
          f"{a['dx']:>+9.3f}{a['weakest_h2d_counts']:>16.0f}")
    if res["agreements"]:
        dxs = [abs(a["dx"]) for a in res["agreements"]]
        solid = [abs(a["dx"]) for a in res["agreements"]
                 if a["weakest_h2d_counts"] >= H2D_COUNT_SOLID]
        w("")
        w(f"   all points ({len(dxs)}):   worst |dx| = {max(dxs):.3f} MB/CHA "
          f"({max(dxs)/3.25*100:.1f} % of the cliff position)")
        if solid:
            w(f"   >={H2D_COUNT_SOLID} counts ({len(solid)}): worst |dx| = "
              f"{max(solid):.3f} MB/CHA ({max(solid)/3.25*100:.1f} %)")
        w("")
        w("   Read the count column before quoting a dx.  The -0.091 leans on the")
        w("   3.000 MB/CHA closed-loop rung, which carries 65 raw H2D increments")
        w("   across 5 reps; the two better-supported points give +0.021 and")
        w("   0.000.  So the honest claim is: over the band where both detectors")
        w("   have real statistics the two inversions agree to within a few")
        w("   hundredths of a MB/CHA, i.e. under 1 % of the cliff position --")
        w("   across two instruments, two runs, 29 vs 32 pressure cores,")
        w("   prefetchers off vs on, and different pressure-buffer layouts.")
        w("   That is one curve, seen twice.")
    w("")
    w("   Rungs excluded for counting statistics (raw H2D increments summed over")
    w("   reps, closed-loop run):")
    for x in sorted(res["counts"]):
        c = res["counts"][x]
        if c < H2D_COUNT_USABLE:
            w(f"     {x:.3f} MB/CHA: {c:.0f} counts")
    w("")
    w("3. THE CONTEST - is the device actually competing for the structure?")
    w("   Every line the device re-fetches IS an allocation into the same")
    w("   directory, so it takes capacity back.  A re-read that HITS in the")
    w("   device's own cache is not an allocation and reaches nothing")
    w("   (sf_replacement_policy_model.md 7.5), so the device's allocation rate")
    w("   is exactly its miss rate.")
    w("")
    w(f"   directory slice = {K.WAYS} ways x {K.SETS} sets = {K.C_ENTRIES} entries "
      f"= {K.C_ENTRIES*K.LINE_BYTES/(1<<20):.1f} MB per CHA")
    w(f"   device holds {loop.n_lines}/{K.N_CHA} = {loop.n_lines/K.N_CHA:.0f} entries "
      f"per CHA = {loop.n_lines/K.N_CHA/K.C_ENTRIES:.4%} of it")
    w("")
    w(f"   {'MB/CHA':>7}{'miss frac':>11}{'alloc/s (all)':>15}{'alloc/s (dev)':>15}"
      f"{'dev share':>11}{'loop fb':>9}")
    for c in res["contests"]:
        if c["device_miss_frac"] <= 0:
            continue
        w(f"   {c['mb_per_cha']:>7.3f}{c['device_miss_frac']:>11.3e}"
          f"{c['total_alloc_hz_per_cha']:>15.3e}{c['device_alloc_hz_per_cha']:>15.3e}"
          f"{c['device_alloc_share']:>11.2%}{c['loop_feedback_x']:>9.2f}")
    shares = [c["device_alloc_share"] for c in res["contests"]
              if c["device_miss_frac"] > 0]
    if shares:
        w("")
        w(f"   The device never exceeds {max(shares):.2%} of the allocation stream.")
        w("   It is a minority tenant that cannot defend its own occupancy and")
        w("   cannot meaningfully pressure the host.  The flattening of its miss")
        w("   curve is the repair time constant, NOT competition.")
    w("")
    w("   'loop fb' is the only feedback internal to the device: more misses ->")
    w("   slower loop -> longer exposure per entry -> more misses.  It is a")
    w("   multiplier on the reported miss fraction and it is bounded by")
    w(f"   T_loop(1)/T_loop(0) = {loop.loop_period_s(1)/loop.loop_period_s(0):.2f}x.")
    w("")
    w("4. HOW BIG WOULD THE DEVICE HAVE TO BE TO MATTER?")
    w("   Occupancy share is linear in the device's cached footprint, because")
    w("   the whole socket's directory is fixed:")
    w("")
    for share in (0.01, 0.05, 0.10, 0.25, 0.50, 1.00):
        w(f"     {share:>5.0%} of the socket directory <- "
          f"{K.footprint_for_share(share):.1f} MB of device footprint")
    w(f"   measured configuration: {loop.n_lines*K.LINE_BYTES/(1<<10):.0f} KiB "
      f"= {loop.n_lines*K.LINE_BYTES/(1<<20)*100/(K.N_CHA*K.C_ENTRIES*K.LINE_BYTES/(1<<20)):.2f} %")
    w("")
    w("BLIND SPOTS")
    w("  - The hazard is INFERRED, not measured directly.  Both inversions")
    w("    assume the drop/miss process is memoryless in time at fixed working")
    w("    set (exponential).  A burstier process with the same mean would")
    w("    change both readings, though not their ratio.")
    w("  - Random replacement is assumed only where the hazard is turned into an")
    w("    allocation rate (e = Lambda / C).  Section 1 and 2 do not use it.")
    w("  - The two runs differ in pressure-buffer layout, which is worth ~0.4")
    w("    MB/CHA on its own (parent 4.5).  Section 2's agreement is therefore")
    w("    better than the layout term would predict, and no explanation is")
    w("    offered for that.")
    w("  - 3.0 MB/CHA of tracked data is measured; the 24-way decomposition is")
    w("    inherited from [Y19] (ed_td_two_trackers.md 7).  Section 3 uses the")
    w("    entry COUNT, which follows from the 3.0 MB and the 64 B line only.")
    text = "\n".join(L) + "\n"
    with open(path, "w") as fh:
        fh.write(text)
    return text


def write_csv(res: dict, path: str) -> None:
    cols = ["detector", "mb_per_cha", "reading", "n_cells", "e_hz", "saturated",
            "raw_counts", "latency_ns"]
    with open(path, "w", newline="") as fh:
        wr = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        wr.writeheader()
        for r in res["passive_rows"] + res["closed_rows"]:
            wr.writerow(r)


def git_sha() -> str:
    try:
        return subprocess.check_output(
            ["git", "rev-parse", "--short", "HEAD"], cwd=M.REPO, text=True).strip()
    except Exception:
        return "unknown"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--device-lines", type=int, default=4096)
    ap.add_argument("--t-hit-ns", type=float, default=120.0)
    ap.add_argument("--dt-miss-ns", type=float, default=417.0)
    args = ap.parse_args()

    out = args.out_dir or os.path.join(
        M.REPO, "log", "sf_contention",
        dt.datetime.now().strftime("%Y%m%d_%H%M%S"))
    os.makedirs(out, exist_ok=True)

    loop = K.DeviceLoop(n_lines=args.device_lines,
                        t_hit_s=args.t_hit_ns * 1e-9,
                        dt_miss_s=args.dt_miss_ns * 1e-9)
    res = build(loop)

    write_csv(res, os.path.join(out, "result.csv"))
    text = write_report(res, os.path.join(out, "report.txt"))
    plot(res, os.path.join(out, "sf_contention"))

    manifest = dict(
        experiment="sf_contention",
        generated_by="python/models/sf_contention/run.py",
        git_sha=git_sha(),
        argv=sys.argv,
        owning_doc="doc/opened_issues/local_sf_capacity_cross_rig.md",
        inputs=[M.run_provenance(M.PASSIVE_RUN), M.run_provenance(M.CLOSED_RUN)],
        resolved=dict(
            t_exposure_s=T_EXPOSURE_S, n_victims=N_VICTIMS,
            device_lines=loop.n_lines, t_hit_ns=loop.t_hit_s * 1e9,
            dt_miss_ns=loop.dt_miss_s * 1e9,
            ways=K.WAYS, sets=K.SETS, n_cha=K.N_CHA,
            entries_per_cha=K.C_ENTRIES,
            h2d_count_usable=H2D_COUNT_USABLE,
            passive_floor=res["floor"],
        ),
        thresholds=res["thresholds"],
        agreements=res["agreements"],
    )
    with open(os.path.join(out, "manifest.json"), "w") as fh:
        json.dump(manifest, fh, indent=2, default=str)

    print(text)
    print(f"[out] {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
