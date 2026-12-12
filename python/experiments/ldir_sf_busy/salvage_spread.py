#!/usr/bin/env python3
"""
salvage_spread -- turn an ldir_bw_lat `unrel` run into the ldir_sf_busy
`spread` reference line, as a READ-ONLY re-reduction of the old directories.

Design doc (the methodology authority):
  doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md
    §2   `cha_rel = spread` is defined as "the pressure scattered over all 32
         CHAs, i.e. exactly what ldir_bw_lat already measured"
    §4.0 `spread` is SALVAGED, never re-run: only `diff` / `same` / `same_set`
         go on the machine
    §10 item 11  the salvaged curve is OLD DATA and the rung-0 alignment
         decides whether it may be drawn at all
  Figure: doc/writing/plots/mod_sf/bwlat/ (the grey dash-dot line on the
  fwd.home intraC panel).

WHY THIS IS LEGITIMATE, and where it stops being so.  An ldir_bw_lat
`unrel` cell and an sfb `spread` cell are the same construction: the same
probe, the same holder, the same pair pool, pressure on its own disjoint
addresses.  The ONE difference is that ldir_bw_lat let the PA->CHA hash
scatter those addresses, which is precisely what `spread` means.  So the
curve does not need machine time.

WHAT IT IS NOT.  It is not a cell of this experiment's matrix and it carries
none of this experiment's counters: `spread` was measured before CHA X
existed as a concept, so every per-CHA column (chaX_*, chaY_*, the reject
reasons, sf_evict_per_s) is EMPTY here, and pmon_pass is empty too.  A
`spread` row can answer "what did the probe cost" and nothing else.

THE RUNG-0 ALIGNMENT IS THE GATE (ds §10 item 11).  The salvaged run was
taken on another day, at another uncore setting, possibly with another
holder count.  If its rung-0 co_p50 disagrees with the new run's by more than
--tol (default 3 %), the two curves are not on one y axis and the salvage is
REFUSED -- the row is re-run whole instead.  Pass --new <sfb-run-dir> to have
that checked; without it the tool writes the rows and says loudly that
nothing verified them.

WHAT IS WRITTEN.  One directory, `<dst>/<row>__fwd_home_spread`, with:
  result.csv     schema 4, one row per accepted cell, cha_rel = "spread"
  manifest.json  the SOURCE manifest verbatim, plus salvaged_from (absolute
                 path), salvage_rule, schema_version = 4, cha_rel = "spread"
  report.txt     one line per source cell: accepted, or rejected with a reason
raw_data/ is NOT copied: extract_sfb.py follows `salvaged_from` back to the
source run for the sample-level quartiles, so the samples stay in one place
and the source directory is never written.

Usage:
  python3 salvage_spread.py --dst log/ldir_sf_busy/<campaign> \\
      [--new log/ldir_sf_busy/<campaign>/sfb_intraC__fwd_home] \\
      [--tol 0.03] <ldir_bw_lat-run-dir> ...
"""

import argparse
import csv
import json
import os
import re
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
SFB_H = os.path.join(REPO, "src", "experiments", "home_interference", "hi_sfb.h")

# ldir_bw_lat row -> the sfb row whose panel the salvaged line belongs on.
ROW_MAP = {"ldir_intraC": "sfb_intraC", "ldir_interC": "sfb_interC"}

# The gates a source cell must NOT have tripped.  G1 (0x200) means the probe
# was not reading another core's L2 -- the cell measured something else
# entirely -- and G2 (0x400) means the holder was late, so some of the probe's
# reads found a line nobody held.
REJECT_BITS = 0x200 | 0x400


def schema4_columns():
    """The frozen schema-4 column list, read from the C header so the two
    cannot drift apart.  A hard-coded copy here would be a second definition
    of a frozen schema, which is the thing hi_sfb.h exists to prevent."""
    src = open(SFB_H).read()
    m = re.search(r"#define HI_CSV4_HEADER \\\n(.*?)\n\n", src, re.S)
    if not m:
        raise SystemExit(f"cannot find HI_CSV4_HEADER in {SFB_H}")
    lit = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
    return lit.replace("\\n", "").split(",")


def rung0_median(rows, col="co_p50_ns"):
    vals = []
    for r in rows:
        try:
            if float(r.get("press_target_gib_s", "nan")) == 0.0:
                vals.append(float(r[col]))
        except (TypeError, ValueError):
            pass
    return statistics.median(vals) if vals else None


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--dst", required=True)
    ap.add_argument("--new", default=None,
                    help="an sfb run of the same row, to align rung 0 against")
    ap.add_argument("--tol", type=float, default=0.03)
    ap.add_argument("src", nargs="+")
    a = ap.parse_args(argv[1:])

    cols = schema4_columns()
    new_base = None
    if a.new:
        with open(os.path.join(a.new, "result.csv"), newline="") as f:
            new_base = rung0_median(list(csv.DictReader(f)))
        if new_base is None:
            raise SystemExit(f"{a.new}: no rung-0 cell to align against")

    rc = 0
    for src in a.src:
        with open(os.path.join(src, "result.csv"), newline="") as f:
            srows = list(csv.DictReader(f))
        if not srows:
            print(f"{src}: empty")
            rc = 1
            continue
        if srows[0].get("schema_version") != "3":
            print(f"{src}: schema {srows[0].get('schema_version')}, not 3 -- "
                  f"`spread` is salvaged from an ldir_bw_lat run")
            rc = 1
            continue
        srow = srows[0]["row"]
        if srow not in ROW_MAP:
            print(f"{src}: row {srow} has no sfb panel to belong to")
            rc = 1
            continue

        accepted, notes = [], []
        for r in srows:
            if r.get("press_mode") != "unrel":
                notes.append(f"cell {r['cell_seq']}: press_mode="
                             f"{r.get('press_mode')} -- `spread` is the unrel "
                             f"construction only")
                continue
            if int(r.get("gate_flags") or 0) & REJECT_BITS:
                notes.append(f"cell {r['cell_seq']}: gate 0x"
                             f"{int(r['gate_flags']):x} (G1/G2) -- the probe "
                             f"was not measuring a forward it could trust")
                continue
            accepted.append(r)
        if not accepted:
            print(f"{src}: no cell survived the salvage rule")
            rc = 1
            continue

        base = rung0_median(accepted)
        if new_base is not None and base is not None:
            drift = abs(base - new_base) / new_base
            if drift > a.tol:
                print(f"REFUSED {src}: its rung-0 p50 is {base:.1f} ns against "
                      f"the new run's {new_base:.1f} ns ({drift*100:.1f} % "
                      f"apart, tol {a.tol*100:.0f} %).  The two curves are not "
                      f"on one y axis -- ds §10 item 11 says re-run the row "
                      f"instead of drawing them together.")
                rc = 1
                continue
            notes.append(f"rung-0 alignment: salvaged {base:.1f} ns vs new "
                         f"{new_base:.1f} ns ({drift*100:.2f} %, tol "
                         f"{a.tol*100:.0f} %)")
        elif new_base is None:
            notes.append("NOTHING VERIFIED THIS CURVE: --new was not given, so "
                         "the rung-0 alignment (ds §10 item 11) was not "
                         "checked.  Do not draw it beside a new run until it "
                         "has been.")

        out = os.path.join(a.dst, f"{ROW_MAP[srow]}__fwd_home_spread")
        os.makedirs(out, exist_ok=True)
        with open(os.path.join(out, "result.csv"), "w", newline="") as f:
            f.write(",".join(cols) + "\n")
            for r in accepted:
                d = dict.fromkeys(cols, "")
                for c in cols:
                    if c in r:
                        d[c] = r[c]
                d["schema_version"] = "4"
                d["row"] = ROW_MAP[srow]
                d["press_sf"] = "fwd"
                d["press_owner"] = "home"
                d["cha_rel"] = "spread"
                # Every per-CHA column stays EMPTY: this run predates CHA X.
                f.write(",".join(d[c] for c in cols) + "\n")

        man = {}
        mp = os.path.join(src, "manifest.json")
        if os.path.exists(mp):
            man = json.load(open(mp))
        man.update({
            "schema_version": 4,
            "salvaged_from": os.path.abspath(src),
            "salvage_rule": "ldir_bw_lat unrel -> ldir_sf_busy spread; "
                            "press_mode == unrel and gate_flags has neither "
                            "G1 (0x200) nor G2 (0x400)",
            "cha_rel": "spread",
            "press_sf": "fwd",
            "press_owner": "home",
            "spread_rung0_p50_ns": base,
            "spread_align_ref_p50_ns": new_base,
            "spread_align_tol": a.tol,
        })
        json.dump(man, open(os.path.join(out, "manifest.json"), "w"), indent=1)
        with open(os.path.join(out, "report.txt"), "w") as f:
            f.write(f"salvaged {len(accepted)} of {len(srows)} cells from "
                    f"{os.path.abspath(src)}\n")
            for n in notes:
                f.write(n + "\n")
        print(f"{src} -> {out}: {len(accepted)} of {len(srows)} cells")
        for n in notes:
            print("    " + n)
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
