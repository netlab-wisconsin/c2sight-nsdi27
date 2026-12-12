#!/usr/bin/env python3
"""Freeze fig A11's inputs from log/rsf_congruent_geometry/ into ./data/.

The plot script reads ONLY ./data/. This is the reduction step, and it is
deliberately dumb: it selects rows and copies columns, it does not fit, average
or reinterpret anything. Run it once when a new campaign lands, then never
again -- the frozen CSVs are what the figure is reproducible against.

Usage:  python3 extract_a11.py [<run-dir-glob>]
        default glob: log/rsf_congruent_geometry/*_20260822_203004
"""
import csv
import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
DATA = os.path.join(HERE, "data")

COLS = ["arm", "class", "pass", "victim_id", "victim_pa", "victim_cha",
        "victim_set", "K", "reps", "evict_pct", "z", "sf_ev_s0", "gate"]


def rows_of(pattern):
    out = []
    for d in sorted(glob.glob(os.path.join(ROOT, pattern))):
        f = os.path.join(d, "csv", "rsf_geom_summary.csv")
        if not os.path.exists(f):
            continue
        with open(f, newline="") as fh:
            out += list(csv.DictReader(fh))
    return out


def write(name, rows):
    with open(os.path.join(DATA, name), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS, extrasaction="ignore")
        w.writeheader()
        for r in sorted(rows, key=lambda r: (r["arm"], r["class"], r["pass"],
                                             r["victim_id"], int(r["K"]))):
            w.writerow(r)
    print("%-24s %3d rows" % (name, len(rows)))


def main():
    pat = sys.argv[1] if len(sys.argv) > 1 \
        else "log/rsf_congruent_geometry/*_20260822_203004"
    os.makedirs(DATA, exist_ok=True)
    rows = rows_of(pat)
    if not rows:
        sys.exit("no rsf_geom_summary.csv under %s" % pat)

    # The plotted series: the congruent (CS) ladder on the main arm, all
    # victims and both A/B/A passes kept as SEPARATE rows -- where they overlap
    # they ARE the replication, exactly as a10 treats its two runs.
    write("cs_ladder_hdm_remote.csv",
          [r for r in rows if r["arm"] == "hdm_remote" and r["class"] == "CS"])
    # The control that carries the whole attribution: same victim PA, same
    # congruent fill, holder moved to the home socket.
    write("cs_ladder_hdm_local.csv",
          [r for r in rows if r["arm"] == "hdm_local" and r["class"] == "CS"])
    write("cs_ladder_dram_remote.csv",
          [r for r in rows if r["arm"] == "dram_remote" and r["class"] == "CS"])
    # Not drawn; the caption's class-separation numbers are quoted from it.
    write("all_classes.csv", rows)


if __name__ == "__main__":
    main()
