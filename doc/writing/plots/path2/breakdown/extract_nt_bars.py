#!/usr/bin/env python3
"""Freeze the two HOST NON-TEMPORAL WRITE bars for the Path 2 / Path 4
breakdown figure.

User, 2026-09-04: "I think we need a nt w breakdown in the breakdown plot."

WHAT THIS FREEZES, and what it deliberately does not.  The figure's other
twelve bars are a MODEL: a stack of canon coherence events whose sum is
checked against a measured median.  This script freezes a MEASUREMENT and no
model, because there is no model to freeze -- see "why there is no model"
below.  The bar the plot script draws from it is therefore one undivided
block at the measured length, marked `unexplained`, exactly like the `NC`
(WOWrInvF) bar beside it.

THE SOURCE IS A DIFFERENT INSTRUMENT FROM EVERY OTHER BAR, and that is the
one caveat the caption must carry.  The twelve model bars come from the June
`cacheline_state_lat` sweep, whose host op is `host_store_cacheable` (a plain
store + MFENCE, timed by `measure_line`).  There is no non-temporal op in
that probe at all -- `op_e` in include/coherence/corner.h is R / W / F / FH /
FD -- so no NT corner has ever been swept, and adding one is a code change
plus a hardware run.  What exists instead is `bin/host_bw_lat_probe`'s
`--victim-op nt` arm (HBL_VOP_NT: two stream stores + MFENCE), and its SOLO
rung -- zero offered load, the probe alone on the machine -- is an unloaded
latency of exactly the corner this figure draws:

    log/host_bw_lat/selfload_nt_s1mem_20260903_211306_*   socket-1 core ->
        node-1 DRAM, nobody holds the line        = Path 2, `IntraC NT W`
    log/host_bw_lat/selfload_nt_s0mem_20260903_211306_*   socket-1 core ->
        node-0 DRAM, nobody holds the line        = Path 4, `InterC NT W`

Both runs pin the uncore (MSR 0x620 = 0x1717, 2.3 GHz) and restore it, which
is what makes their TOR residency comparable with the residency the twelve
model bars carry in data/tor_residency.csv.

WHY THERE IS NO MODEL, in the figure's own vocabulary:

  * `GDir Lkup` 67 ns -- the segment that dominates every other bar here --
    does NOT apply.  A full-line non-temporal store overwrites the whole line,
    so the home never reads the old directory state: `dram_rw_bwlat` phase 0
    counts 0.0010-0.0661 DIR_LOOKUP.ANY per NT store against 1.0012-1.0612
    per cold read (log/dram_rw_bwlat/phase0_20260901_040438).
  * `Own` 18 ns does not apply either: an NT store takes no ownership.
  * What is left of the canon is the CHA visit, `TOR Insertion` 22, plus the
    two UPI legs on Path 4.  That is 22 of a measured 145.5 ns on Path 2 and
    108 of 299.5 on Path 4 -- 15 % and 36 %.  A bar drawn at 22 ns beside a
    145.5 ns measurement, with no residual mark on this figure any more,
    would read as "the cheapest host op on the panel" when it is the most
    expensive one.
  * The rest of the path -- the write-combining buffer's eviction, the WCiLF
    the core issues, and the point at which MFENCE calls it globally observed
    -- has never been priced as canon events on this platform.

SINCE 2026-09-05 THE BAR IS SPLIT IN breakdown/path24 -- by the AUTHOR'S
HYPOTHESIS chain (breakdown/hypothesis_segments.csv: Path 2 `22 32 22 32 30`,
Path 4 `22 32 22 67 32 30 32`), not by a model this script freezes.  What this
script freezes in addition, for the two NESTED TOR marks that figure draws
("I"-shaped spans, S1 above the bar, S0 below it), is the OTHER socket's TOR
occupancy per op, from the runs that carry it:

    Path 2  the S0 CHAs' IPQ entry -- the snoop the S1 home sends per NT
            store -- from log/host_bw_lat/ntw_snoop_20260905_034233_nt_s1mem_rs_ipq
            (`--cha-group rs_ipq`, per-socket sums, columns sock0_s0 / sock0_s1)
    Path 4  the S0 home's RRQ entry + WBQ entry, from the 2026-09-03 stamp's
            `torq_remote` / `torq_wbq` runs (tor_occupancy_home / tor_inserts_home)

`nested_res_ns` is the value the figure draws; on Path 4 it is the SUM of the
two entries (their order is not known) and both halves are kept beside it.
The results doc is doc/opened_issues/ntw_breakdown.md.

WHAT IS MEASURED AND QUOTABLE, and goes in the caption rather than the bar:
the TOR residency of the WCiLF class at the home CHA, at exactly 1.000
inserts per operation on both paths -- 125.0 ns of the 145.5 near and 275.1
of the 299.5 far.  It is an independent observation, never a segment: the
figure's standing rule (see plot_gdir_lat_breakdown.py) is that a TOR entry
can outlive the requester or close before the data lands, so it is not a part
of the bar.

Usage:  python3 extract_nt_bars.py            # rewrite data/nt_bars.csv
"""
import csv, datetime, hashlib, json, os, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
DATA = os.path.join(HERE, "data")
UNCORE_GHZ = 2.3          # MSR 0x620 = 0x1717, pinned and restored by the run

# bar -> (run stem, path, corner, requester).  The corner string is written in
# THIS figure's vocabulary (HOME . HOLDER_STATE . OP, the S0_I segment dropped
# at render) with an op name that does not exist in the sweep's op_e -- it is
# a label for the reader, not a corner the matrix can be asked for.
BARS = [("IntraC NT W", "selfload_nt_s1mem_20260903_211306", 2,
         "S1.S1_NTW", "IntraC"),
        ("InterC NT W", "selfload_nt_s0mem_20260903_211306", 4,
         "S0.S1_NTW", "InterC")]
# The CHA pass whose TOR residency is quotable for this op: WCiLF is the
# full-line write-combining class an NT store lands in (the probe's own
# BW_PMON_TOR_WCILF).  `occ` is the all-class pass and reads 1.17 inserts per
# op, i.e. it also counts the ambient; `tor_own` is the same class read a
# second way.  Only wcilf is frozen, and its insert ratio is asserted.
PASS = "tor_wcilf"

# The NESTED entry on the OTHER socket (2026-09-05).  bar -> list of
# (run stem, kind): `rs_ipq` reads the per-socket IPQ pair of socket 0
# (sock0_s0 = TOR_OCCUPANCY.IPQ, sock0_s1 = TOR_INSERTS.IPQ, summed over the
# active CHAs); `home` reads the run's home-CHA pair (tor_occupancy_home /
# tor_inserts_home), which on the s0mem arm is S0 C15.  Path 4 lists two
# runs, RRQ then WBQ, and the drawn value is their sum.
NESTED = {
    "IntraC NT W": [("ntw_snoop_20260905_034233_nt_s1mem_rs_ipq", "rs_ipq", "IPQ")],
    "InterC NT W": [("selfload_nt_s0mem_20260903_211306_torq_remote", "home", "RRQ"),
                    ("selfload_nt_s0mem_20260903_211306_torq_wbq", "home", "WBQ")],
}


def sha(p):
    return hashlib.sha256(open(p, "rb").read()).hexdigest()


def solo_row(run_dir):
    """The SOLO rung: the probe alone, no pressure threads at all.

    THE MEDIAN ACROSS REPS, not one rep's value.  The probe re-measures solo
    before every rep, and the reps do not have to agree to the nanosecond --
    the histogram is 1 ns wide and the p50 lands on a bin edge, so a run
    reads 145.5 on two reps and 146.5 on the third.  The median is taken and
    the spread is asserted small and recorded, the same discipline the
    figure's other bars get from `median_ns` in the sweep.
    """
    with open(os.path.join(run_dir, "result.csv"), newline="") as fh:
        rows = list(csv.DictReader(fh))
    solo = [r for r in rows if float(r["achieved_bw_gib_s"]) == 0.0]
    assert solo, f"{run_dir}: no zero-load rung"
    per_rep = {}
    for r in rows:                        # one solo measurement per rep
        per_rep[r["rep"]] = float(r["solo_before_p50_ns"])
    vals = sorted(per_rep.values())
    spread = vals[-1] - vals[0]
    assert spread <= 5.0, (f"{run_dir}: solo p50 spans {spread:.1f} ns across "
                           f"reps {vals} -- too wide to quote one number")
    med = vals[len(vals) // 2] if len(vals) % 2 else \
        (vals[len(vals) // 2 - 1] + vals[len(vals) // 2]) / 2.0
    return solo[0], med, vals


def nested_entry(run_dir, kind):
    """(residency_ns, inserts_per_op, samples) of the OTHER socket's TOR entry,
    summed over every zero-load row of the run (one per rep)."""
    with open(os.path.join(run_dir, "result.csv"), newline="") as fh:
        rows = [r for r in csv.DictReader(fh)
                if float(r["achieved_bw_gib_s"]) == 0.0]
    assert rows, f"{run_dir}: no zero-load rung"
    occ = ins = n = 0.0
    for r in rows:
        if kind == "rs_ipq":
            occ += float(r["sock0_s0"]); ins += float(r["sock0_s1"])
        else:
            occ += float(r["tor_occupancy_home"]); ins += float(r["tor_inserts_home"])
        n += float(r["victim_samples"])
    return occ / ins / UNCORE_GHZ, ins / n, n


def main():
    os.makedirs(DATA, exist_ok=True)
    out, prov = [], []
    for bar, stem, path, corner, req in BARS:
        run = os.path.join(REPO, "log", "host_bw_lat", f"{stem}_{PASS}")
        man = json.load(open(os.path.join(run, "manifest.json")))
        assert man.get("probe_op") == "nt", f"{run}: probe_op is not nt"
        assert man.get("probe_fence") == "mfence", f"{run}: not MFENCE-fenced"
        assert man.get("uncore_pinned"), f"{run}: uncore not pinned"
        assert man.get("cha_group") == PASS, f"{run}: wrong CHA pass"
        r, p50, reps = solo_row(run)
        ins, occ = float(r["tor_inserts"]), float(r["tor_occupancy"])
        per_op = ins / float(r["victim_samples"])
        # THE GATE: one TOR entry per operation, or the residency is a window
        # average over several requests and not one entry's lifetime.
        assert 0.97 <= per_op <= 1.03, f"{run}: {per_op:.3f} inserts per op"
        res_ns = occ / ins / UNCORE_GHZ
        # THE NESTED ENTRY (2026-09-05): one TOR entry per op on the OTHER
        # socket, or the mark would be a window average of somebody else's
        # traffic.  The S0 IPQ sum carries S0's ambient snoops too (0.20-0.29
        # per op, the S0->S1 direction of the same run), so its gate is wider.
        parts = []
        for stem, kind, cls in NESTED[bar]:
            nrun = os.path.join(REPO, "log", "host_bw_lat", stem)
            nres, nper, _n = nested_entry(nrun, kind)
            lo, hi = (0.97, 1.10) if kind == "rs_ipq" else (0.97, 1.03)
            assert lo <= nper <= hi, f"{nrun}: {nper:.3f} {cls} inserts per op"
            parts.append((cls, nres, nper, os.path.relpath(nrun, REPO)))
        nested_ns = sum(x[1] for x in parts)
        nested_at = " + ".join(f"{cls} @S0" for cls, *_ in parts) + \
            (" (all CHAs)" if NESTED[bar][0][1] == "rs_ipq" else " C15")
        out.append(dict(bar=bar, requester=req, opcode="NTW", path=path,
                        corner=corner, frame="host TSC",
                        measured=round(p50, 1),
                        measured_reps="+".join(f"{v:.1f}" for v in reps),
                        tor_res_ns=round(res_ns, 1),
                        tor_inserts_per_op=round(per_op, 4),
                        tor_res_at=f"{PASS} @S{r['victim_socket']}"
                                   f"C{man.get('probe_cha')}",
                        run=os.path.relpath(run, REPO),
                        nested_res_ns=round(nested_ns, 1),
                        nested_ins_per_op="+".join(f"{x[2]:.3f}" for x in parts),
                        nested_res_at=nested_at,
                        nested_run="+".join(x[3] for x in parts),
                        nested_rrq_ns=next((round(x[1], 1) for x in parts
                                            if x[0] == "RRQ"), ""),
                        nested_wbq_ns=next((round(x[1], 1) for x in parts
                                            if x[0] == "WBQ"), "")))
        prov.append(dict(bar=bar, run=os.path.relpath(run, REPO),
                         result_sha256=sha(os.path.join(run, "result.csv")),
                         probe_op=man.get("probe_op"),
                         probe_fence=man.get("probe_fence"),
                         victim_cpu=r["victim_cpu"],
                         victim_target=r["victim_target"],
                         victim_ws_bytes=r["victim_ws_bytes"],
                         victim_samples=r["victim_samples"],
                         solo_p50_per_rep=reps,
                         nested=[dict(cls=c, res_ns=round(v, 2),
                                      ins_per_op=round(q, 4), run=rr)
                                 for c, v, q, rr in parts],
                         msr_1a4_before_run=man.get("msr_1a4_before_run"),
                         uncore_pinned=man.get("uncore_pinned")))
    p = os.path.join(DATA, "nt_bars.csv")
    with open(p, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(out[0].keys()))
        w.writeheader()
        for row in out:
            w.writerow(row)
    print(f"wrote {p}")
    for row in out:
        print(f"  {row['bar']:<14} path {row['path']}  measured "
              f"{row['measured']:6.1f} ns   TOR {row['tor_res_ns']:6.1f} ns "
              f"@ {row['tor_inserts_per_op']:.3f} inserts/op   nested "
              f"{row['nested_res_ns']:5.1f} ns ({row['nested_res_at']}, "
              f"{row['nested_ins_per_op']} ins/op)")
    git = subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                         capture_output=True, text=True).stdout.strip()
    j = os.path.join(DATA, "provenance_nt.json")
    json.dump({"frozen_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
               "git_sha": git,
               "frozen_by": "doc/writing/plots/path2/breakdown/extract_nt_bars.py",
               "quantity": "unloaded p50 of a fenced non-temporal store "
                           "(MOVNT x2 + MFENCE), the probe alone on the box",
               "instrument": "bin/host_bw_lat_probe --victim-op nt "
                             "(HBL_VOP_NT); NOT the cacheline_state_lat sweep "
                             "the other twelve bars come from",
               "uncore_ghz": UNCORE_GHZ,
               "no_model": "an NT store reads no directory (GDir Lkup does not "
                           "apply) and takes no ownership (Own does not "
                           "apply); the canon left is TOR Insertion 22, 15 % "
                           "of the Path-2 measurement.  Since 2026-09-05 "
                           "breakdown/path24 splits the bar by the AUTHOR'S "
                           "HYPOTHESIS (breakdown/hypothesis_segments.csv), "
                           "not by a model frozen here",
               "nested": "the OTHER socket's TOR entry per op, drawn as the "
                         "lower I-mark in breakdown/path24: Path 2 = S0's "
                         "IPQ entry (the snoop the S1 home sends), Path 4 = "
                         "the S0 home's RRQ + WBQ entries, order unknown; "
                         "doc/opened_issues/ntw_breakdown.md",
               "runs": prov}, open(j, "w"), indent=2)
    print(f"wrote {j}")


if __name__ == "__main__":
    main()
