#!/usr/bin/env python3
"""add_tor_res_delta.py - append the TOR-residency witness column to the frozen
data/summary_sfb.csv.

WHY IT IS A SEPARATE SCRIPT AND NOT PART OF extract_sfb.py (2026-09-02, figures
work order F6).  The column is DERIVED -- `chaX_occ_per_ins` (uncore cycles)
divided by the pinned uncore clock, minus the same curve's own rung-0 value --
so it adds no measurement and reads no log/ directory.  Running the real
extractor to get it would re-reduce every run behind the figure for the sake of
one arithmetic column, and would need those runs on disk.  This script rewrites
only that column, in place, and is idempotent: run it twice and nothing moves.

FOLD IT INTO extract_sfb.py ON THE NEXT RE-FREEZE.  Until then a re-extract
drops the column and this script must be re-run.

WHAT THE COLUMN IS, AND THE TRAP IT CARRIES.  `chaX_occ_per_ins` is
TOR_OCCUPANCY / TOR_INSERTS over the window at the probe's home CHA: the
average over EVERY request that CHA accepted, which at the top rung is ~400 M/s
of pressure against ~6 M/s of probe.  It is a CLASS AVERAGE, not the probe's
own TOR entry, and on the `lookup` column it moves the WRONG WAY -- see
log.md 2026-09-02.  Do not quote it as "the probe waited X ns".

Usage:  python3 add_tor_res_delta.py [--csv data/summary_sfb.csv]
"""
import argparse
import csv
import pathlib

HERE = pathlib.Path(__file__).resolve().parent
COL = "tor_res_delta_ns"
SRC = "chaX_occ_per_ins"
#: 0x17 = 23 x 100 MHz.  home_interf_probe.c calls plat_uncore_pin_all(0x17)
#: and records only `uncore_pinned: true`, so the ratio comes from the pin code
#: (src/platform/plat_pmon_cha.c UNCORE_RATIO_MSR; the header says
#: "0x17 = 2.3 GHz"), not from the manifest.  Same constant as plot_sfb.py.
UNCORE_GHZ = 2.3
#: what makes two rows the same CURVE.  Everything the figure keys a line on,
#: plus the filters select_rows() applies -- if two rows differ in any of
#: these they are different lines and must not share a rung-0 anchor.
KEY = ("row", "press_sf", "victim_owner", "press_release", "cha_rel",
       "same_set_k", "press_site", "campaign_kind", "press_ncpu",
       "press_hint", "arena_lines", "arena_band_k", "ring_lines", "mix_ratio")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv", default=str(HERE / "data" / "summary_sfb.csv"))
    a = ap.parse_args()
    path = pathlib.Path(a.csv)
    with open(path, newline="") as fh:
        rd = csv.DictReader(fh)
        cols = list(rd.fieldnames)
        rows = list(rd)
    missing = [c for c in KEY + (SRC, "rung") if c not in cols]
    if missing:
        raise SystemExit(f"{path}: missing column(s) {missing}")

    base = {}
    for r in rows:
        if int(r["rung"]) == 0 and r[SRC] not in ("", None):
            base[tuple(r[k] for k in KEY)] = float(r[SRC]) / UNCORE_GHZ
    n = 0
    for r in rows:
        b = base.get(tuple(r[k] for k in KEY))
        if b is None or r[SRC] in ("", None):
            r[COL] = ""            # never a 0 standing in for a missing value
            continue
        r[COL] = "%.2f" % (float(r[SRC]) / UNCORE_GHZ - b)
        n += 1
    if COL not in cols:
        cols.append(COL)
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=cols)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    print(f"{path.name}: {COL} written on {n} of {len(rows)} rows "
          f"({len(base)} curves anchored)")


if __name__ == "__main__":
    main()
