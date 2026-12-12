#!/usr/bin/env python3
"""Analyze one sf_evict_ack run: is the SF back-invalidation on the inserter's
critical path?

Design spec: doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md (v2).
Results doc:  doc/closed_issues/sf_evict_ack/README.md.

Reads only result.csv and manifest.json from a run directory and writes
analysis/ next to them.  It never touches hardware and never re-runs anything,
so it can be pointed at an old run.

The three tables it produces, and why each exists:

  outcome mix    p_none / p_fill / p_insert against the fill size N.  This is
                 the run's own positive control: at N below the way count
                 nothing evicts X, at exactly one below it the TIMED LOAD
                 evicts X, and above it the fill has already evicted X before
                 the timed load runs.  A run without that step measured
                 nothing, whatever its d_ack says.

  d_ack          median(lat_ins | device row, the timed load evicted X)
                 minus median(lat_ins | none row, SAME N).  The rows are
                 interleaved trial by trial, so the two populations are
                 contemporaneous and machine drift cancels.  Reported with a
                 bootstrap 95 % CI, because the whole question is whether a
                 few-hundred-ns effect is present or absent and a point
                 estimate cannot answer that.

  TOR witness    TOR_OCCUPANCY.IA at cha_X over the same window.  This is the
                 only thing that separates H0 from H2: if the CHA waits for
                 the response but hands the data to the core first, the core
                 sees nothing and the TOR entry lives longer.  It is counted
                 in UNCORE cycles, so the manifest's pinned uncore ratio is
                 what makes it a time.

Latency statistics are median + p25/p75 throughout, never mean +/- sd: the TSC
tail on this box is heavy and an interrupt in one trial moves a mean.
"""

import argparse
import csv
import json
import os
import random
import statistics as st
import sys

ROWS_DEV = ("dev_e", "dev_m")


def load(run_dir):
    with open(os.path.join(run_dir, "result.csv")) as f:
        rows = list(csv.DictReader(f))
    man = {}
    mp = os.path.join(run_dir, "manifest.json")
    if os.path.exists(mp):
        with open(mp) as f:
            man = json.load(f)
    return rows, man


def sel(rows, row, n, ev=None, col="lat_ins_ns", gate_ok=True):
    """Trials of one (row, fill N), optionally one outcome class.

    gate_ok drops the trials whose A6 bit is clear -- an interrupt landed in
    the timed load and that sample is not a latency.
    """
    out = []
    for r in rows:
        if r["row"] != row or int(r["fill_n"]) != n:
            continue
        if ev is not None and r["evicted_by"] != ev:
            continue
        if gate_ok and not (int(r["gate_flags"]) & 256):   # SFA_A6
            continue
        out.append(float(r[col]))
    return out


def band(v):
    v = sorted(v)
    if len(v) < 4:
        return (st.median(v) if v else float("nan"), float("nan"), float("nan"), len(v))
    q = st.quantiles(v, n=4)
    return st.median(v), q[0], q[2], len(v)


def boot_ci(a, b, iters=4000, seed=1):
    """Bootstrap CI on the difference of medians."""
    if len(a) < 8 or len(b) < 8:
        return float("nan"), float("nan"), float("nan")
    rnd = random.Random(seed)
    d = [st.median(rnd.choices(a, k=len(a))) - st.median(rnd.choices(b, k=len(b)))
         for _ in range(iters)]
    d.sort()
    lo = d[int(0.025 * iters)]
    hi = d[int(0.975 * iters) - 1]
    return st.median(a) - st.median(b), lo, hi


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--iters", type=int, default=4000)
    a = ap.parse_args()

    rows, man = load(a.run_dir)
    if not rows:
        print("no trials in result.csv", file=sys.stderr)
        return 2
    Ns = sorted({int(r["fill_n"]) for r in rows})
    present = [r for r in ("none",) + ROWS_DEV if any(x["row"] == r for x in rows)]
    ratio = man.get("uncore_ratio_pinned", 0)
    ns_per_cyc = (1.0 / (ratio * 0.1)) if ratio else 0.0

    out_dir = os.path.join(a.run_dir, "analysis")
    os.makedirs(out_dir, exist_ok=True)
    L = []

    def say(s=""):
        print(s)
        L.append(s)

    say(f"sf_evict_ack analysis of {a.run_dir}")
    say(f"  cha_X {man.get('cha_X')}  set_X {man.get('set_X')}  pool {man.get('pool_n')}"
        f"  helpers {man.get('helper_cpus_resolved')}  probe cpu {man.get('probe-cpu')}")
    say(f"  oracle window {man.get('oracle-wait-us')} us/segment ; uncore pinned to "
        f"{ratio} ({ratio * 0.1:.1f} GHz)" if ratio else
        f"  oracle window {man.get('oracle-wait-us')} us/segment ; uncore NOT pinned "
        f"-- TOR cycles are not convertible to ns")
    say()

    # ---- 1. the outcome mix: the run's own positive control ---------------
    say("== 1. outcome mix -- did the ladder do what a capacity ladder must? ==")
    say(f"{'row':6s} {'N':>3s} {'n':>6s} {'p_none':>8s} {'p_fill':>8s} {'p_insert':>9s}"
        f" {'SF_EVICTION@cha_X, insert seg':>32s}")
    mix = {}
    for row in [r for r in present if r in ROWS_DEV]:
        for n in Ns:
            q = [r for r in rows if r["row"] == row and int(r["fill_n"]) == n]
            if not q:
                continue
            k = len(q)
            ev = [r["evicted_by"] for r in q]
            sfev = [int(r["n_evict_ins"]) for r in q]
            mix[(row, n)] = (ev.count("none") / k, ev.count("fill") / k,
                             ev.count("insert") / k)
            say(f"{row:6s} {n:3d} {k:6d} {ev.count('none')/k:8.3f} {ev.count('fill')/k:8.3f}"
                f" {ev.count('insert')/k:9.3f} {sum(sfev)/k:32.2f}")
    say()
    step = [n for n in Ns
            if all(mix.get((r, n), (0, 0, 0))[2] >= 0.5 for r in present if r in ROWS_DEV)]
    say(f"  A4 (a step exists): {'PASS' if step else 'FAIL'}"
        + (f" -- the timed load is the evictor at N = {step}" if step else ""))
    say()

    # ---- 2. lat_ins by class ---------------------------------------------
    say("== 2. lat_ins, median [p25, p75] (n) ==")
    hdr = f"{'N':>3s}" + "".join(f"{c:>26s}" for c in
                                 ("none row", "dev_e insert", "dev_e no-evict",
                                  "dev_m insert", "dev_m no-evict"))
    say(hdr)
    for n in Ns:
        cells = []
        for row, ev in (("none", None), ("dev_e", "insert"), ("dev_e", "none"),
                        ("dev_m", "insert"), ("dev_m", "none")):
            if row not in present:
                cells.append("-")
                continue
            v = sel(rows, row, n, ev)
            m, lo, hi, k = band(v)
            cells.append(f"{m:6.1f} [{lo:.0f},{hi:.0f}] ({k})" if k >= 8
                         else (f"n={k}" if k else "-"))
        say(f"{n:3d}" + "".join(f"{c:>26s}" for c in cells))
    say()

    # ---- 3. d_ack --------------------------------------------------------
    say("== 3. d_ack = median(device row, timed load evicted X) - median(none row, same N) ==")
    say("   The rows are interleaved trial by trial, so drift is common mode.")
    rowsout = []
    for row in [r for r in present if r in ROWS_DEV]:
        for n in Ns:
            ins = sel(rows, row, n, "insert")
            ctl = sel(rows, "none", n)
            if len(ins) < 30:
                continue
            d, lo, hi = boot_ci(ins, ctl, a.iters)
            say(f"  {row} N={n:2d}: d_ack = {d:+6.2f} ns   95% CI [{lo:+.2f}, {hi:+.2f}]"
                f"   (insert n={len(ins)} p50={st.median(ins):.1f} |"
                f" control n={len(ctl)} p50={st.median(ctl):.1f})")
            rowsout.append((row, n, "d_ack_ns", d, lo, hi, len(ins), len(ctl)))
    say()
    say("== 3b. d_ack_within = same row, same N: evicting trials - non-evicting trials ==")
    for row in [r for r in present if r in ROWS_DEV]:
        for n in Ns:
            aa, bb = sel(rows, row, n, "insert"), sel(rows, row, n, "none")
            if len(aa) < 20 or len(bb) < 20:
                continue
            d, lo, hi = boot_ci(aa, bb, a.iters)
            say(f"  {row} N={n:2d}: {d:+6.2f} ns  95% CI [{lo:+.2f}, {hi:+.2f}]"
                f"  (n={len(aa)} vs {len(bb)})")
            rowsout.append((row, n, "d_ack_within_ns", d, lo, hi, len(aa), len(bb)))
    say()

    # ---- 4. the H2 witness ----------------------------------------------
    say("== 4. H2 witness: TOR_OCCUPANCY.IA @ cha_X over the fill+insert window ==")
    say("   A CHA that waits for the response OFF the critical path shows nothing in")
    say("   d_ack and a longer TOR residency here. The no-eviction rows are the control.")
    for row in [r for r in present if r in ROWS_DEV]:
        for n in Ns:
            for ev, tag in (("insert", "evicting"), ("none", "no-evict")):
                aa = sel(rows, row, n, ev, "tor_occ_ia")
                bb = sel(rows, "none", n, None, "tor_occ_ia")
                if len(aa) < 30:
                    continue
                d, lo, hi = boot_ci(aa, bb, a.iters)
                extra = (f"  = {d*ns_per_cyc:+7.1f} ns [{lo*ns_per_cyc:+.0f},"
                         f"{hi*ns_per_cyc:+.0f}]") if ns_per_cyc else ""
                say(f"  {row} N={n:2d} {tag:9s} - none row: {d:+8.0f} cyc"
                    f" [{lo:+.0f},{hi:+.0f}]{extra}   (n={len(aa)})")
                rowsout.append((row, n, f"tor_occ_{tag}_cyc", d, lo, hi, len(aa), len(bb)))
    say()

    # ---- 5. gates --------------------------------------------------------
    say("== 5. gates ==")
    bits = (("A1 insert really missed", 8), ("A2 oracle pair legal", 16),
            ("A3 machine quiet", 32), ("A6 not an outlier", 256),
            ("A7 fill still resident", 512))
    for name, bit in bits:
        ok = sum(1 for r in rows if int(r["gate_flags"]) & bit)
        say(f"  {name:26s}: {ok}/{len(rows)} = {100.0*ok/len(rows):.1f}%")
    say("  NOTE on A7: its cut comes from the probe core's own hot/llc ruler and")
    say("  separates L1 from L2, not private from shared, so a low A7 pass rate does")
    say("  NOT mean the fill failed. The outcome mix in table 1 is the fill's real")
    say("  control: p_fill = 1 at N above the way count is only possible with a")
    say("  resident fill.")

    with open(os.path.join(out_dir, "summary.txt"), "w") as f:
        f.write("\n".join(L) + "\n")
    with open(os.path.join(out_dir, "d_ack.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["row", "fill_n", "metric", "value", "ci_lo", "ci_hi", "n_a", "n_b"])
        for r in rowsout:
            w.writerow(r)
    print(f"\nwrote {out_dir}/summary.txt and {out_dir}/d_ack.csv")
    return 0


if __name__ == "__main__":
    sys.exit(main())
