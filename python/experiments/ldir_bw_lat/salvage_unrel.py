#!/usr/bin/env python3
"""
salvage_unrel -- turn the path1 v3 `none` group into the ldir_bw_lat `unrel`
curve, as a READ-ONLY re-reduction of the old run directories.

Design doc (the methodology authority):
  doc/specs/2026-08-21-ldir-bwlat-ds.zh.md  §4.1 (the three per-cell checks),
  §7 (the schema-2 -> schema-3 column map).

WHY THIS IS LEGITIMATE.  A path1 v3 `none` cell is, construction for
construction, a ldir `unrel` cell: pair pressure on its own disjoint arena,
holder writing each line once, no third party at all (the interferer pool is
not even started on a `none` cell).  So the `unrel` curve does not need
machine time; only `shared_rd` / `shared_wr` do.

THE THREE CHECKS, PER CELL, ANY ONE FAILING REJECTS THE CELL (ds §4.1):
  1. group == "none"
  2. interf_achieved_gib_s == 0          (no interferer ran)
  3. gate_flags has neither G1 (0x200) nor G2 (0x400)

WHAT IS WRITTEN.  One directory per source row, named <ldir_row>_unrel, with:
  result.csv     schema 3 (HI_CSV3_HEADER, hi_plan.h), one row per accepted cell
  manifest.json  the SOURCE manifest verbatim, plus salvaged_from (absolute
                 path), salvage_rule, schema_version = 3, press_mode = "unrel"
  report.txt     one line per source cell: accepted, or rejected with the reason
raw_data/ is NOT copied: the extractor follows `salvaged_from` back to the
source run for the sample-level quartiles, so the samples stay in one place
and the source directory is never written.

Columns schema 2 does not have (co_p25_ns, co_p75_ns, fwd_frac_*, ...) are
written EMPTY, never 0 -- a reader sees NaN, not a measured zero.

Usage:
  python3 salvage_unrel.py --dst log/ldir_bw_lat/<campaign> <src-run-dir> ...
"""

import csv
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
PLAN_H = os.path.join(REPO, "src", "experiments", "home_interference",
                      "hi_plan.h")

# Schema 3, copied from hi_plan.h's HI_CSV3_HEADER (frozen 2026-08-21).  The
# unit test compares this list against the C header so the two cannot drift.
SCHEMA3 = (
    "schema_version,run_id,row,rep,cell_seq,"
    "press_mode,press_op,press_target_gib_s,press_achieved_gib_s,press_stall_frac,"
    "press_cover,press_cover_analytic,"
    "holder_mode,holder_cores,holder_share_kib,holder_late_blocks,holder_covered_lines,"
    "probe_samples,probe_dropped,probe_achieved_gib_s,"
    "solo_p50_ns,solo_p95_ns,"
    "co_p50_ns,co_p25_ns,co_p75_ns,co_p95_ns,co_p99_ns,co_mean_ns,"
    "rec_p50_ns,delta_p50_ns,"
    "fwd_per_hop,fwd_frac_fwd,fwd_frac_none,fwd_frac_dram,"
    "vcore_set,vcore_e0,vcore_e1,vcore_e2,vcore_e3,"
    "cha_group,s0_e0,s0_e1,s0_e2,s0_e3,s1_e0,s1_e1,s1_e2,s1_e3,"
    "imc_rd_gib,imc_wr_gib,imc_cas_rd_per_op,imc_cas_rd_per_swept,"
    "extent_used_frac,pf_0x1a4,gate_flags,"
    "press_late_blocks,press_dup_lines"
).split(",")

# schema 3 column -> schema 2 column with the SAME meaning (ds §7's table).
# Everything else with an identical name is copied through by name.
MAP = {
    "press_target_gib_s":   "victim_target_gib_s",
    "press_achieved_gib_s": "victim_achieved_gib_s",
    "press_stall_frac":     "pair_stall_frac",
    "probe_samples":        "samples",
    "probe_dropped":        "dropped_samples",
}
CONST = {
    "schema_version": "3",
    "press_mode": "unrel",
    "press_op": "rd",
    "holder_mode": "once",
    "press_cover": "0.0000",
    "press_cover_analytic": "0.0000",
}
ROW_MAP = {"p1_intraC": "ldir_intraC", "p1_interC": "ldir_interC"}

GATE_REFUSE = 0x200 | 0x400          # G1 no-forward | G2 holder-late


def schema3_from_header():
    """The column list as hi_plan.h declares it, for the unit test."""
    src = open(PLAN_H).read()
    m = re.search(r"#define HI_CSV3_HEADER \\\n(.*?)\n\n", src, re.S)
    if not m:
        return None
    lits = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))
    return "".join(lits).replace("\\n", "").split(",")


def accept(r):
    """None if the cell passes ds §4.1's three checks, else the reason."""
    if r.get("group") != "none":
        return "group=%s" % r.get("group")
    try:
        ia = float(r.get("interf_achieved_gib_s") or 0.0)
    except ValueError:
        return "interf_achieved_gib_s unparsable"
    if ia != 0.0:
        return "interf_achieved_gib_s=%s" % r["interf_achieved_gib_s"]
    try:
        g = int(float(r.get("gate_flags") or 0))
    except ValueError:
        return "gate_flags unparsable"
    if g & GATE_REFUSE:
        return "gate 0x%x" % g
    return None


def convert(r, ldir_row, holder_cores):
    out = {}
    for col in SCHEMA3:
        if col in CONST:
            out[col] = CONST[col]
        elif col == "row":
            out[col] = ldir_row
        elif col == "holder_cores":
            out[col] = str(holder_cores) if holder_cores is not None else ""
        elif col in MAP:
            out[col] = r.get(MAP[col], "")
        elif col in r:
            out[col] = r[col]
        else:
            out[col] = ""            # schema 2 never had it: EMPTY, not 0
    return out


def salvage(src, dst_base, row=None):
    """Reduce one source run directory.  Returns (out_dir, n_ok, n_rej)."""
    src = os.path.abspath(src.rstrip("/"))
    with open(os.path.join(src, "result.csv")) as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        raise SystemExit("%s: no data rows" % src)
    if any(r.get("schema_version") != "2" for r in rows):
        raise SystemExit("%s: not a schema-2 run" % src)
    with open(os.path.join(src, "manifest.json")) as fh:
        man = json.load(fh)
    if not man.get("l2f_row"):
        raise SystemExit("%s: manifest says l2f_row=0 -- not a path1 v3 run, "
                         "its `none` cells have no holder pool" % src)
    names = {r["row"] for r in rows}
    if len(names) != 1:
        raise SystemExit("%s: mixed rows %s" % (src, names))
    src_row = names.pop()
    ldir_row = row or ROW_MAP.get(src_row)
    if not ldir_row:
        raise SystemExit("%s: no ldir row for %s" % (src, src_row))

    out_dir = os.path.join(dst_base, "%s_unrel" % ldir_row)
    os.makedirs(out_dir, exist_ok=True)
    holder_cores = man.get("holder_threads")

    n_ok = n_rej = 0
    with open(os.path.join(out_dir, "result.csv"), "w", newline="") as fcsv, \
            open(os.path.join(out_dir, "report.txt"), "w") as frep:
        w = csv.DictWriter(fcsv, fieldnames=SCHEMA3, lineterminator="\n")
        w.writeheader()
        frep.write("salvage_unrel: %s -> %s (%s)\n" % (src, out_dir, ldir_row))
        for r in rows:
            why = accept(r)
            if why:
                n_rej += 1
                frep.write("cell %s rep %s: rejected (%s)\n"
                           % (r.get("cell_seq"), r.get("rep"), why))
                continue
            n_ok += 1
            w.writerow(convert(r, ldir_row, holder_cores))
            frep.write("cell %s rep %s: accepted (vt=%s co_p50=%s)\n"
                       % (r.get("cell_seq"), r.get("rep"),
                          r.get("victim_target_gib_s"), r.get("co_p50_ns")))
        frep.write("accepted %d, rejected %d\n" % (n_ok, n_rej))

    man = dict(man)
    man["salvaged_from"] = src
    man["salvage_rule"] = ("ds 2026-08-21-ldir-bwlat §4.1: group==none, "
                           "interf_achieved==0, gate & 0x600 == 0")
    man["schema_version"] = 3
    man["press_mode"] = "unrel"
    man["press_op"] = "rd"
    man["holder_mode"] = "once"
    man["source_row"] = src_row
    man["row"] = ldir_row
    with open(os.path.join(out_dir, "manifest.json"), "w") as fh:
        json.dump(man, fh, indent=2, sort_keys=True)
        fh.write("\n")
    return out_dir, n_ok, n_rej


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if "--dst" not in argv:
        sys.exit(__doc__.strip())
    i = argv.index("--dst")
    dst = argv[i + 1]
    del argv[i:i + 2]
    if not argv:
        sys.exit(__doc__.strip())
    os.makedirs(dst, exist_ok=True)
    for src in argv:
        out_dir, ok, rej = salvage(src, dst)
        print("%s: accepted %d, rejected %d -> %s" % (src, ok, rej, out_dir))


if __name__ == "__main__":
    main()
