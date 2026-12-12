#!/usr/bin/env python3
"""Analyse an sf_knee_lifetime_clst_probe run for the ED-vs-TD question.

Owner of the results: doc/opened_issues/sf_ed_td_discrimination.md
Parent issue:         doc/opened_issues/local_sf_capacity_cross_rig.md §4.4.2

The question is whether two victims that differ ONLY in which host structure
tracks them (the snoop filter vs the LLC tag array) die at different pressures.
That needs three things this script computes and nothing else in the repo does:

1.  ONE drop metric that means the same thing for every host variant.  The
    probe's own `probe_hit_rate` cuts at "still in the holder's private cache",
    which scores a surviving host_llc victim as dropped, because an LLC-resident
    line is by construction not private.  We use `drop_resident` instead — the
    fraction of probed lines that came back in the DRAM latency band, i.e. that
    left the on-chip hierarchy altogether.  For host_e that is the same event
    the old cut measured (§6.6 found zero surviving lines in the LLC band), so
    the two agree where they overlap.

2.  BASELINE CORRECTION.  Every host arm has a floor: ~6 % of lines come back
    slow with the pressure workers parked.  A clean LLC line additionally has no
    owner defending it, so ambient socket traffic erodes it on its own.  The
    W = 0 rung measures that floor per variant, and the corrected drop
        d' = (d - d0) / (1 - d0)
    is what the cliffs are read from.  Comparing raw drops would charge host_llc
    for erosion the pressure did not cause.

3.  A PRESSURE-IDENTITY CHECK.  The whole design rests on the pressure being
    byte-identical across variants at a rung.  If SF_EVICTION disagrees between
    variants at the same W, the victim is not the only moving part and no cliff
    comparison is valid.

Schema 5+ runs also carry `pressure_mode` and the `prefill_*` columns.  This
script reports them per run.  The ED/TD SHARED-STRUCTURE question needs the
crossing compared ACROSS prefill levels, and one run carries one prefill level
(it is a CLI option), so that comparison lives in plot_sf_shared_structure.py,
which takes several run directories.  Owner of those results:
doc/opened_issues/sf_ed_td_shared_structure.md.
"""
import argparse
import csv
import json
import math
import os
import statistics as st
import sys

HOST_VARIANTS = ("host_e", "host_m", "host_llc", "host_s2")


def load(run_dir):
    with open(os.path.join(run_dir, "result.csv")) as f:
        rdr = csv.DictReader(f)
        n = len(rdr.fieldnames)
        # Tolerate a truncated final line so this can be run against a sweep
        # that is still writing.
        rows = [r for r in rdr if len(r) == n and None not in r.values()]
    man = {}
    mpath = os.path.join(run_dir, "manifest.json")
    if os.path.exists(mpath):
        with open(mpath) as f:
            man = json.load(f)
    return rows, man


def f(x, default=float("nan")):
    try:
        return float(x)
    except (TypeError, ValueError):
        return default


def mbcha(row, pairs, chas):
    """MB per CHA. The pressure is `pairs` physical cores each walking W bytes,
    spread over `chas` home CHAs by the PA->CHA hash."""
    return f(row["host_ws_bytes"]) / (1 << 20) * pairs / chas


def drop_of(row):
    """The comparable drop. Host arms: fraction in the DRAM band. Device arms:
    the legacy hit test, because the device probe's unit is PLD cycles and the
    ns band cuts do not describe it."""
    if row["victim_arm"] == "host" and row["drop_resident"]:
        return f(row["drop_resident"])
    return 1.0 - f(row["probe_hit_rate"])


def crossing(xs, ys, level=0.5):
    """First upward crossing of `level`, linearly interpolated.

    A NaN y is a MISSING rung, not a value: every comparison against it
    is False, so the pair it belongs to is skipped and the scan goes on.
    That is intended -- interpolating across a hole would invent a
    crossing the ladder never measured -- but it does mean a curve with
    holes can only report a crossing two REAL adjacent rungs bracket."""
    for i in range(1, min(len(xs), len(ys))):
        if ys[i - 1] < level <= ys[i]:
            if ys[i] == ys[i - 1]:
                return xs[i]
            t = (level - ys[i - 1]) / (ys[i] - ys[i - 1])
            return xs[i - 1] + t * (xs[i] - xs[i - 1])
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--chas", type=int, default=32,
                    help="home CHAs the pressure spreads over (SNC off: 32)")
    ap.add_argument("--plot", default=None, help="write a PNG here")
    args = ap.parse_args()

    rows, man = load(args.run_dir)
    pairs = int(man.get("pressure_pairs") or man.get("host_physical_cores") or 0)
    if not pairs:
        pairs = int(rows[0]["pressure_pairs"])

    out = []
    def say(s=""):
        print(s)
        out.append(s)

    say(f"run          : {args.run_dir}")
    say(f"pressure     : {pairs} physical cores over {args.chas} CHAs")
    say(f"pressure PA  : {man.get('host_pressure_chunk_bytes')} B contiguous, "
        f"{man.get('host_page_size_bytes')} B pages, "
        f"contiguous_range={man.get('host_contiguous_range')}")
    say(f"prefetchers  : MSR 0x1a4 was {man.get('msr_1a4_before_run')} before; "
        f"disabled_for_run={man.get('no_prefetch')}")
    say(f"bands        : priv {man.get('band_ref_priv_ns')} ns | "
        f"llc {man.get('band_ref_llc_ns')} ns | "
        f"dram {man.get('band_ref_dram_ns')} ns  "
        f"-> cuts {man.get('band_t_pl_ns')} / {man.get('band_t_ld_ns')} ns")
    say(f"CLDEMOTE     : {'LANDS' if man.get('cldemote_lands') else 'DROPPED'}")
    say(f"exposure     : {rows[0]['exposure_s']} s, reps {man.get('reps')}")
    # Schema 5/6 axes. Absent on older runs, where the stream was always the
    # legacy read walk and nothing was prefilled -- say so rather than
    # printing "None", so an old run cannot be mistaken for a configured one.
    say(f"pressure mode: {man.get('pressure_mode', 'read (pre-schema-5 run)')}")
    pf = man.get("prefill_mode", "none (pre-schema-6 run)")
    if pf.startswith("none"):
        say(f"prefill      : {pf}")
    else:
        pb = int(man["prefill_bytes_per_core"])
        say(f"prefill      : {pf}, {pb/(1<<20):.3f} MiB/core "
            f"= {pb/(1<<20)*pairs/args.chas:.3f} MB/CHA over {args.chas} CHAs,"
            f" {man.get('prefill_s')} s before each exposure")
    say()

    # A run carries ONE prefill level by construction, so every section below
    # is free to pool reps.  Check it anyway: if a future sweeper ever writes
    # two levels into one directory the pooling is silent, and every cliff in
    # this file becomes the average of two experiments.
    levels = {(r.get("prefill_mode", ""), r.get("prefill_bytes", ""))
              for r in rows}
    if len(levels) > 1:
        say("*** WARNING: this run directory contains more than one prefill")
        say("*** level: " + "; ".join(sorted(f"{m or '-'}@{b or '-'}"
                                             for m, b in levels)))
        say("*** Every section below POOLS them.  Split the directory, or read")
        say("*** the crossings from plot_sf_shared_structure.py instead.")
        say()

    # ---- the residence census (the construction gate) --------------------
    cpath = os.path.join(args.run_dir, "raw", "census.csv")
    if os.path.exists(cpath):
        with open(cpath) as fh:
            cen = list(csv.DictReader(fh))
        say("RESIDENCE CENSUS — one third-party read per victim; where the CHA")
        say("lookup hit is where the entry lives.")
        say(f"{'variant':10s} {'expected':9s} {'SF_E/ln':>8s} {'SF_S/ln':>8s} "
            f"{'LLC_E/ln':>9s} {'LLC_S/ln':>9s} {'witness':>9s}  verdict")
        agg = {}
        for r in cen:
            agg.setdefault(r["variant"], []).append(r)
        for v, rs in agg.items():
            g = lambda k: st.median([f(r[k]) for r in rs])
            sf, llc = g("sf_e_pl") + g("sf_s_pl"), g("llc_e_pl") + g("llc_s_pl")
            found = ("neither" if sf < 0.25 and llc < 0.25 else
                     "sf" if sf > 2 * llc else "llc" if llc > 2 * sf else "mixed")
            exp = rs[0]["residence_expected"]
            ok = found == ("sf" if exp == "dev" else exp)
            say(f"{v:10s} {exp:9s} {g('sf_e_pl'):8.2f} {g('sf_s_pl'):8.2f} "
                f"{g('llc_e_pl'):9.2f} {g('llc_s_pl'):9.2f} "
                f"{g('witness_med_ns'):6.0f} ns  "
                f"{'PASS' if ok else 'FAIL'} ({found})")
        say()

    # ---- pressure identity ------------------------------------------------
    by_wv = {}
    for r in rows:
        if r["valid"] != "1":
            continue
        by_wv.setdefault((f(r["host_ws_bytes"]), r["variant"]), []).append(r)
    ws = sorted({k[0] for k in by_wv})
    variants = sorted({k[1] for k in by_wv})

    say("PRESSURE per rung — and the identity check.")
    say("SF_EVICTION is the pressure on the structure that tracks host_e/host_m;")
    say("LLC_VICTIMS is the pressure on the one that holds host_llc/host_s2.")
    say("Reading the two curves against the two drop curves is what separates")
    say("'the TD victim died of SF back-invalidation' from 'it died of ordinary")
    say("LLC capacity'.  `spread` is the max-min across variants at that rung,")
    say("over the median: the victim is supposed to be the only moving part, so")
    say("a large spread means no cliff comparison below is valid.")
    say(f"{'MB/CHA':>7s} {'SF_EVICTION':>13s} {'spread':>8s} "
        f"{'LLC_VICTIMS':>13s} {'spread':>8s} {'busiest CHA':>12s} "
        f"{'host GiB/s':>11s}")
    worst = 0.0
    for w in ws:
        sfv, llv, shares, bw = [], [], [], []
        for v in variants:
            rs = by_wv.get((w, v), [])
            if not rs:
                continue
            tot = st.median([f(r["cha_exp_sf_evict"]) for r in rs])
            sfv.append(tot)
            llv.append(st.median([f(r["cha_exp_llc_victims"]) for r in rs]))
            bw.append(st.median([f(r["host_gib_s"]) for r in rs]))
            mx = st.median([f(r["cha_exp_sf_evict_max"]) for r in rs])
            n = f(rs[0]["cha_active_n"])
            if tot > 0 and n > 0:
                shares.append(mx / (tot / n))
        if not sfv:
            continue
        med, medl = st.median(sfv), st.median(llv)
        spread = (max(sfv) - min(sfv)) / med if med else float("nan")
        spreadl = (max(llv) - min(llv)) / medl if medl else float("nan")
        if med > 1e4:
            worst = max(worst, spread)
        x = w / (1 << 20) * pairs / args.chas
        say(f"{x:7.3f} {med:13.3e} {spread*100:7.1f}% {medl:13.3e} "
            f"{spreadl*100:7.1f}% "
            f"{st.median(shares) if shares else float('nan'):11.2f}x "
            f"{st.median(bw) if bw else float('nan'):11.1f}")
    say(f"  worst SF_EVICTION spread above 1e4 evictions: {worst*100:.1f}% "
        f"({'OK' if worst < 0.25 else 'HIGH — read the cliffs with care'})")
    say("  host GiB/s falling off a cliff marks where the pressure walk stops")
    say("  fitting in the 2 MiB L2 — past that point the stream itself starts")
    say("  competing for the LLC, which is a confound for the TD victims only.")
    say()

    # ---- the curves --------------------------------------------------------
    say("DROP CURVES — host arms: fraction of probed lines back in the DRAM")
    say("band (left the on-chip hierarchy). Device arms: 1 - legacy hit rate.")
    say("d0 = the W=0 floor; d' = (d - d0) / (1 - d0) is baseline-corrected.")
    say()
    # MEDIAN across reps, not mean.  One cell in this family can displace the
    # whole 4096-line victim window at once (measured 2026-08-18: host_e at
    # 1.251 MB/CHA read 92.5 % LLC-band in rep 1 and 0.6 % / 1.2 % in reps 2
    # and 3), and a mean over three reps turns one such transient into an
    # apparent 31 % effect.
    curves, floors = {v: [] for v in variants}, {}
    for v in variants:
        rs0 = by_wv.get((0.0, v), [])
        floors[v] = st.median([drop_of(r) for r in rs0]) if rs0 else 0.0
    hdr = f"{'MB/CHA':>7s}  " + "  ".join(f"{v:>9s}" for v in variants)
    say(hdr)
    say(f"{'W=0 floor':>7s}  " + "  ".join(f"{floors[v]*100:8.1f}%"
                                           for v in variants))
    say("-" * len(hdr))
    xs = []
    for w in ws:
        if w == 0.0:
            continue
        x = w / (1 << 20) * pairs / args.chas
        xs.append(x)
        line = f"{x:7.3f}  "
        cells = []
        for v in variants:
            rs = by_wv.get((w, v), [])
            if not rs:
                # PAD, never skip.  curves[v] is indexed against xs by
                # POSITION: a variant with a hole used to get a SHORTER
                # list, and crossing() then paired every y after the
                # hole with the wrong x -- silently moving its cliff.
                curves[v].append(float("nan"))
                cells.append(f"{'':>9s}")
                continue
            d = st.median([drop_of(r) for r in rs])
            d0 = floors[v]
            dc = (d - d0) / (1 - d0) if d0 < 1 else float("nan")
            dc = max(0.0, min(1.0, dc))
            curves[v].append(dc)
            cells.append(f"{dc*100:8.1f}%")
        say(line + "  ".join(cells))
    say()

    # ---- ED -> TD migration ------------------------------------------------
    say("ED->TD MIGRATION — host victims that left the PRIVATE cache but are")
    say("still on-chip, i.e. came back in the LLC latency band.  [Y19] predicts")
    say("exactly this for an ED conflict: the entry migrates ED->TD and the line")
    say("is pushed L2->LLC rather than killed.  host_llc sits at ~1.0 by")
    say("construction and is the positive control for the band cut itself.")
    say(f"{'MB/CHA':>7s}  " + "  ".join(f"{v:>9s}" for v in HOST_VARIANTS))
    for w in ws:
        x = w / (1 << 20) * pairs / args.chas
        cells = []
        for v in HOST_VARIANTS:
            rs = by_wv.get((w, v), [])
            if not rs:
                cells.append(f"{'':>9s}")
                continue
            vals = [f(r["frac_llc"]) for r in rs]
            cells.append(f"{st.median(vals)*100:8.1f}%" +
                         ("*" if max(vals) - min(vals) > 0.5 else " "))
        say(f"{x:7.3f}  " + "  ".join(cells))
    say("  Values are MEDIANS over reps; a trailing * means the reps disagree")
    say("  by more than 50 points at that cell, i.e. a one-off displacement of")
    say("  the whole window rather than a graded effect.  Such a cell is real")
    say("  (probe2 still reads the private reference, so it is not a downclock)")
    say("  but it is a transient, and must not be reported as a capacity trend.")
    say()

    # ---- cliffs ------------------------------------------------------------
    say("50 % CROSSINGS of the baseline-corrected curve (MB/CHA):")
    cross = {}
    for v in variants:
        c = crossing(xs, curves.get(v, []))
        cross[v] = c
        say(f"  {v:10s} {c:.3f}" if c else f"  {v:10s} never reaches 50 %")
    say()

    # ---- the Phase 1 decision ---------------------------------------------
    say("PHASE 1 DECISION (doc/opened_issues/sf_ed_td_discrimination.md §4):")
    ed, td1, td2 = cross.get("host_e"), cross.get("host_llc"), cross.get("host_s2")
    for tag, td in (("host_llc", td1), ("host_s2", td2)):
        if ed and td:
            gap = (td - ed) / ed
            say(f"  {tag} vs host_e: {td:.3f} vs {ed:.3f} = {gap*100:+.1f}%")
            if abs(gap) >= 0.30:
                say("    -> >= 30%: ED/TD IS resolvable with uniform pressure "
                    "here. Proceed to Phase 2.")
            elif abs(gap) < 0.10:
                say("    -> < 10%: the instrument CANNOT resolve ED/TD. "
                    "Residence (R) is dead as an explanation of a 2x effect.")
            else:
                say("    -> between 10% and 30%: report the number, do not "
                    "round it into a verdict.")
        else:
            say(f"  {tag} vs host_e: one of the curves never crosses 50% — "
                "read the table, not a crossing.")
    dev = cross.get("device_s") or cross.get("device_e")
    if dev and ed:
        say(f"  device vs host_e: {dev:.3f} vs {ed:.3f} "
            f"= {(dev-ed)/ed*100:+.1f}%  (the §4.4.2 gap this plan explains)")
        if td1:
            say(f"  device vs host_llc: {dev:.3f} vs {td1:.3f} "
                f"= {(dev-td1)/td1*100:+.1f}%")
    say()

    # ---- crossing vs prefill (this run's row) ---------------------------
    # The shared-structure verdict is the SLOPE of these crossings against the
    # prefill level, which needs several runs; this section emits the row
    # plot_sf_shared_structure.py consumes, and makes a single run readable on
    # its own.  Ways, not MB/CHA, because the hypotheses are stated in ways:
    # one way = 2048 sets x 64 B = 0.125 MB/CHA.
    say("CROSSING vs PREFILL (1 way = 0.125 MB/CHA):")
    pf_mode = man.get("prefill_mode", "none")
    pf_bytes = int(man.get("prefill_bytes_per_core") or 0)
    pf_ways = pf_bytes / (1 << 20) * pairs / args.chas / 0.125
    say(f"  prefill {pf_mode:9s} {pf_ways:6.2f} ways "
        f"({pf_bytes/(1<<20):.3f} MiB/core)")
    say(f"  {'variant':10s} {'MB/CHA':>10s} {'ways':>8s}  per-rep spread")
    reps_seen = sorted({r["rep"] for r in rows if r["valid"] == "1"})
    for v in variants:
        c = cross.get(v)
        if c is None:
            say(f"  {v:10s} {'never':>10s}")
            continue
        # Per-rep crossings, so the slope downstream carries an uncertainty
        # rather than a bare number.  Same curve definition as above, one rep
        # at a time; a rep whose curve never crosses is dropped, not zeroed.
        percross = []
        for rep in reps_seen:
            rys = []
            for w in ws:
                if w == 0.0:
                    continue
                rs = [r for r in by_wv.get((w, v), []) if r["rep"] == rep]
                if not rs:
                    rys.append(float("nan"))
                    continue
                d = st.median([drop_of(r) for r in rs])
                d0 = floors[v]
                rys.append(max(0.0, min(1.0, (d - d0) / (1 - d0)))
                           if d0 < 1 else float("nan"))
            rc = crossing(xs, rys)
            if rc is not None:
                percross.append(rc)
        spread = (f"{min(percross):.3f}..{max(percross):.3f} (n={len(percross)})"
                  if percross else "-")
        say(f"  {v:10s} {c:10.3f} {c/0.125:7.2f}w  {spread}")
    say()

    with open(os.path.join(args.run_dir, "analysis.txt"), "w") as fh:
        fh.write("\n".join(out) + "\n")
    print(f"[written] {os.path.join(args.run_dir, 'analysis.txt')}")

    if args.plot:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        fig, ax = plt.subplots(figsize=(7.0, 4.4))
        style = {
            "host_e":   ("#1f78b4", "o", "host_e  (SF / ED, private E)"),
            "host_m":   ("#a6cee3", "s", "host_m  (SF / ED, private M)"),
            "host_llc": ("#e31a1c", "^", "host_llc (LLC / TD, cldemote)"),
            "host_s2":  ("#fb9a99", "v", "host_s2 (LLC / TD, two sharers)"),
            "device_s": ("#33a02c", "D", "device_s (CXL device, S)"),
            "device_e": ("#b2df8a", "P", "device_e (CXL device, E)"),
        }
        for v in variants:
            c, m, lab = style.get(v, ("#444444", "o", v))
            ax.plot(xs, [y * 100 for y in curves.get(v, [])], marker=m,
                    color=c, label=lab, lw=1.6, ms=5)
        ax.axhline(50, color="#888888", lw=0.8, ls=":")
        ax.axvline(3.0, color="#888888", lw=0.8, ls="--")
        ax.text(3.0, 62, " 3.0 MB/CHA\n (24-way SF,\n  ways arithmetic)",
                fontsize=7.5, color="#666666", va="bottom")
        for v, lab in (("host_llc", "TD cliff"), ("host_e", "ED cliff")):
            c = cross.get(v)
            if c:
                ax.annotate(f"{lab}\n{c:.2f}", xy=(c, 50),
                            xytext=(c, 22 if lab.startswith("TD") else 78),
                            fontsize=7.5, ha="center", color="#333333",
                            arrowprops=dict(arrowstyle="->", lw=0.7,
                                            color="#333333"))
        ax.set_xlabel("host pressure working set (MB per CHA)")
        ax.set_ylabel("victims that left the on-chip hierarchy (%)\n"
                      "baseline-corrected")
        ax.set_ylim(-3, 103)
        ax.grid(alpha=0.3, lw=0.6)
        ax.legend(fontsize=7.5, loc="upper left", framealpha=0.9)
        ax.set_title("ED vs TD: does entry residence change a victim's fate?",
                     fontsize=10)
        fig.tight_layout()
        fig.savefig(args.plot, dpi=160)
        print(f"[written] {args.plot}")


if __name__ == "__main__":
    sys.exit(main())
