#!/usr/bin/env python3
"""Score the DEVICE requester arm of cha_hash_verify against the fitted model.

doc/specs/2026-08-22-cha-hash-verify-ds.zh.md section 3.3, the tier-2 arm (H4).
`bin/cha_hash_probe --mode dev` drives a CXL.cache D2H `RdCurr` burst at one
4 KiB page and dumps every CHA's counters per line; RdCurr never allocates in
the DCOH, so every beat crosses the link and lands on the home CHA, and that
CHA's `REQUESTS.READS` is the device's answer to "which slice owns this PA".

This reads that dump, picks the winning CHA per line under the same dominance
rule plat_addr_cha_probe() uses (winner >= k/4 and >= 2x runner-up), and
compares it with what the measured host model predicts. The model here is the
FULL one -- low delta table, fitted high table and c0 -- so a match is a
statement about a device request in a window the device arm never visited
during the fit, not just inside the page the low table came from.

cha_hash_probe is not rewritten for this: it already produces the measurement,
and the design doc says so. What was missing was scoring its output against the
model rather than against a second run of itself.

Usage:
    dev_arm_vs_model.py --map <addr_map.txt> --dev-csv <csv> --socket N
                        [--out <csv>]
    dev_arm_vs_model.py --selftest
"""

import argparse
import collections
import csv
import sys

DOMINANCE = 2      # winner must be at least this many times the runner-up
MIN_HITS = 500     # ... and this many counts, so noise cannot win by default


def load_map(path):
    m = {"delta": {}, "hidelta": {}, "c0": None}
    for ln in open(path):
        p = ln.split()
        if not p or p[0].startswith("#"):
            continue
        if p[0] == "delta":
            m["delta"][int(p[1])] = int(p[2])
        elif p[0] == "hidelta":
            m["hidelta"][int(p[1])] = int(p[2])
        elif p[0] == "c0":
            m["c0"] = int(p[1])
    if m["c0"] is None:
        raise SystemExit("%s has no c0 -- it is a single-window map, so it "
                         "cannot predict a page outside its own window. Run "
                         "fit_hi_delta.py --map-out first." % path)
    return m


def predict(m, pa):
    c = m["c0"]
    for b in range(6, 30):
        if pa >> b & 1:
            if b not in m["delta"]:
                return None
            c ^= m["delta"][b]
    for b in range(30, 64):
        if pa >> b & 1:
            if b not in m["hidelta"]:
                return None       # never extrapolate an unidentified bit
            c ^= m["hidelta"][b]
    return c


def score(m, dev_csv, socket):
    by = collections.defaultdict(dict)
    for r in csv.DictReader(open(dev_csv)):
        if r["meas"] != "m2_dev" or int(r["socket"]) != socket:
            continue
        by[int(r["line"])][int(r["cha"])] = (int(r["req_rd"]), int(r["pa"], 16))
    out = []
    for t in sorted(by):
        ranked = sorted(by[t].items(), key=lambda kv: -kv[1][0])
        cha, (hit, pa) = ranked[0]
        runner = ranked[1][1][0] if len(ranked) > 1 else 0
        loc = hit >= MIN_HITS and hit >= DOMINANCE * runner
        p = predict(m, pa)
        out.append({"line": t, "pa": pa, "win_id": pa >> 30, "cha_dev": cha,
                    "cha_pred": p, "hit": hit, "runner": runner,
                    "localized": int(loc), "match": int(bool(loc and cha == p))})
    return out


def selftest():
    import os, tempfile
    d = tempfile.mkdtemp()
    mp = os.path.join(d, "m.txt")
    with open(mp, "w") as f:
        f.write("c0 0\n")
        for b in range(6, 30):
            f.write("delta %d %d\n" % (b, [1, 2, 20, 8][(b - 6) % 4]))
        f.write("hidelta 30 5\n")
    m = load_map(mp)

    # A PA that sets an unidentified high bit must predict None, not a number.
    assert predict(m, 1 << 31) is None, "extrapolated an unfitted high bit"
    assert predict(m, 0x40) == 1

    dc = os.path.join(d, "dev.csv")
    with open(dc, "w") as f:
        f.write("meas,line,pa,socket,cha,tor_ia,req_rd,snp_sent,dir_lkp\n")
        # line 0 at pa 0x40 -> model says 1. A dominant CHA 1 is a match.
        f.write("m2_dev,0,0x40,0,1,0,2000,0,0\n")
        f.write("m2_dev,0,0x40,0,2,0,5,0,0\n")
        # line 1 at pa 0x80 -> model says delta[7]=2. Measured 9: a mismatch.
        f.write("m2_dev,1,0x80,0,9,0,2000,0,0\n")
        f.write("m2_dev,1,0x80,0,2,0,5,0,0\n")
        # line 2: no dominant CHA at all -> unlocalized, and NOT a mismatch.
        f.write("m2_dev,2,0xc0,0,3,0,600,0,0\n")
        f.write("m2_dev,2,0xc0,0,4,0,590,0,0\n")
        # a socket-1 row that must be ignored when scoring socket 0
        f.write("m2_dev,0,0x40,1,31,0,9000,0,0\n")
    rows = score(m, dc, 0)
    assert len(rows) == 3, rows
    assert rows[0]["match"] == 1 and rows[0]["localized"] == 1
    assert rows[1]["match"] == 0 and rows[1]["localized"] == 1, "mismatch missed"
    assert rows[2]["localized"] == 0 and rows[2]["match"] == 0, \
        "a coin-flip argmax was treated as localized"
    print("dev_arm_vs_model selftest: OK (match / mismatch / unlocalized each "
          "scored apart; an unfitted high bit refuses to predict)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--map", help="addr_map.txt WITH a fitted high table")
    ap.add_argument("--dev-csv", help="--csv output of cha_hash_probe --mode dev")
    ap.add_argument("--socket", type=int, help="package the home CHA lives on")
    ap.add_argument("--out", help="write the per-line comparison here")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not (a.map and a.dev_csv and a.socket is not None):
        ap.error("--map, --dev-csv and --socket are required (or --selftest)")
    rows = score(load_map(a.map), a.dev_csv, a.socket)
    ok = sum(r["match"] for r in rows)
    if a.out:
        with open(a.out, "w") as f:
            w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
            w.writeheader()
            for r in rows:
                w.writerow(r)
    print("%s socket %d: %d / %d device lines match the model "
          "(%d unlocalized)" %
          (a.dev_csv, a.socket, ok, len(rows),
           sum(1 for r in rows if not r["localized"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
