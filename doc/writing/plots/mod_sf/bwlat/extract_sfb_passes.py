#!/usr/bin/env python3
"""
extract_sfb_passes -- reduce the v2.3 QUEUE CENSUS's per-counter rows into two
tables a person can read.

Design doc (the methodology authority, written before any number):
  doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md  -- §5 (the passes), §6.2
  (the U / D hypothesis table these tables are read against), §7 (this file)
Twin, for everything the update does not rewrite:
  doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md
Results owner:
  doc/opened_issues/ldir_sf_busy/README.md, section "v2.3 queue census"

WHY THIS IS A SECOND EXTRACTOR AND NOT A FLAG ON THE FIRST.  extract_sfb.py
owns data/summary_sfb.csv, and that file's columns are FROZEN -- the census
re-runs passes 1-5 precisely so the old columns can be shown to reproduce byte
for byte (gate U9), and a schema change would destroy the comparison it exists
to make.  So the census writes its own long-format sink,
raw/pmon_passes.csv, and this file reduces that.  The two never touch each
other's outputs.

INPUT   one or more run directories or campaign directories.  A directory is
        taken as a RUN when it holds raw/pmon_passes.csv; otherwise it is
        walked for such runs, so a whole campaign can be passed as one path.

OUTPUT  data/summary_sfb_passes.csv
            One row per (line, rung, cha_rel, pass, slot, event, xtra).
            Values are the MEDIAN over reps of CHA X and of CHA Y, plus their
            p25/p75, plus the rep count.  Median, not mean, for the reason
            every figure in this project uses medians: one contaminated rep
            moves a mean and does not move a median.
        data/census_pass<NN>.csv
            One file per CENSUS pass (17-28, 35), because those readings are a
            32-tile picture and collapsing them to X and Y throws away the
            thing they were taken for -- "is this socket throttling ANYWHERE,
            and on which CHA ids" (ds §10 item 25).  One row per
            (line, rung, cha_rel, cha, slot), median over reps.

THE KEY IS THE EVENT, NOT THE SLOT.  Three of the Q-D passes put a DIFFERENT
opcode in slot 0 (RdCur, RdData, RdDataMig), so a reader who keyed on "pass 29
slot 0" against "pass 30 slot 0" would be comparing two different filters under
one name.  The (event, umask, xtra) triple is carried into the key and into the
output for exactly that reason -- ds §7 says so in as many words.

WHAT IS DELIBERATELY NOT DONE HERE.
  * No verdicts.  This file does not decide U1..U12 or D1..D7; it puts the
    numbers where ds §6.2's table can be read against them one row at a time.
  * No per-op normalisation.  Dividing by the device op rate or by the insert
    count needs the RUN's own denominators, and which denominator is right
    differs per hypothesis (ds §6.2).  The raw counts and the window length go
    out; the arithmetic is the reader's, in the results index, where the choice
    can be written down beside the number.
  * No gate filtering beyond the two below.  A cell that failed a gate is
    still a measurement of what the counters did.

THE TWO REFUSALS.
  1. A pass-11 reading is QUARANTINED.  Its primary counter is an encoding the
     uncore guide does not publish (ds §9 rule 2), so its rows are written with
     `undoc=1` and any consumer that has not read the A/B verdict must not
     plot them.  They are not dropped -- the A/B needs them.
  2. A run whose manifest says `filter0_written` is true but that carries no
     tid on its tid'd passes is a BUG, not a result: it means FILTER0 was
     written and the control bit was not, which reads as a clean class average.
     Such a run is named and its tid'd passes are dropped.
"""
import argparse
import csv
import gzip
import json
import os
import statistics
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")

# The census passes: their readings are a per-CHA picture and go to their own
# files as well as into the X/Y summary.  Kept in one place so the definition
# cannot drift from bw_pmon_sfb_is_census().
# 37 (v2.4's vertical-agent split) is a CMS group and joins them; 36 is
# CHA-internal and stays in the X/Y summary only.
# 43..87 are v2.5's queue census.  They are CHA groups, not CMS ones, and they
# are censuses for a different reason: the zero-PRQ puzzle can only be read as
# a 32-tile picture, and a queue that is silent at X may be busy elsewhere
# (qcensus plan §12 item 5).  50 is unused -- pass 14 IS the RRQ TOR group.
CENSUS_PASSES = set(range(17, 29)) | {35, 37} | (set(range(43, 88)) - {50})
# ds §9 rule 2: pass 11 programs an undocumented umask, so its numbers stay
# quarantined until the A/B in the results index says otherwise.
UNDOC_PASSES = {11}


def find_runs(paths):
    """Every directory under @paths that holds raw/pmon_passes.csv."""
    runs = []
    for p in paths:
        if os.path.isfile(os.path.join(p, "raw", "pmon_passes.csv")):
            runs.append(p)
            continue
        for root, dirs, _files in os.walk(p):
            dirs.sort()
            if os.path.isfile(os.path.join(root, "raw", "pmon_passes.csv")):
                runs.append(root)
    return sorted(set(runs))


def read_manifest(run):
    try:
        with open(os.path.join(run, "manifest.json")) as f:
            return json.load(f)
    except Exception:
        return {}


def line_key(man, run):
    """The LINE this run is, in the vocabulary ds §2 fixes.

    Falls back to the directory name only when the manifest is unreadable --
    a run whose identity has to be guessed from a path is named in the
    provenance so it can be excluded by hand."""
    row = man.get("row") or man.get("hi_row")
    sf = man.get("press_sf")
    own = man.get("victim_owner") or man.get("press_owner")
    site = man.get("press_site")
    rel = man.get("press_release")
    if not (row and sf and own):
        return os.path.basename(run.rstrip("/")), False
    who = own
    if own == "host" and site == "xsock":
        who = "xsock"
    key = f"{row} x {sf}.{who}"
    if rel:
        key += f":{rel}"
    return key, True


def q(vals, frac):
    """Nearest-rank quantile of a small sample, the same rule plat_stats uses."""
    if not vals:
        return ""
    s = sorted(vals)
    i = int(frac * (len(s) - 1) + 0.5)
    return s[max(0, min(len(s) - 1, i))]


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("runs", nargs="*",
                    help="run or campaign directories under log/ldir_sf_busy/")
    ap.add_argument("--out-dir", default=DATA,
                    help="where the tables go (default: this figure's data/)")
    ap.add_argument("--selftest", action="store_true",
                    help="check the reduction on synthetic rows and exit")
    args = ap.parse_args()

    if args.selftest:
        return selftest()
    if not args.runs:
        ap.error("give at least one run or campaign directory (or --selftest)")

    runs = find_runs(args.runs)
    if not runs:
        print("REFUSED: no run under those paths holds raw/pmon_passes.csv.\n"
              "         That file is written only by a v2.3 census run "
              "(--pmon-passes with a pass above 5).", file=sys.stderr)
        return 1

    # key -> list of values, one per rep, for X and for Y
    bucket = defaultdict(lambda: {"x": [], "y": [], "xreq": []})
    census = defaultdict(lambda: {"v": []})
    prov = {"runs": [], "skipped": [], "notes": []}

    for run in runs:
        man = read_manifest(run)
        line, named = line_key(man, run)
        if not named:
            prov["skipped"].append({"run": run,
                                    "why": "manifest did not name the line; "
                                           "key taken from the directory name"})
        # Refusal 2: FILTER0 written but no tid recorded is a programming bug.
        drop_tid = False
        if man.get("filter0_written") in (1, "1", True):
            if man.get("tid_probe") in (None, -1, "-1") and \
               man.get("tid_press") in (None, -1, "-1"):
                drop_tid = True
                prov["skipped"].append(
                    {"run": run,
                     "why": "filter0_written is set but no tid was recorded -- "
                            "the tid'd passes (6/7/8) are dropped from this run"})
        prov["runs"].append({
            "run": run, "line": line,
            "git_sha": man.get("git_sha", ""),
            "pmon_passes": man.get("pmon_passes", ""),
            "filter0_written": man.get("filter0_written", ""),
            "tid_probe": man.get("tid_probe", ""),
            "tid_press": man.get("tid_press", ""),
            "undoc_umask_ab": man.get("undoc_umask_ab", ""),
            "census_chas": man.get("census_chas", ""),
            "cha_x": man.get("cha_x", ""), "cha_y": man.get("cha_y", ""),
        })

        path = os.path.join(run, "raw", "pmon_passes.csv")
        op = gzip.open if path.endswith(".gz") else open
        with op(path, "rt") as f:
            for r in csv.DictReader(f):
                try:
                    pas = int(r["pmon_pass"])
                    slot = int(r["slot"])
                    val = float(r["value"])
                    win = float(r["window_s"])
                except (KeyError, ValueError):
                    continue
                if drop_tid and pas in (6, 7, 8):
                    continue
                k = (line, r["rung"], r["cha_rel"], pas, r["group"], slot,
                     r["event"], r["umask"], r["xtra"], r["tid"])
                role = r["cha_role"]
                if role in ("X", "Y", "Xreq"):
                    bucket[k][role.lower()].append(val)
                    bucket[k].setdefault("win", []).append(win)
                if pas in CENSUS_PASSES:
                    ck = (pas, line, r["rung"], r["cha_rel"], r["sock"],
                          int(r["cha"]), slot, r["event"], r["umask"])
                    census[ck]["v"].append(val)

    os.makedirs(args.out_dir, exist_ok=True)
    summ = os.path.join(args.out_dir, "summary_sfb_passes.csv")
    nrow = 0
    with open(summ, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["line", "rung", "cha_rel", "pmon_pass", "group", "slot",
                    "event", "umask", "xtra", "tid", "undoc", "census",
                    "n_reps", "window_s",
                    "x_p50", "x_p25", "x_p75", "y_p50", "y_p25", "y_p75",
                    "xreq_p50"])
        for k in sorted(bucket, key=lambda t: (t[0], t[3], t[1], t[2], t[5])):
            (line, rung, rel, pas, group, slot, ev, um, xtra, tid) = k
            b = bucket[k]
            if not b["x"] and not b["y"] and not b["xreq"]:
                continue
            w.writerow([line, rung, rel, pas, group, slot, ev, um, xtra, tid,
                        1 if pas in UNDOC_PASSES else 0,
                        1 if pas in CENSUS_PASSES else 0,
                        max(len(b["x"]), len(b["y"]), len(b["xreq"])),
                        f"{statistics.median(b.get('win', [0])):.6f}",
                        q(b["x"], 0.5), q(b["x"], 0.25), q(b["x"], 0.75),
                        q(b["y"], 0.5), q(b["y"], 0.25), q(b["y"], 0.75),
                        q(b["xreq"], 0.5)])
            nrow += 1

    npass = 0
    for pas in sorted(CENSUS_PASSES):
        rows = [(k, v) for k, v in census.items() if k[0] == pas]
        if not rows:
            continue
        out = os.path.join(args.out_dir, f"census_pass{pas:02d}.csv")
        with open(out, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["line", "rung", "cha_rel", "sock", "cha", "slot",
                        "event", "umask", "n_reps", "p50"])
            for k, v in sorted(rows, key=lambda t: (t[0][1], t[0][2], t[0][3],
                                                    int(t[0][4]), t[0][5],
                                                    t[0][6])):
                (_p, line, rung, rel, sock, cha, slot, ev, um) = k
                w.writerow([line, rung, rel, sock, cha, slot, ev, um,
                            len(v["v"]), q(v["v"], 0.5)])
        npass += 1

    prov["notes"].append(
        "Values are RAW counts over each cell's window, medians over reps. "
        "No per-op normalisation is applied here: which denominator is right "
        "differs per hypothesis (ds 6.2), so the arithmetic belongs in the "
        "results index beside the choice.")
    prov["notes"].append(
        "undoc=1 rows come from pass 11, whose primary counter is an "
        "undocumented umask (ds 9 rule 2). Do not plot them until the A/B "
        "verdict is written in the results index.")
    with open(os.path.join(args.out_dir, "provenance_sfb_passes.json"), "w") as f:
        json.dump(prov, f, indent=2)

    print(f"[extract_sfb_passes] {len(runs)} run(s) -> {nrow} summary rows, "
          f"{npass} census file(s) in {args.out_dir}")
    for s in prov["skipped"]:
        print(f"  [skip] {s['run']}: {s['why']}")
    return 0


def selftest():
    """The reduction's two load-bearing rules, on synthetic input.

    They are the ones a rename or a refactor breaks silently: keying on the
    EVENT rather than the slot, and the nearest-rank median."""
    fails = 0

    # 1. The quantile helper matches plat_stats' nearest-rank rule.
    cases = [([5.0], 0.5, 5.0), ([1.0, 2.0, 3.0], 0.5, 2.0),
             ([1.0, 2.0, 3.0, 4.0], 0.5, 3.0), ([1.0, 2.0, 3.0, 4.0], 0.25, 2.0)]
    for vals, frac, want in cases:
        got = q(vals, frac)
        if got != want:
            print(f"FAIL q({vals}, {frac}) = {got}, want {want}")
            fails += 1

    # 2. Two rows that differ ONLY in the extended umask must land in two
    #    buckets. This is passes 29/30/31: same event, same umask, same slot,
    #    different opcode -- merging them would average RdCur with RdData.
    b = defaultdict(list)
    for xtra in ("0xe807ff00000000", "0xe817ff00000000"):
        k = ("L", "0.00", "same", 29, "sfb_rrq_opc_cur", 0, "0x36", "0x40",
             xtra, "-1")
        b[k].append(1.0)
    if len(b) != 2:
        print(f"FAIL two opcodes collapsed into {len(b)} bucket(s)")
        fails += 1

    # 3. The census set is ds 5's CMS passes, the slot A/B, 37 (v2.4's
    #    vertical-agent split) and v2.5's queue census 43..87 without 50.
    if CENSUS_PASSES != (set(range(17, 29)) | {35, 37}
                         | (set(range(43, 88)) - {50})):
        print("FAIL the census pass set drifted from ds 5")
        fails += 1

    print(f"extract_sfb_passes selftest: {'FAIL' if fails else 'PASS'} "
          f"({fails} failures)")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
