#!/usr/bin/env python3
"""reduce_hb_saturation.py — bw.csv + results.json -> summary.csv + report.txt.

Design spec: doc/specs/2026-09-08-hdm-host-bias-saturation-ds.zh.md §5 (gates)
and §7 (the FROZEN summary schema; the column order is part of the contract).

THREE RULES THIS FILE EXISTS TO ENFORCE.

1. A FIELD THIS CAMPAIGN CANNOT MEASURE IS `NA`, NEVER 0. The HDM media's
   AR/AW/R/B counters, the home PRQ occupancy and the link utilisation are not
   reachable from bw_run, and `--repeat-with-setup` refuses the BAR and PMON
   instruments that could reach some of them. The ds says to write NA and
   label the limiter unresolved; a 0 there would read as "measured, and it was
   zero".

2. THE THREE FRAMES ARE KEPT APART. `active_bw_gb_s` divides by the actor's own
   busy time; `wall_bw_gb_s` divides by the measured rounds END TO END, holder
   rebuild included. Their ratio is `duty`. A device row's active frame is the
   FPGA's 400 MHz cycle counter, a host row's is its timed passes -- two
   different clocks, and neither may be subtracted from the other.

3. A CEILING IS A CLAIM ABOUT A LADDER, NOT ABOUT A POINT. G_CEILING passes
   only when two high offered-load rungs agree to within 5 %. Where it does
   not, the reducer reports an ACHIEVED MAXIMUM under that name, so a figure
   cannot draw a horizontal rule that the data did not earn.
"""

import argparse
import csv
import json
import os
import statistics
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", ""))
from experiments.hdm_host_bias_saturation import hb_plan as P   # noqa: E402

NA = "NA"
LINE = 64.0

# G_CEILING: two high rungs within this fraction of each other = a plateau.
CEILING_TOL = 0.05
# G_REPEAT: a wider spread than this needs more reps and an explanation; it is
# reported, never silently trimmed, and no rep is ever dropped for being slow.
SPREAD_WARN = 0.10


def fnum(d, key, default=None):
    try:
        return float(d[key])
    except (KeyError, TypeError, ValueError):
        return default


def gate_mask(r, notes, cell):
    """The per-row half of ds §5. The two ladder-level gates (G_REPEAT,
    G_CEILING) need several rows and are computed in the aggregate below.

    Returns a '+'-joined string of the gates that PASSED, and a list of the
    ones that failed -- both, because "which gate failed" is the useful half
    and a bare boolean throws it away.
    """
    passed, failed = [], []

    # G_PA: the HDM target bit is DERIVED by bw_run from a per-chunk physical
    # proof, and the row records what it derived. An HDM cell must carry
    # target_hdm=1, a DRAM cell must carry 0, and host bias means d2h_bypass=0
    # on every device row without exception.
    if cell["actor"] == "device":
        want = "1" if cell["home"] == "HDM" else "0"
        ok = notes.get("target_hdm") == want and notes.get("d2h_bypass") == "0"
    else:
        ok = True          # a host actor derives no bit and drives no user bus
    (passed if ok else failed).append("G_PA")

    # G_STATE: the holder placed the WHOLE window. Anything less is a known
    # mixture of the named source and cold memory, and the row's name lies.
    if cell["holder_state"] == "I":
        ok = notes.get("src_placed") is None      # no holder is the point
    else:
        ok = fnum(notes, "src_placed", -1) == float(P.window_of(cell))
    (passed if ok else failed).append("G_STATE")

    # G_PASS: exactly one consumption per rebuilt round. This is structural --
    # --repeat-with-setup forces loops=1 -- so the check is that the row really
    # ran in that mode and for the rounds it claims.
    if cell.get("cold"):
        # A cold-pass cell is paced by a wall budget, so "the rounds it claims"
        # is not a number to check against -- what has to hold is that the
        # binary really ran the flush/barrier/walk loop and completed rounds of
        # it, so every measured byte came from memory and none from the
        # previous round's cache.
        ok = notes.get("cold_pass") == "1" and r["rounds"] > 0
    else:
        ok = (fnum(notes, "repeat_with_setup", 0) == float(r["rounds"]) or
              fnum(notes, "repeat_rounds", 0) == float(r["rounds"]))
    (passed if ok else failed).append("G_PASS")

    # G_DONE: rc 0, no device error, and every issued op completed.
    ok = (r["rc"] == 0 and fnum(notes, "err", 1) == 0.0)
    if cell["actor"] == "device":
        ok = ok and r["issued_ops"] == r["completed_ops"] and r["completed_ops"] > 0
    else:
        ok = ok and r["completed_ops"] > 0
    (passed if ok else failed).append("G_DONE")

    # G_TIMING: both frames present and ordered. active <= wall is not a
    # tautology here -- they come from different clocks (the FPGA's 400 MHz
    # counter and the host's CLOCK_MONOTONIC), so an active frame LONGER than
    # the wall it sits inside means one of the two is wrong.
    a, w = r["active_seconds"], r["wall_seconds"]
    ok = isinstance(a, float) and isinstance(w, float) and a > 0 and w >= a
    if cell["actor"] == "device":
        ok = ok and notes.get("cycles_ovfl") is None
    (passed if ok else failed).append("G_TIMING")

    return "+".join(passed), failed


def row_of(res, notes):
    """One (cell, rep) result -> one ds §7 summary row."""
    c, rep = res["cell"], res["rep"]
    dev = c["actor"] == "device"

    completed = fnum(notes, "bstat_ops_done")
    # completed/issued come from the report line, which is the HARDWARE count
    # on a device row -- a stream that died mid-task must not be credited with
    # the ops it was going to issue.
    log = open(res["log"]).read() if os.path.exists(res["log"]) else ""
    import re
    m = re.search(r"ops\s+:\s+issued=(\d+)\s+completed=(\d+)", log)
    if m:
        issued, completed = float(m.group(1)), float(m.group(2))
    else:
        m = re.search(r"ops\s+:\s+completed=(\d+)", log)
        completed = float(m.group(1)) if m else (completed or 0.0)
        issued = completed
    m = re.search(r"placing (\d+) of (\d+) B", log)
    placed = float(m.group(1)) if m else None

    if dev:
        active = fnum(notes, "hw_s")
        wall = fnum(notes, "rep_wall_s")
    elif c.get("cold"):
        # The flush phase is the cold cell's untimed half, exactly as the
        # rebuild is the warm cell's, and cold_wall_s covers both -- so the two
        # kinds of host row carry the same two frames under the same two names.
        active = fnum(notes, "cold_read_s")
        wall = fnum(notes, "cold_wall_s")
    else:
        active = fnum(notes, "warm_read_s")
        wall = fnum(notes, "rep_wall_s")

    def bw(sec):
        return (completed * LINE / sec / 1e9) if (sec and sec > 0) else None

    r = {
        "schema_version": P.SCHEMA_VERSION,
        "case_id": P.case_id(c),
        "rep": rep,
        "actor": c["actor"],
        "home": c["home"],
        # Host bias throughout. Recorded as a column rather than assumed,
        # because the device-bias arm of this question is a DIFFERENT
        # experiment and its rows must never be mistaken for these.
        "bias": "host",
        "holder_socket": c["holder_socket"] if c["holder_state"] != "I" else NA,
        "holder_state": c["holder_state"],
        "hint": P.HINTS[c["hint"]] if dev else NA,
        "reader_cpus": ("+".join(str(x) for x in P.READERS[:c["threads"]])
                        if not dev else "device"),
        "holder_cpus": ("+".join(str(x) for x in P.HOLDERS[c["holder_socket"]])
                        if c["holder_state"] != "I" else NA),
        "threads": c["threads"] if not dev else NA,
        "ports": c["ports"] if dev else NA,
        "window_bytes": P.window_of(c),
        "stripe_bytes": P.stripe_bytes(c),
        "rounds": int(fnum(notes, "cold_rounds",
                           fnum(notes, "repeat_with_setup",
                                fnum(notes, "repeat_rounds", 0))) or 0),
        "offered_mops": c["offered_mops"] if dev else NA,
        "unpaced": (1 if (dev and not c["offered_mops"]) else
                    (0 if dev else NA)),
        "issued_ops": int(issued),
        "completed_ops": int(completed),
        "active_seconds": active,
        "wall_seconds": wall,
        "active_bw_gb_s": bw(active),
        "wall_bw_gb_s": bw(wall),
        "duty": (active / wall) if (active and wall) else None,
        "placed_bytes": placed if placed is not None else NA,
        # The generator's own stall witness. On the `nc` ruler a healthy device
        # row is 0 by construction -- RdCurr at one AR per PLD cycle IS the AXI
        # handshake maximum -- so nonzero here says the limit is downstream of
        # the ports, not the ports.
        "port0_ar_stall": fnum(notes, "bstat_p0_ar_stall_frac", NA) if dev else NA,
        "port1_ar_stall": fnum(notes, "bstat_p1_ar_stall_frac", NA) if dev else NA,
        "rc": res["rc"],
        # bw_run has no data-comparison stage, so "mismatches" is the only
        # completion mismatch it can witness: ops issued that never came back.
        # A host row has no such split (a block counts only once finished), so
        # it is NA rather than a manufactured 0.
        "mismatches": int(issued - completed) if dev else NA,
        "source_csv": "bw.csv",
        "source_log": os.path.basename(res["log"]),
    }
    mask, failed = gate_mask(r, notes, c)
    r["gate_mask"] = mask
    r["valid"] = 0 if failed else 1
    r["_failed"] = failed
    r["_cell"] = c
    r["_notes"] = notes
    return r


def med_range(vals):
    v = [x for x in vals if x is not None]
    if not v:
        return None, None, None
    return statistics.median(v), min(v), max(v)


def aggregate(rows):
    """Per case_id: median + [min, max] over the VALID reps, plus G_REPEAT."""
    by = {}
    for r in rows:
        by.setdefault(r["case_id"], []).append(r)
    out = []
    for cid, rs in sorted(by.items()):
        good = [r for r in rs if r["valid"]]
        a = [r["active_bw_gb_s"] for r in good]
        w = [r["wall_bw_gb_s"] for r in good]
        am, alo, ahi = med_range(a)
        wm, wlo, whi = med_range(w)
        spread = ((ahi - alo) / am) if (am and am > 0) else None
        gate = []
        if len(good) >= 3:
            gate.append("G_REPEAT")
        rec = {"case_id": cid, "n_valid": len(good), "n_total": len(rs),
               "active_gb_s_med": am, "active_gb_s_min": alo,
               "active_gb_s_max": ahi,
               "wall_gb_s_med": wm, "wall_gb_s_min": wlo, "wall_gb_s_max": whi,
               "spread": spread,
               "duty_med": med_range([r["duty"] for r in good])[0],
               "gate": "+".join(gate) or "-",
               "cell": good[0]["_cell"] if good else rs[0]["_cell"]}
        out.append(rec)
    return out


def ceiling_verdict(aggs):
    """G_CEILING, per device ladder family. Two high rungs within CEILING_TOL
    of each other = a plateau, and only then may a figure draw a rule."""
    fams = {}
    for a in aggs:
        c = a["cell"]
        if c["actor"] != "device" or not c["offered_mops"]:
            continue
        key = (c["home"], c["holder_socket"], c["holder_state"], c["hint"],
               c["ports"])
        fams.setdefault(key, []).append((c["offered_mops"], a))
    out = {}
    for key, pts in fams.items():
        pts.sort(key=lambda t: t[0])
        vals = [(r, a["active_gb_s_med"]) for r, a in pts
                if a["active_gb_s_med"] is not None]
        if len(vals) < 2:
            out[key] = ("UNRESOLVED", None, "fewer than two valid rungs")
            continue
        top2 = vals[-2:]
        hi = max(v for _, v in top2)
        lo = min(v for _, v in top2)
        if hi > 0 and (hi - lo) / hi <= CEILING_TOL:
            out[key] = ("CEILING", hi,
                        "rungs %s and %s agree to %.1f %%"
                        % (top2[0][0], top2[1][0], 100 * (hi - lo) / hi))
        else:
            out[key] = ("ACHIEVED_MAX", hi,
                        "top two rungs differ by %.1f %% -- not a plateau"
                        % (100 * (hi - lo) / hi if hi else 0.0))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run-dir", required=True)
    a = ap.parse_args()

    resp = os.path.join(a.run_dir, "results.json")
    if not os.path.exists(resp):
        print("no results.json in %s" % a.run_dir, file=sys.stderr)
        return 1
    results = json.load(open(resp))
    rows = [row_of(r, r["notes"]) for r in results]

    sump = os.path.join(a.run_dir, "summary.csv")
    with open(sump, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=P.SUMMARY_COLUMNS, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            out = {}
            for k in P.SUMMARY_COLUMNS:
                v = r.get(k)
                if v is None:
                    out[k] = NA
                elif isinstance(v, float):
                    out[k] = "%.6g" % v
                else:
                    out[k] = v
            w.writerow(out)

    # witness.csv (ds §7). This campaign measures THROUGHPUT; the media AR/AW
    # ordering witness is a separate, low-rate run (ds §4 step 2) that cannot
    # share a process with a saturating stream. The file is written with its
    # frozen header and no rows rather than omitted, so the absence is a
    # recorded fact and not a missing file.
    witp = os.path.join(a.run_dir, "witness.csv")
    if not os.path.exists(witp):
        with open(witp, "w") as f:
            f.write("case_id,rep,mode,source_trace,complete_lines,"
                    "incomplete_lines,media_ar,media_aw,media_b,"
                    "aw_before_ar_pairs,ar_before_aw_pairs,aw_to_ar_p50_ns,"
                    "b_to_ar_p50_ns,tor_scope,tor_occupancy,tor_inserts,"
                    "tor_clock_hz,tor_residency_ns,prq_reject,valid,gate_mask\n")

    aggs = aggregate(rows)
    ceil = ceiling_verdict(aggs)

    L = []
    L.append("hdm_host_bias_saturation -- %s" % os.path.basename(a.run_dir))
    L.append("ds: doc/specs/2026-09-08-hdm-host-bias-saturation-ds.zh.md")
    L.append("")
    L.append("%d cells run, %d valid rows of %d"
             % (len(aggs), sum(r["valid"] for r in rows), len(rows)))
    bad = [r for r in rows if not r["valid"]]
    if bad:
        L.append("")
        L.append("FAILED GATES")
        for r in bad:
            L.append("  %-40s rep%d  %s" % (r["case_id"], r["rep"],
                                            ",".join(r["_failed"])))
    L.append("")
    L.append("PER CASE -- active GB/s median [min, max], wall GB/s, duty")
    L.append("  %-42s %3s  %-22s %-22s %6s %7s"
             % ("case", "n", "active GB/s", "wall GB/s", "duty", "spread"))
    for x in sorted(aggs, key=lambda z: z["case_id"]):
        def f3(v):
            return "%.2f" % v if v is not None else NA
        act = ("%s [%s, %s]" % (f3(x["active_gb_s_med"]), f3(x["active_gb_s_min"]),
                                f3(x["active_gb_s_max"])))
        wal = ("%s [%s, %s]" % (f3(x["wall_gb_s_med"]), f3(x["wall_gb_s_min"]),
                                f3(x["wall_gb_s_max"])))
        sp = ("%.1f%%" % (100 * x["spread"])) if x["spread"] is not None else NA
        flag = "  <- spread > %d%%" % (100 * SPREAD_WARN) if (
            x["spread"] is not None and x["spread"] > SPREAD_WARN) else ""
        L.append("  %-42s %3d  %-22s %-22s %6s %7s%s"
                 % (x["case_id"], x["n_valid"], act, wal,
                    f3(x["duty_med"]), sp, flag))
    if ceil:
        L.append("")
        L.append("G_CEILING -- a horizontal rule may only be drawn for CEILING")
        for key, (verdict, val, why) in sorted(ceil.items(),
                                               key=lambda t: str(t[0])):
            L.append("  %-38s %-13s %8s  %s"
                     % (".".join(str(k) for k in key), verdict,
                        ("%.2f" % val) if val else NA, why))
    L.append("")
    L.append("NOT MEASURED BY THIS CAMPAIGN (ds §5): HDM media AR/AW/R/B, home")
    L.append("PRQ occupancy/inserts, reject, link utilisation. witness.csv")
    L.append("carries its frozen header and no rows. The limiter is therefore")
    L.append("UNRESOLVED: a plateau here says where the rate stopped, not what")
    L.append("stopped it.")
    txt = "\n".join(L) + "\n"
    with open(os.path.join(a.run_dir, "report.txt"), "w") as f:
        f.write(txt)
    print(txt)

    with open(os.path.join(a.run_dir, "aggregate.json"), "w") as f:
        json.dump([{k: v for k, v in x.items() if k != "cell"} | {"cell": x["cell"]}
                   for x in aggs], f, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
