#!/usr/bin/env python3
"""summarize_gdir.py -- the per-panel tables the results README quotes.

Reads the tidy table reduce_gdir.py writes and prints, per (row, press_mode,
press_op): the rung ladder with the median-of-reps p50, the sample-level IQR,
the coverage, and the PROBE's own DRAM traffic.

THE ONE DERIVED NUMBER THAT CARRIES THE MECHANISM CLAIM is probe_cas_per_hop.
The iMC counter is socket-wide and cannot separate the probe from the pressure
on its own; the pressure's line count is known and every one of its touches is
a cold miss (gate G6 measures that: imc_cas_rd per pressure line is 0.996-1.00
in `unrel`), so subtracting it leaves the probe's own read CAS per hop.  A fall
in that number is the direct measurement of ds §9.1 -- the access stopped being
a GDir access.

Usage:
  python3 python/experiments/gdir_bw_lat/summarize_gdir.py \
      --tidy log/gdir_bw_lat/tidy_gdir.csv
"""
import argparse
import csv
import statistics as st
from collections import defaultdict


def covered_line_cost(p50, p0, cover):
    """The cost of a COVERED line, inverted from the two-population mixture.

    Each probe sample is the mean of --hops (512) dependent loads, so a per-line
    mixture cannot show up as bimodality -- it shows up as a shifted mean, and
    that is exactly what the sample histograms show (see the results README's
    blind spot on hops).  So invert it:

        p50 = cover * x + (1 - cover) * p0   =>   x = (p50 - (1-c)*p0) / c

    TWO ASSUMPTIONS, both cheap to defend on this data.  (1) The uncovered
    lines still cost what they cost with no pressure at all: the `shared`
    ladder tops out at 0.55 GiB/s, where the salvaged `unrel` curve says the
    added load is worth ~0.2 ns.  (2) There are two populations and not a
    gradient.  Reported as an EFFECTIVE cost for that reason -- if the second
    assumption fails, x is the mean over whatever the covered population
    really is, which is still the quantity the curve is made of.
    """
    if not cover or cover <= 0.0 or p50 is None or p0 is None:
        return None
    return (p50 - (1.0 - cover) * p0) / cover


def med(rows, key):
    vals = []
    for r in rows:
        try:
            vals.append(float(r[key]))
        except (TypeError, ValueError, KeyError):
            pass
    return st.median(vals) if vals else None


def fmt(v, w=7, p=2):
    return ("%*.*f" % (w, p, v)) if v is not None else " " * (w - 1) + "-"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tidy", default="log/gdir_bw_lat/tidy_gdir.csv")
    ap.add_argument("--only", default="", help="substring filter on the row name")
    a = ap.parse_args()

    rows = [r for r in csv.DictReader(open(a.tidy)) if r["valid"] == "1"]
    groups = defaultdict(lambda: defaultdict(list))
    for r in rows:
        if a.only and a.only not in r["row"]:
            continue
        key = (r["row"], r["panel"], r["press_mode"], r["press_op"], r["hint"])
        groups[key][r["press_target_gib_s"]].append(r)

    for key in sorted(groups):
        row, panel, mode, op, hint = key
        print("\n== %s (%s) %s_%s%s" % (row, panel, mode, op,
                                        ("  hint=" + hint) if hint else ""))
        print("   target   achieved   cover   p50_ns   p25_ns   p75_ns"
              "   solo_ns  delta_ns  probe_cas/hop  covered_ns  live_MiB")
        rungs = sorted(groups[key], key=lambda x: float(x) if x else -1)
        p_zero = med(groups[key][rungs[0]], "co_p50_ns") if rungs else None
        wa_blocks = 2.0            # --wa-blocks on every gdir campaign run
        best = None
        for t in rungs:
            g = groups[key][t]
            p50 = med(g, "co_p50_ns")
            cov = med(g, "press_cover")
            x = covered_line_cost(p50, p_zero, cov)
            # The pressure's LIVE footprint: the bytes it has touched but the
            # probe has not yet reached.  cover x Wa blocks x 2 MiB.
            live = cov * wa_blocks * 2.0 if cov else None
            line = "  %7s %10s %7s %8s %8s %8s %9s %9s %10s %11s %9s" % (
                t or "-", fmt(med(g, "press_achieved_gib_s"), 8, 4),
                fmt(cov, 6, 3), fmt(p50), fmt(med(g, "co_p25_ns")),
                fmt(med(g, "co_p75_ns")), fmt(med(g, "solo_p50_ns"), 8),
                fmt(med(g, "delta_p50_ns"), 8),
                fmt(med(g, "probe_cas_per_hop"), 9, 3),
                fmt(x, 10, 1), fmt(live, 8, 2))
            print(line)
            if p50 is not None and (best is None or p50 < best[1]):
                best = (t, p50, med(g, "press_cover"))
        if best and len(rungs) > 2:
            z = groups[key][rungs[0]]
            p0 = med(z, "co_p50_ns")
            if p0:
                print("   minimum: %.2f ns at cover %.3f (rung %s), "
                      "%.2f ns below the zero-pressure cell (%.1f %%)"
                      % (best[1], best[2] or 0.0, best[0], p0 - best[1],
                         100.0 * (p0 - best[1]) / p0))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
