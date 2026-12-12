#!/usr/bin/env python3
"""
E9 reducer -- the probe's OWN TOR residency per rung, for F14's dashed line.

    run      log/ldir_sf_busy/tid_tor_<stamp>/<row>__<sf>_host/
    out      log/ldir_sf_busy/tid_tor_<stamp>/analysis/tid_tor_summary.csv
    ds       doc/specs/done/2026-08-25-ldir-sf-busy-update-ds.zh.md section 12
    results  doc/opened_issues/ldir_sf_busy/README.md
    figure   F14 (the FIGURE session freezes it into mod_sf/bwlat/data/)

THE NUMBER, AND WHY IT IS NOT THE ONE ALREADY IN THE TREE.

`mod_sf/bwlat/sfb_preview_points.csv`'s `chaX_occ_per_ins` is a CLASS AVERAGE
over every request that entered CHA X.  At the top rung CHA X takes 402 M
requests/s and the probe is 1.6 % of them, so that column reads -2.6 ns and
points the wrong way.  Pass 6 (`sfb_own_tor`) programs FILTER0 with the PROBE
CORE's tid, so its four slots see only the probe:

    slot 0   TOR_OCCUPANCY.IA   event 0x36 umask 0x01, tid = probe core
    slot 1   TOR_INSERTS.IA     event 0x35 umask 0x01, same tid
    slot 2   TOR_INSERTS.IA     same event, a different xtra (reads ~0-10)
    slot 3   RxC_INSERTS.IRQ    event 0x13 umask 0x01

    tor_res_ns = slot0 / slot1 / UNCORE_GHZ

and the dashed line is that minus the same arm's rung-0 value.

VALIDATION.  Run this over `log/ldir_sf_busy/census_B_20260825_1918/B3/` and
the `same` arm at CHA X must read 67.4 ns at rung 0 and 151.6 at rung 20 --
the two numbers `doc/opened_issues/ldir_sf_busy/README.md` and the round-2 work
order both quote.  `--selftest` does exactly that and is the reason to trust
this arithmetic.

CHA ROLE.  Only `cha_role == 'X'` is the pressured slice.  Y is the control
slice; its rows are kept in the CSV but the dashed line is X's.
"""
import argparse
import collections
import csv
import glob
import json
import os
import statistics as st
import sys

UNCORE_GHZ = 2.3          # MSR 0x620 = 0x1717 on this host, pinned per run
CENSUS_B = "log/ldir_sf_busy/census_B_20260825_1918/B3/sfb_intraC__fwd_host"

def rung_num(r):
    """The rung column is a commanded GiB/s, except for the top one, which is
    the literal string `unpaced`.  census_B never had an unpaced rung, so this
    only shows up once the ladder is the figure's full one; -1 is the
    convention the rest of the tree already uses for it (result.csv writes
    press_target_gib_s = -1 for the same cell)."""
    try:
        return float(r)
    except (TypeError, ValueError):
        return -1.0 if str(r).strip().lower() == "unpaced" else float("nan")


COLS = ["row", "sf", "cha_rel", "cha_role", "rung", "reps",
        "tor_res_ns", "tor_res_p25", "tor_res_p75",
        "tor_res_delta_ns", "ins_per_s", "occ_raw", "ins_raw",
        "ins_per_hop", "gate_tid", "irq_ins_raw", "window_s"]


def probe_hops(rundir):
    """{(cha_rel, rung) -> median probe hops per cell} from result.csv.

    THE GATE THE DS ASKS FOR IS `inserts/op ~ 1`, AND `op` IS A HOP, NOT A
    SAMPLE.  One timed sample is `--hops` dependent loads (512 on the sfb
    rows), so the probe issues probe_samples * hops requests into the CHA and
    a tid filter that sees only the probe must count about that many.
    On sfb_intraC it does: 29.97e6 inserts against 57626 samples x 512 hops =
    29.5e6, and on the loaded arm both fall together as the probe slows.
    """
    f = os.path.join(rundir, "result.csv")
    if not os.path.exists(f):
        return {}
    hops = None
    m = os.path.join(rundir, "manifest.json")
    if os.path.exists(m):
        try:
            hops = float(json.load(open(m)).get("hops") or 0) or None
        except Exception:
            hops = None
    if not hops:
        hops = 512.0            # the sfb rows' default; only used if the run is mid-flight
    acc = collections.defaultdict(list)
    for r in csv.DictReader(open(f)):
        try:
            n = float(r["probe_samples"])
        except (KeyError, TypeError, ValueError):
            continue
        rel = r.get("cha_rel", "")
        rung = r.get("press_target_gib_s", "")
        acc[(rel, rung_num(rung))].append(n * hops)
    return {k: st.median(v) for k, v in acc.items() if v}


def load_pass6(rundir):
    """[(rung, cha_rel, cha_role, rep) -> {slot: value}] from raw/pmon_passes.csv."""
    p = os.path.join(rundir, "raw", "pmon_passes.csv")
    if not os.path.exists(p):
        return None
    g = collections.defaultdict(dict)
    win = {}
    for r in csv.DictReader(open(p)):
        if r.get("pmon_pass") != "6":
            continue
        k = (r["rung"], r["cha_rel"], r["cha_role"], r["rep"])
        try:
            g[k][r["slot"]] = float(r["value"])
        except (TypeError, ValueError):
            continue
        try:
            win[k] = float(r["window_s"])
        except (TypeError, ValueError):
            pass
    return g, win


# The tid window must count about one insert per probe HOP.  Outside this band
# the filter is not selecting the probe and the residency is not the probe's.
G_INS_PER_HOP = (0.5, 2.0)


def summarize(rundir, row, sf):
    got = load_pass6(rundir)
    if got is None:
        return []
    g, win = got
    hops = probe_hops(rundir)
    per = collections.defaultdict(list)
    raw = collections.defaultdict(list)
    for (rung, rel, role, _rep), v in g.items():
        occ, ins = v.get("0"), v.get("1")
        if not ins:
            continue
        per[(rel, role, rung)].append(occ / ins / UNCORE_GHZ)
        raw[(rel, role, rung)].append((occ, ins, v.get("3", 0.0),
                                       win.get((rung, rel, role, _rep), 0.0)))

    out = []
    for (rel, role, rung), vals in per.items():
        vals = sorted(vals)
        rr = raw[(rel, role, rung)]
        out.append({
            "row": row, "sf": sf, "cha_rel": rel, "cha_role": role,
            "rung": rung_num(rung), "reps": len(vals),
            "tor_res_ns": st.median(vals),
            "tor_res_p25": vals[max(0, int(0.25 * (len(vals) - 1)))],
            "tor_res_p75": vals[min(len(vals) - 1, int(round(0.75 * (len(vals) - 1))))],
            "tor_res_delta_ns": None,          # filled below, per arm
            "ins_per_s": st.median([x[1] / x[3] for x in rr if x[3]]) if any(x[3] for x in rr) else None,
            "occ_raw": st.median([x[0] for x in rr]),
            "ins_raw": st.median([x[1] for x in rr]),
            "irq_ins_raw": st.median([x[2] for x in rr]),
            "window_s": st.median([x[3] for x in rr]) if any(x[3] for x in rr) else None,
        })
        exp = hops.get((rel, rung_num(rung)))
        ins = out[-1]["ins_raw"]
        r_ph = (ins / exp) if (exp and exp > 0) else None
        out[-1]["ins_per_hop"] = r_ph
        out[-1]["gate_tid"] = ("" if r_ph is None else
                               ("ok" if G_INS_PER_HOP[0] <= r_ph <= G_INS_PER_HOP[1]
                                else "FAIL"))

    # THE VERDICT IS PER ARM, NOT PER RUNG.  A tid filter either selects the
    # probe or it does not; it cannot do so only at some loads.  On
    # sfb_interC's `same` arm the aliased count crosses the probe's expected
    # count on the way past it, so two rungs land inside the band by
    # coincidence (0.56 and 1.41) while the arm as a whole climbs 0.56 -> 7.12
    # as the pressure rises -- the giveaway, since the PROBE's own count must
    # FALL with load as it slows down (sfb_intraC: 30e6 -> 12.6e6).  So one
    # failing rung condemns the arm.
    for (rel, role) in {(r["cha_rel"], r["cha_role"]) for r in out}:
        arm = [r for r in out if r["cha_rel"] == rel and r["cha_role"] == role]
        if any(r.get("gate_tid") == "FAIL" for r in arm):
            for r in arm:
                r["gate_tid"] = "FAIL(arm)" if r.get("gate_tid") != "FAIL" else "FAIL"

    # The dashed line is the increment over the arm's OWN parked rung, so the
    # baseline is per (cha_rel, cha_role) and never shared across arms.
    base = {}
    for r in out:
        k = (r["cha_rel"], r["cha_role"])
        if r["rung"] == 0.0:
            base[k] = r["tor_res_ns"]
    for r in out:
        b = base.get((r["cha_rel"], r["cha_role"]))
        r["tor_res_delta_ns"] = (r["tor_res_ns"] - b) if b is not None else None
    out.sort(key=lambda r: (r["cha_role"], r["cha_rel"], r["rung"]))
    return out


def selftest():
    """The census_B B3 run must reproduce 67.4 at rung 0 and 151.6 at rung 20."""
    if not os.path.isdir(CENSUS_B):
        print("[selftest] SKIP: %s is not on disk" % CENSUS_B)
        return 0
    rows = summarize(CENSUS_B, "sfb_intraC", "fwd")
    want = {0.0: 67.4, 20.0: 151.6}
    bad = 0
    for rung, expect in sorted(want.items()):
        hit = [r for r in rows if r["cha_rel"] == "same"
               and r["cha_role"] == "X" and r["rung"] == rung]
        if not hit:
            print("[selftest] FAIL: no same/X row at rung %g" % rung)
            bad += 1
            continue
        got = hit[0]["tor_res_ns"]
        ok = abs(got - expect) < 0.5
        print("[selftest] same/X rung %-5g -> %.1f ns (want %.1f)  %s"
              % (rung, got, expect, "OK" if ok else "FAIL"))
        bad += (not ok)
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("stamp", nargs="*",
                    help="one or more run stamps under log/ldir_sf_busy/tid_tor_<stamp>/. "
                         "Give the main ladder AND its densify pass together: the "
                         "densify run has no parked rung of its own, so on its own "
                         "every delta comes out empty.  Rows are pooled per "
                         "(row, sf, cha_rel, cha_role, rung) and the rung-0 "
                         "baseline is taken across the pool.")
    ap.add_argument("--root", default="log/ldir_sf_busy")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        return selftest()
    if not a.stamp:
        ap.error("at least one stamp is required unless --selftest")

    roots = []
    for st_ in a.stamp:
        r = os.path.join(a.root, "tid_tor_%s" % st_)
        if not os.path.isdir(r):
            sys.exit("no such run: %s" % r)
        roots.append(r)
    root = roots[0]

    allrows = []
    for r in roots:
        for d in sorted(glob.glob(os.path.join(r, "*__*_host"))):
            base = os.path.basename(d)
            row, rest = base.split("__", 1)
            sf = rest.rsplit("_", 1)[0]
            rr = summarize(d, row, sf)
            if not rr:
                print("[skip] %s: no pass-6 rows" % base)
                continue
            allrows += rr
            print("[read] %-14s %-28s %d arm-rungs"
                  % (os.path.basename(r).replace("tid_tor_", ""), base, len(rr)))

    # Re-derive the delta ACROSS the pool: summarize() could only see its own
    # run, and a densify pass has no parked rung in it.
    base_of = {}
    for r in allrows:
        if r["rung"] == 0.0:
            base_of[(r["row"], r["sf"], r["cha_rel"], r["cha_role"])] = r["tor_res_ns"]
    for r in allrows:
        b = base_of.get((r["row"], r["sf"], r["cha_rel"], r["cha_role"]))
        r["tor_res_delta_ns"] = (r["tor_res_ns"] - b) if b is not None else None
    allrows.sort(key=lambda r: (r["row"], r["sf"], r["cha_role"], r["cha_rel"], r["rung"]))

    if not allrows:
        sys.exit("nothing reduced")

    outdir = os.path.join(root, "analysis")
    os.makedirs(outdir, exist_ok=True)
    csvp = os.path.join(outdir, "tid_tor_summary.csv")
    with open(csvp, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS)
        w.writeheader()
        for r in allrows:
            w.writerow({k: ("" if r.get(k) is None else r[k]) for k in COLS})

    print("\n%-12s %-6s %-5s %-5s %8s %11s %12s %10s"
          % ("row", "sf", "rel", "role", "rung", "tor_res_ns", "delta_ns", "reps"))
    print("-" * 74)
    for r in allrows:
        if r["cha_role"] != "X":
            continue
        print("%-12s %-6s %-5s %-5s %8g %11.1f %12s %10d"
              % (r["row"], r["sf"], r["cha_rel"], r["cha_role"], r["rung"],
                 r["tor_res_ns"],
                 "%.1f" % r["tor_res_delta_ns"] if r["tor_res_delta_ns"] is not None else "-",
                 r["reps"]))
    print("\n[out] %s" % csvp)
    print("[note] only cha_role == X is the pressured slice; Y rows are in the CSV.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
