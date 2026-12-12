#!/usr/bin/env python3
"""Do ED and TD share structure?  Crossing vs prefill level, over several runs.

Owner of the results: doc/opened_issues/sf_ed_td_shared_structure.md
Methodology, hypothesis space and verdict table:
                      doc/specs/2026-08-18-ed-td-shared-structure-ds.zh.md

ONE RUN CARRIES ONE PREFILL LEVEL -- it is a CLI option on the probe -- so the
quantity this question turns on, d(crossing)/d(prefill), only exists ACROSS run
directories.  That is why this is a separate script from analyze_sf_ed_td.py
(which reports one run) rather than a section inside it.

The verdict is a SLOPE, never an absolute position.  A cliff's absolute
position moves ~4 % with the pressure stride and the buffer allocation
(sf_ed_td_discrimination.md 7.6 endnote), and the absolute way count carries a
+-1 systematic from the undecided 24-vs-25 ways (local_sf_capacity_cross_rig.md
4.3).  Neither moves a slope, PROVIDED every run of one arm shares the same
--host-max-ws-per-core and the same pressure buffer.  This script checks that
and refuses to fit if they differ.

  one way = 2048 sets x 64 B = 0.125 MB/CHA
  H-P hard partition   slope 0            -- the trackers cannot borrow
  H-F F floating ways  slope -F/15        -- F ways shared with the 15 LLC ways
  H-U unified pool     slope -1           -- every LLC way taken costs an SF way

Usage:
  plot_sf_shared_structure.py -o fig.png \\
      --arm-e log/sf_shared/e_f0 log/sf_shared/e_f8 log/sf_shared/e_f15 \\
      --arm-t log/sf_shared/t_f0 log/sf_shared/t_f12 log/sf_shared/t_f23
"""
import argparse
import csv
import json
import os
import statistics as st
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analyze_sf_ed_td import crossing, drop_of, f, load   # noqa: E402

WAY_MB = 0.125          # 2048 sets x 64 B, per CHA
LLC_DATA_WAYS = 15      # what an H-F slope of -F/15 is measured against

# Prefill level is an ORDERED magnitude, so it gets an ordinal ramp of ONE hue
# rather than categorical slots -- light = no prefill, dark = full.  Steps are
# the dataviz reference palette's blue ordinal ramp; every length this script
# can emit (2..5) passes validate_palette.js --ordinal on the light surface.
# Six or more levels FAILS its adjacent-lightness gate, which is also about
# where a reader stops being able to order the curves, so five is the cap.
RAMP = ["#86b6ef", "#6da7ec", "#5598e7", "#3987e5", "#2a78d6",
        "#256abf", "#1c5cab", "#184f95", "#104281"]
RAMP_MAX = 5

# Each arm has one victim whose crossing is the readout.  The other variants
# are still plotted when present, as their own line style, because a variant
# that moves when it should not is the loudest possible sign that something
# other than the prefill changed between runs.
ARMS = {
    "e": dict(victim="host_e",   prefill="llc",
              title="Arm E — prefill the LLC (TD), beat on the SF (ED)",
              xlab="f_TD prefilled (ways)"),
    "t": dict(victim="host_llc", prefill="sf_stale",
              title="Arm T — prefill stale SF (ED), beat on the LLC (TD)",
              xlab="f_SF prefilled (ways)"),
}
MARKERS = {"host_e": "o", "host_m": "s", "host_llc": "^", "host_s2": "v",
           "device_s": "D", "device_e": "P"}


def ramp(n):
    """n evenly spaced steps of the ordinal ramp, light -> dark."""
    if n <= 1:
        return [RAMP[len(RAMP) // 2]]
    return [RAMP[round(i * (len(RAMP) - 1) / (n - 1))] for i in range(n)]


def run_summary(run_dir, chas):
    """Per-variant curves and crossings for one run, plus what it was.

    Returns a dict, or raises ValueError if the run cannot be compared (a
    failed CLDEMOTE gate makes every host_llc number in it meaningless)."""
    rows, man = load(run_dir)
    pairs = int(man.get("pressure_pairs") or man.get("host_physical_cores") or 0)
    if not pairs:
        pairs = int(rows[0]["pressure_pairs"])
    if man.get("cldemote_lands") is False:
        raise ValueError(f"{run_dir}: cldemote_lands=false — host_llc is not "
                         "an LLC victim in this run, so it cannot be compared")

    by = {}
    for r in rows:
        if r["valid"] != "1":
            continue
        by.setdefault((f(r["host_ws_bytes"]), r["variant"]), []).append(r)
    if not by:
        raise ValueError(f"{run_dir}: no valid rows")
    ws = sorted({k[0] for k in by})
    variants = sorted({k[1] for k in by})
    reps = sorted({r["rep"] for r in rows if r["valid"] == "1"})
    # Without a W = 0 rung the floor silently becomes 0 and this run's curve
    # is UNCORRECTED while its arm-mates are corrected -- which moves its
    # crossing, which is the one number the slope is made of.  Every prefill
    # level must carry its own floor (spec section 7-3), so a run without one
    # cannot join an arm.
    if 0.0 not in ws:
        raise ValueError(f"{run_dir}: no W=0 rung, so it has no baseline "
                         "floor; every prefill level needs its own "
                         "(--host-ws-list must start at 0)")

    xs = [w / (1 << 20) * pairs / chas for w in ws if w != 0.0]
    curves, cross, span = {}, {}, {}
    for v in variants:
        rs0 = by.get((0.0, v), [])
        d0 = st.median([drop_of(r) for r in rs0]) if rs0 else 0.0

        def corrected(subset):
            d = st.median([drop_of(r) for r in subset])
            return max(0.0, min(1.0, (d - d0) / (1 - d0))) if d0 < 1 else 0.0

        ys = []
        for w in ws:
            if w == 0.0:
                continue
            rs = by.get((w, v), [])
            ys.append(corrected(rs) if rs else float("nan"))
        curves[v] = ys
        cross[v] = crossing(xs, ys)
        # Per-rep crossings give the point its error bar.  A rep whose curve
        # never crosses is dropped rather than zeroed -- it is missing data,
        # not a crossing at the origin.
        per = []
        for rep in reps:
            rys = []
            for w in ws:
                if w == 0.0:
                    continue
                rs = [r for r in by.get((w, v), []) if r["rep"] == rep]
                rys.append(corrected(rs) if rs else float("nan"))
            c = crossing(xs, rys)
            if c is not None:
                per.append(c)
        span[v] = (min(per), max(per)) if per else None

    # The slope's x axis is the NOMINAL footprint the probe was told to
    # prefill.  What actually stayed resident is a separate, measured thing --
    # prefill_frac_llc at the W = 0 rung, where nothing is competing with it.
    # Report it beside the nominal value so a prefill that eroded on its own
    # is visible rather than being read as a prefill level that was applied.
    pf_live = None
    live = [f(r["prefill_frac_llc"]) for r in by.get((0.0, variants[0]), [])
            if r.get("prefill_frac_llc")]
    if live:
        pf_live = st.median(live)

    pf_bytes = int(man.get("prefill_bytes_per_core") or 0)
    return dict(
        prefill_live=pf_live,
        run=run_dir, man=man, pairs=pairs, xs=xs, curves=curves, cross=cross,
        span=span, variants=variants,
        prefill_mode=man.get("prefill_mode", "none"),
        prefill_ways=pf_bytes / (1 << 20) * pairs / chas / WAY_MB,
        stride=man.get("host-max-ws-per-core"),
        pressure_mode=man.get("pressure_mode", "read"),
        pa_base=man.get("host_pressure_pa_base"),
        pa_bytes=man.get("host_pressure_chunk_bytes"),
    )


def fit(pts):
    """Least-squares slope/intercept of (x, y) pairs. None if under-determined."""
    n = len(pts)
    if n < 2:
        return None
    mx = sum(p[0] for p in pts) / n
    my = sum(p[1] for p in pts) / n
    sxx = sum((p[0] - mx) ** 2 for p in pts)
    if sxx == 0:
        return None
    sxy = sum((p[0] - mx) * (p[1] - my) for p in pts)
    s = sxy / sxx
    return s, my - s * mx


def slope_envelope(xs, lo, hi):
    """Extreme slopes consistent with every point sitting anywhere in its
    [lo, hi] rep range.  Exhaustive over the 2^n corner assignments, which is
    exact and costs nothing at the <= 5 points this experiment produces."""
    n = len(xs)
    if n < 2 or n > 12:
        return None
    best = None
    for mask in range(1 << n):
        pts = [(xs[i], (hi[i] if mask >> i & 1 else lo[i])) for i in range(n)]
        r = fit(pts)
        if r is None:
            continue
        best = (r[0], r[0]) if best is None else (min(best[0], r[0]),
                                                  max(best[1], r[0]))
    return best


def classify(s, bound=None):
    """spec 5's verdict bands, on a slope in ways per way.

    @bound, when given, is the largest |slope| the reps are consistent with;
    the H-P band states its bound on F from THAT, not from the point
    estimate.  A point estimate of exactly 0.000 does not bound F at 0.0
    ways -- it bounds it at whatever the rep spread still allows.

    The hypothesis space is bounded on BOTH sides: H-P is 0, H-F is -F/15
    with F <= 15, H-U is -1.  A slope past -1.2 is outside every one of them
    and must say so rather than being rounded into H-U."""
    if s > 0.2:
        return ("OUTSIDE ALL THREE MODELS",
                "the crossing RISES with prefill; no shared-structure "
                "hypothesis predicts that — open its own issue")
    if s < -1.2:
        return ("OUTSIDE ALL THREE MODELS",
                "steeper than one SF way lost per LLC way taken; H-U is the "
                "steepest hypothesis in the space — open its own issue")
    if abs(s) <= 0.2:
        b = abs(bound) if bound is not None else abs(s)
        return ("H-P  hard partition",
                f"no borrowing resolvable; bounds F below "
                f"{b*LLC_DATA_WAYS:.1f} ways")
    if s <= -0.8:
        return ("H-U  unified tag pool",
                "every LLC way taken costs an SF way")
    return (f"H-F  {abs(s)*LLC_DATA_WAYS:.1f} floating ways",
            f"F = |slope| x {LLC_DATA_WAYS}")


def arm_report(say, arm, runs, chas):
    spec = ARMS[arm]
    say(f"=== {spec['title']} ===")
    if not runs:
        say("  (no runs given)")
        say("")
        return None
    runs = sorted(runs, key=lambda r: r["prefill_ways"])

    # The stride and the pressure buffer must be identical across the arm, or
    # the crossings move for a reason that is not the prefill (7.6 endnote).
    strides = {r["stride"] for r in runs}
    pmodes = {r["pressure_mode"] for r in runs}
    pas = {(r["pa_base"], r["pa_bytes"]) for r in runs}
    comparable = True
    if len(strides) > 1:
        say(f"  *** REFUSING TO FIT: --host-max-ws-per-core differs across the "
            f"arm ({sorted(map(str, strides))}).")
        say("  *** The crossing moves with the stride, so a slope across these "
            "runs is not a prefill effect.")
        comparable = False
    if len(pmodes) > 1:
        say(f"  *** REFUSING TO FIT: --pressure-mode differs across the arm "
            f"({sorted(pmodes)}).")
        comparable = False
    if len(pas) > 1:
        say("  *** WARNING: the pressure buffer's PA base/size differs across "
            "the arm; the per-CHA spread is not identical, so read the slope "
            "with care.")
    say(f"  prefill mode : {sorted({r['prefill_mode'] for r in runs})}")
    say(f"  pressure mode: {sorted(pmodes)}   stride: {sorted(map(str, strides))}")
    say("")

    v = spec["victim"]
    say(f"  readout variant: {v}")
    say(f"  {'prefill (ways)':>15s} {'crossing MB/CHA':>16s} {'ways':>8s} "
        f"{'rep range (ways)':>22s}  run")
    say("  (prefill (ways) is the NOMINAL footprint; [resident N%] is the "
        "measured")
    say("   share of it still in the LLC at the W=0 rung, where nothing "
        "competes with it)")
    xs, ys, lo, hi = [], [], [], []
    for r in runs:
        c = r["cross"].get(v)
        sp = r["span"].get(v)
        if c is None:
            say(f"  {r['prefill_ways']:15.2f} {'never crosses':>16s} "
                f"{'':>8s} {'':>22s}  {r['run']}")
            continue
        rng = (f"{sp[0]/WAY_MB:9.2f}..{sp[1]/WAY_MB:<9.2f}" if sp else " " * 20)
        live = ("" if r.get("prefill_live") is None
                else f"  [resident {r['prefill_live']*100:.0f}%]")
        say(f"  {r['prefill_ways']:15.2f} {c:16.3f} {c/WAY_MB:8.2f} "
            f"{rng:>22s}{live}  {r['run']}")
        xs.append(r["prefill_ways"])
        ys.append(c / WAY_MB)
        lo.append((sp[0] if sp else c) / WAY_MB)
        hi.append((sp[1] if sp else c) / WAY_MB)
    say("")

    # Every other variant present, as a "nothing else moved" control.
    others = sorted({o for r in runs for o in r["variants"]} - {v})
    if others:
        say(f"  {'controls':>15s} " + "  ".join(f"{o:>12s}" for o in others))
        for r in runs:
            cells = []
            for o in others:
                c = r["cross"].get(o)
                cells.append(f"{c/WAY_MB:12.2f}" if c else f"{'never':>12s}")
            say(f"  {r['prefill_ways']:15.2f} " + "  ".join(cells))
        say("  A control that moves with the prefill means something other "
            "than the")
        say("  prefill changed between these runs; fix that before reading the "
            "verdict.")
        say("")

    if not comparable:
        say("  VERDICT: withheld — the runs are not comparable (see above).")
        say("")
        return None
    if len(xs) < 2:
        say("  VERDICT: withheld — need at least two prefill levels that "
            "cross.")
        say("")
        return None

    r = fit(list(zip(xs, ys)))
    if r is None:
        say("  VERDICT: withheld — every run in this arm has the SAME prefill "
            "level, so there is no slope to fit.")
        say("")
        return None
    env = slope_envelope(xs, lo, hi)
    # The F bound the H-P band quotes must come from the widest slope the reps
    # allow, not from the point estimate.
    bound = max(abs(env[0]), abs(env[1])) if env else None
    label, why = classify(r[0], bound)
    say(f"  slope        : {r[0]:+.3f} ways per prefilled way")
    if env:
        say(f"  rep envelope : {env[0]:+.3f} .. {env[1]:+.3f}")
        bands = {classify(env[0], bound)[0], classify(env[1], bound)[0], label}
        say(f"  VERDICT      : {label}   ({why})")
        if len(bands) > 1:
            say("  *** The rep envelope straddles more than one band "
                f"({', '.join(sorted(bands))}).")
            say("  *** The verdict above is the point estimate only. Add reps "
                "or prefill levels.")
    else:
        say(f"  VERDICT      : {label}   ({why})")
    say("")
    return dict(arm=arm, runs=runs, victim=v, slope=r[0], envelope=env,
                verdict=label)


def draw(path, results, chas):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                    "..", "..", "..", "doc", "writing", "plots"))
    from paperstyle import frame_axes, LEGEND_KW      # noqa: E402

    fig, axes = plt.subplots(1, 2, figsize=(10.0, 4.2))
    for ax, arm in zip(axes, ("e", "t")):
        spec = ARMS[arm]
        res = results.get(arm)
        ax.set_title(spec["title"], fontsize=9)
        ax.set_xlabel("host pressure working set (MB per CHA)", fontsize=8.5)
        ax.set_ylabel("victims that left the on-chip hierarchy (%)\n"
                      "baseline-corrected", fontsize=8.5)
        ax.set_ylim(-3, 103)
        ax.tick_params(labelsize=8)
        if not res:
            ax.text(0.5, 0.5, "no comparable runs", ha="center", va="center",
                    transform=ax.transAxes, fontsize=9, color="#52514e")
            frame_axes(ax)
            continue
        runs = res["runs"][:RAMP_MAX]
        cols = ramp(len(runs))
        v = res["victim"]
        for col, r in zip(cols, runs):
            ys = r["curves"].get(v)
            if not ys:
                continue
            ax.plot(r["xs"], [y * 100 for y in ys], marker=MARKERS.get(v, "o"),
                    color=col, lw=1.8, ms=5, mew=0.5, mec="#fcfcfb",
                    label=f"{spec['xlab'].split()[0]} = "
                          f"{r['prefill_ways']:.1f} ways")
        ax.axhline(50, color="#b5b5b5", lw=0.8, ls=":")
        # Crossing rug along the TOP, not a marker on the 50 % line: when two
        # levels land on the same cliff their curves coincide exactly, and a
        # marker sitting on the curve is then invisible under the darkest one.
        for col, r in zip(cols, runs):
            c = r["cross"].get(v)
            if c:
                ax.plot([c], [97], marker="v", ms=6, color=col,
                        mec="#fcfcfb", mew=0.6, zorder=5, clip_on=False)
        ax.legend(loc="upper left", fontsize=7.5, **LEGEND_KW)
        frame_axes(ax)
        sl = res["slope"]
        ax.text(0.98, 0.03,
                f"{v}\nslope {sl:+.3f} ways/way\n{res['verdict']}",
                transform=ax.transAxes, ha="right", va="bottom", fontsize=7.5,
                color="#0b0b0b")
    fig.tight_layout()
    fig.savefig(path, dpi=160)
    print(f"[written] {path}")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--arm-e", nargs="*", default=[], metavar="RUN_DIR",
                    help="runs of Arm E: --prefill llc, one per f_TD level")
    ap.add_argument("--arm-t", nargs="*", default=[], metavar="RUN_DIR",
                    help="runs of Arm T: --prefill sf_stale, one per f_SF level")
    ap.add_argument("--chas", type=int, default=32,
                    help="home CHAs the pressure spreads over (SNC off: 32)")
    ap.add_argument("-o", "--out", default=None, help="write the figure here")
    ap.add_argument("--report", default=None,
                    help="write the text report here (default: <out>.txt, or "
                         "stdout only when there is no --out)")
    args = ap.parse_args()
    if not args.arm_e and not args.arm_t:
        ap.error("give at least one of --arm-e / --arm-t")

    out = []

    def say(s=""):
        print(s)
        out.append(s)

    say("ED/TD SHARED STRUCTURE — crossing vs prefill level")
    say(f"  1 way = {WAY_MB} MB/CHA; {args.chas} home CHAs")
    say("  Owner: doc/opened_issues/sf_ed_td_shared_structure.md")
    say("")

    results = {}
    for arm, dirs in (("e", args.arm_e), ("t", args.arm_t)):
        runs = []
        for d in dirs:
            try:
                runs.append(run_summary(d, args.chas))
            # load() raises TypeError on a zero-length result.csv
            # (DictReader.fieldnames is None -> len(None)), and IndexError on
            # one that has a header and no rows.  A half-written run
            # directory is the normal case while a sweep is in flight, so
            # skip it with a message rather than aborting the whole report.
            except (ValueError, OSError, KeyError, TypeError, IndexError) as e:
                say(f"  *** SKIPPED {d}: {e}")
        r = arm_report(say, arm, runs, args.chas)
        if r:
            results[arm] = r
        elif runs:
            # Keep the curves for the figure even when the verdict is withheld;
            # a picture of an unfittable arm is exactly what shows why.
            results[arm] = dict(arm=arm, runs=sorted(runs,
                                                     key=lambda x: x["prefill_ways"]),
                                victim=ARMS[arm]["victim"], slope=float("nan"),
                                envelope=None, verdict="verdict withheld")

    for arm, res in results.items():
        if len(res["runs"]) > RAMP_MAX:
            say(f"  NOTE: arm {arm.upper()} has {len(res['runs'])} prefill "
                f"levels; the figure draws the first {RAMP_MAX} (the ordinal "
                "ramp cannot keep more levels distinguishable). The table "
                "above covers all of them.")

    if args.out:
        draw(args.out, results, args.chas)
    rp = args.report or (os.path.splitext(args.out)[0] + ".txt"
                         if args.out else None)
    if rp:
        with open(rp, "w") as fh:
            fh.write("\n".join(out) + "\n")
        print(f"[written] {rp}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
