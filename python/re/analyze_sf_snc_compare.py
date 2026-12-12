#!/usr/bin/env python3
"""analyze_sf_snc_compare.py — read one run of scripts/run_sf_snc_compare.sh
and print it in the ONE normalization that makes two rigs (or two BIOS states)
comparable: per-CHA touched footprint against per-CHA per-rep SF_EVICTION.

Why this normalization and not the raw ladder: the e-only probe's x axis is an
AGGREGATE footprint over 31 helpers, but the snoop filter is per CHA, and how
many CHAs carry one NUMA node's addresses is a BIOS question (SNC on -> 16,
SNC off -> 32, both measured).  Comparing raw aggregates across BIOS states is
therefore meaningless; comparing MB/CHA is the apples-to-apples axis.

The hot-CHA count is MEASURED from the run's own cha-dist arm, never assumed —
that is the whole point of shipping the two arms together.

Usage:
    python3 python/re/analyze_sf_snc_compare.py <run-dir>

<run-dir> is the directory that holds e_only/ and (optionally) cha_dist/.
"""
import csv
import json
import os
import sys


def read_csv(path):
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def hot_cha(cha_dir):
    """How many CHAs carry this node's addresses, from LLC_LOOKUP.SF_E.

    A CHA counts as hot if it sees more than 30 % of the mean; the measured
    distributions are uniform to a few per cent inside the hot set and exactly
    zero outside it, so the threshold is not delicate.
    """
    csvs = []
    d = os.path.join(cha_dir, "csv")
    if os.path.isdir(d):
        csvs = [os.path.join(d, f) for f in os.listdir(d) if f.endswith(".csv")]
    if not csvs:
        return None, None
    rows = read_csv(csvs[0])
    if not rows or "cha" not in rows[0]:
        return None, None
    ev = "LLC_LOOKUP.SF_E"
    Ns = sorted({float(r["N_E_MiB"]) for r in rows})
    if not Ns:
        return None, None
    top = Ns[-1]
    per = {}
    for r in rows:
        if r.get("event") != ev or abs(float(r["N_E_MiB"]) - top) > 1e-9:
            continue
        per[int(r["cha"])] = per.get(int(r["cha"]), 0) + int(r["delta"])
    if not per:
        return None, None
    mean = sum(per.values()) / len(per)
    hot = sorted(c for c, v in per.items() if v > 0.30 * mean)
    return len(hot), hot


def crossing(rows, pct):
    rows = sorted(rows, key=lambda r: float(r["N_E_MiB"]))
    for a, b in zip(rows[:-1], rows[1:]):
        ya = float(a["private_victim_drop_pct"])
        yb = float(b["private_victim_drop_pct"])
        if ya < pct <= yb:
            xa, xb = float(a["N_E_MiB"]), float(b["N_E_MiB"])
            return xa + (pct - ya) / (yb - ya) * (xb - xa)
    return None


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    run = sys.argv[1]

    e_dir = os.path.join(run, "e_only")
    e_csv = os.path.join(e_dir, "csv", "sf_e_only_capacity.csv")
    if not os.path.isfile(e_csv):
        sys.exit("no %s — did the e-only arm run?" % e_csv)
    rows = read_csv(e_csv)

    man = {}
    mp = os.path.join(e_dir, "manifest.json")
    if os.path.isfile(mp):
        man = json.load(open(mp))

    ncha, hot = hot_cha(os.path.join(run, "cha_dist"))
    if ncha is None:
        nodes = man.get("topology", "")
        ncha = 16 if "4 NUMA" in nodes else 32
        src = "ASSUMED from topology (cha-dist arm missing)"
    else:
        src = "MEASURED from the cha-dist arm"

    reps = int(man.get("reps", 5) or 5)
    nhelp = int(man.get("n_helpers", 31) or 31)

    print("=" * 72)
    print("host      %s" % man.get("hostname", "?"))
    print("topology  %s" % man.get("topology", "?"))
    print("node      %s   socket %s   helpers %d   reps %d"
          % (man.get("node"), man.get("socket"), nhelp, reps))
    print("hot CHAs  %d   (%s)" % (ncha, src))
    if hot:
        print("          ids %s" % (hot if len(hot) <= 34 else "%d..%d" % (hot[0], hot[-1])))
    print("=" * 72)

    print("\n-- victim drop crossings, per arm (aggregate MiB) --")
    for arm in sorted({r["ctrl"] for r in rows}):
        v = [r for r in rows if r["ctrl"] == arm]
        mx = max(float(r["private_victim_drop_pct"]) for r in v)
        c50, c90 = crossing(v, 50), crossing(v, 90)
        fmt = lambda x: ("%.2f" % x) if x else "none"
        print("   %-12s max drop %6.2f %%   50%% %8s   90%% %8s"
              % (arm, mx, fmt(c50), fmt(c90)))

    main_rows = sorted((r for r in rows if r["ctrl"] == "none"),
                       key=lambda r: float(r["N_E_MiB"]))
    print("\n-- THE COMPARABLE TABLE: per-CHA touched vs per-CHA per-rep SF_EVICTION --")
    print("   %9s %9s %9s %9s %12s"
          % ("N_E MiB", "MB/CHA", "resident", "drop %", "SFev/CHA/rep"))
    L2_MB = 2.0
    for r in main_rows:
        N = float(r["N_E_MiB"])
        # a helper cannot hold more than its own L2, so the socket's RESIDENT
        # private-E footprint saturates even when the ladder keeps going
        resident = nhelp * min(N / nhelp, L2_MB) if nhelp else float("nan")
        print("   %9.1f %9.2f %9.1f %9.2f %12.1f"
              % (N, N / ncha, resident,
                 float(r["private_victim_drop_pct"]),
                 float(r["sf_evictions"]) / ncha / reps))

    c50 = crossing([r for r in rows if r["ctrl"] == "none"], 50)
    print("\n-- verdict --")
    if c50:
        print("   CLIFF at %.1f MiB aggregate = %.2f MB/CHA" % (c50, c50 / ncha))
    else:
        print("   NO CLIFF anywhere on this ladder (max touched %.2f MB/CHA)"
              % (max(float(r["N_E_MiB"]) for r in main_rows) / ncha))
    print("   Compare this MB/CHA number, and the SFev/CHA/rep column, against")
    print("   the other rig / the other BIOS state. Raw aggregate MiB is NOT")
    print("   comparable across an SNC change.")


if __name__ == "__main__":
    main()
