#!/usr/bin/env python3
"""
extract_hostbwlat_nopf -- freeze the `host_bw_lat` prefetch-OFF self-load
ladders that Path 2 and Path 4 draw their HOST curves from.

WHY THIS INSTRUMENT AND NOT THE ONE ALREADY IN data/.
`data/summary_gdir_{intraC,interC}.csv`'s `unrel_rd` curve is
`home_interf_probe` (2026-08-20): IntraC 103.5 -> 222.5 ns at 128 GiB/s,
InterC 164.3 -> 327.6 at 90.0.  The queue-bar figure that decomposes the TOP of
this curve is `host_bw_lat_probe` (2026-09-02, prefetchers off): 93 -> 379.2 on
Path 2 and 140.6 -> 572.3 on Path 4.  **At the same bandwidth the two tops
differ by 1.7x** (`../README.md`), so drawing the curve with one instrument and
its decomposition with the other would make "the queue bar is the top of this
curve" false.  Round-2 work order decision 8 settles it: the curve moves to the
`host_bw_lat` family, the same family as the bar.

The 1.7x itself is NOT explained here.  The two instruments differ in pressure
thread count (31 vs 16), in victim shape and in date; `log.md` records the gap
as open.  The old CSVs stay in `data/` unplotted so the comparison stays
reproducible.

RUNS (all `git_sha = b920981b`, `prefetch = off`, `msr_1a4_before_run = 0x2f`,
31 pressure threads, victim cpu 32, 512-hop random pointer chase):

    Path 2 -- pressure and victim both on node 1 (host socket 1)
      nopf_coarse2   targets 0 25 50 ... 200 + unpaced, 3 reps
      nopf_refine1   targets 0 20 25 ... 80,           5 reps
      nopf_lowband   targets 2 5 10 15 20,             3 reps
    Path 4 -- pressure and victim on node 0, cores on socket 1
      nopf_s1cpu_s0mem      targets 2 5 ... 40 + unpaced, 3 reps
      nopf_s1cpu_s0mem_hi   targets 45 50 ... 85,         3 reps

MERGE RULE.  One row per distinct target.  A target measured in two runs takes
the run with more reps (`refine1`'s 5 beat `coarse2`'s 3); the loser's rows are
recorded in provenance under `dropped_duplicate_targets` and never averaged in,
because the two runs are different populations.  x is the MEDIAN achieved
bandwidth of that target's reps, y the MEDIAN `lat_p50_ns`.

THE BAND IS ACROSS REPS, NOT ACROSS SAMPLES, and that is a real difference from
the `ldir` / `gdir` families this figure sits beside.  `host_bw_lat_probe`
writes p50 / p95 / p99 / mean per cell and no sample vector, so there is no
sample-level p25/p75 to take.  Three to five reps give a narrow band (0-4 ns on
most rungs); it is drawn so the reader is not told the point is exact, and both
`caption.md` and `log.md` say which quantity it is.

THE SATURATED TAIL IS NOT PLOTTED TWICE.  Path 2's targets 150 / 175 / 200 all
achieve ~125.3 GiB/s -- the ladder ran past the ceiling -- so they land on top
of the 125 rung and of `unpaced`.  They stay in the CSV with
`saturated_target = 1` and the plot script keeps only the highest-achieved of a
saturated group, which is what `unpaced` is.

WRITE LADDER.  This also freezes the write self-load into
`hostbwlat_p{2,4}_wb.csv`, NINE rungs at k/8 of each path's own achieved
writeback ceiling.  Since 2026-09-03 the plotted ladder is the SAME-OP one
(`wbladder_s{1,0}mem_20260903`): the pressure is the probe's own
seed-then-flush loop, so this figure's Self-Load BW axis means what it says.
The NT-store ladder (`wrladder_s{1,0}mem_20260902_211618`) is still frozen
into `hostbwlat_p{2,4}_wr.csv` and is NOT plotted -- see WB_LADDERS' comment
for why, and doc/opened_issues/wr_selfload/README.md 2b vs 2e for the two
results side by side.  Both reduce with
`python/experiments/host_bw_lat/reduce_wr_selfload.py`; their p25/p75 ARE
sample-level, so the CSV also carries `stall_frac` (the share of samples above
3x that run's own parked p50) -- 83 % at the NT ceiling, 0.06 % at the
same-op one.

    python3 extract_hostbwlat_nopf.py            # read + write, both paths
    python3 extract_hostbwlat_nopf.py --dry-run  # print, write nothing
"""
import argparse
import csv
import hashlib
import json
import os
import statistics as st
import subprocess
import sys
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.dirname(HERE)))))
LOG = os.path.join(REPO, "log", "host_bw_lat")
DATA = os.path.join(HERE, "data")

GIB_TO_GB = 1.073741824          # host CSVs are GiB/s; the figure's x is GB/s

READ_LADDERS = {
    "p2": dict(runs=["nopf_coarse2", "nopf_refine1", "nopf_lowband"],
               node="pressure node 1, victim node 1 (host socket 1)"),
    "p4": dict(runs=["nopf_s1cpu_s0mem", "nopf_s1cpu_s0mem_hi"],
               node="pressure node 0, victim node 0, cores on socket 1"),
}
# NINE RUNGS, NOT THREE.  The 21:16 ladder replaces the 06:44 three-point run
# (`wrdecomp_s{1,0}mem_20260902_analysis`) that this freeze first used.  Three
# points -- parked, half, ceiling -- put one sample before the knee and one
# after it, so the dashed line between them was interpolation across the only
# interesting part of the curve.  Nine rungs at k/8 of each path's own achieved
# write ceiling show the shape: Path 2 sits between 103 and 113.5 ns out to
# 63.9 GiB/s, which is 63 % of its write ceiling, and only then goes 161, 392,
# 533.  Same instrument, same day, same probe; the two runs' ceiling rows agree
# to 1 ns (533 against 534) and 0.16 GiB/s, so the queue-bar figure -- which
# still decomposes the older run's ceiling -- is still decomposing this curve's
# top.
WRITE_LADDERS = {
    "p2": "wrladder_s1mem_20260902_211618_analysis",
    "p4": "wrladder_s0mem_20260902_211618_analysis",
}
# THE SAME-OP LADDER, and the one the figure actually draws since 2026-09-03.
# This figure's x axis is labelled SELF-LOAD BW, and self-load is defined as
# the pressure being the probe's own operation (understanding/log.md 1.1,
# ds doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md 0).  The ladders above
# do not satisfy that: their pressure is a full-line NT store while the probe
# times a CLFLUSH writeback, so their x is the bandwidth of a DIFFERENT
# request from the one on the y axis.  These ladders drive the path with the
# probe's own seed-then-flush loop.
#
# THE PRICE, AND IT IS VISIBLE IN THE FIGURE: a writeback stream cannot reach
# read bandwidth.  CLFLUSH is architecturally ordered against other CLFLUSHes,
# so 31 cores deliver 15.8 GiB/s on Path 2 and 7.6 on Path 4 -- a seventh and
# a tenth of the NT ceilings -- and the Host W curve stops there.  Where it
# reaches, it is FLAT: 104 -> 101 ns and 227 -> 224.  Both facts are the
# result; drawing the longer NT curve instead would trade a true short curve
# for a false long one.
WB_LADDERS = {
    "p2": "wbladder_s1mem_20260903_analysis",
    "p4": "wbladder_s0mem_20260903_analysis",
}

READ_COLS = ["target_gib_s", "x_gib_s", "x_gb_s", "y_p50_ns", "y_p25_ns",
             "y_p75_ns", "y_p95_ns", "solo_p50_ns", "n_reps",
             "saturated_target", "run_id"]
WRITE_COLS = ["target_gib_s", "x_gib_s", "x_gb_s", "y_p50_ns", "y_p25_ns",
              "y_p75_ns", "y_p95_ns", "stall_frac", "n_reps", "run_id"]


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def git_sha():
    try:
        return subprocess.check_output(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"]).decode().strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def q(vals, p):
    """The p-quantile of a small sample, linear interpolation, no numpy."""
    v = sorted(vals)
    if len(v) == 1:
        return v[0]
    k = (len(v) - 1) * p
    lo, hi = int(k), min(int(k) + 1, len(v) - 1)
    return v[lo] + (v[hi] - v[lo]) * (k - lo)


def read_run(run):
    """-> {target: [row, ...]} for the valid rows of one result.csv."""
    path = os.path.join(LOG, run, "result.csv")
    if not os.path.exists(path):
        sys.exit("REFUSED: %s is not on disk -- the freeze cites runs that "
                 "must still be there (dataindex_scan.py --check)" % path)
    by = {}
    for r in csv.DictReader(open(path)):
        if r["valid"] != "1":
            continue
        by.setdefault(float(r["target_bw_gib_s"]), []).append(r)
    return by


def manifest(run):
    path = os.path.join(LOG, run, "manifest.json")
    return json.load(open(path)) if os.path.exists(path) else {}


def freeze_read(tag):
    spec = READ_LADDERS[tag]
    # target -> (run, rows); more reps wins, so refine1 (5) beats coarse2 (3)
    best, dropped = {}, []
    for run in spec["runs"]:
        for target, rows in read_run(run).items():
            if target in best and len(best[target][1]) >= len(rows):
                dropped.append(dict(target=target, run=run, reps=len(rows),
                                    kept=best[target][0]))
                continue
            if target in best:
                dropped.append(dict(target=target, run=best[target][0],
                                    reps=len(best[target][1]), kept=run))
            best[target] = (run, rows)

    out = []
    if 0.0 not in best:
        # THE PARKED POINT.  Path 4's ladder starts at target 2 and never
        # measures a 0-rung, but every cell measures `solo_before` -- the same
        # probe on the same core with the pressure threads not started -- which
        # IS the parked latency.  Path 2 measures both and they agree exactly
        # (rung 0 = 92.5, solo_before = 92.5), which is the check that licenses
        # substituting one for the other here.
        run, rows = sorted(best.items())[0][1][0], \
            [r for _t, (_run, rs) in sorted(best.items()) for r in rs]
        solo = [float(r["solo_before_p50_ns"]) for r in rows]
        out.append(dict(target_gib_s="0.0", x_gib_s="0.0000", x_gb_s="0.0000",
                        y_p50_ns="%.1f" % st.median(solo),
                        y_p25_ns="%.1f" % q(solo, 0.25),
                        y_p75_ns="%.1f" % q(solo, 0.75),
                        y_p95_ns="", solo_p50_ns="%.1f" % st.median(solo),
                        n_reps=len(solo), saturated_target=0,
                        run_id="solo_before(%s)" % run))
    for target in sorted(best):
        run, rows = best[target]
        ach = [float(r["achieved_bw_gib_s"]) for r in rows]
        p50 = [float(r["lat_p50_ns"]) for r in rows]
        p95 = [float(r["lat_p95_ns"]) for r in rows]
        solo = [float(r["solo_before_p50_ns"]) for r in rows]
        x = st.median(ach)
        # "saturated_target": the pacer asked for more than the path can give,
        # so this rung is a duplicate of the ceiling rather than a new point
        sat = 1 if (target > 0 and x < target * 0.98) else 0
        out.append(dict(target_gib_s="%.1f" % target,
                        x_gib_s="%.4f" % x,
                        x_gb_s="%.4f" % (x * GIB_TO_GB),
                        y_p50_ns="%.1f" % st.median(p50),
                        y_p25_ns="%.1f" % q(p50, 0.25),
                        y_p75_ns="%.1f" % q(p50, 0.75),
                        y_p95_ns="%.1f" % st.median(p95),
                        solo_p50_ns="%.1f" % st.median(solo),
                        n_reps=len(rows), saturated_target=sat, run_id=run))
    return out, dropped


def freeze_write(tag, ladders=None):
    run = (ladders or WRITE_LADDERS)[tag]
    path = os.path.join(LOG, run, "wr_decomp_summary.csv")
    if not os.path.exists(path):
        return None, None
    out = []
    for r in csv.DictReader(open(path)):
        x = float(r["ach_gib_s"])
        out.append(dict(target_gib_s="%.1f" % float(r["target"]),
                        x_gib_s="%.4f" % x,
                        x_gb_s="%.4f" % (x * GIB_TO_GB),
                        y_p50_ns="%.1f" % float(r["p50"]),
                        y_p25_ns="%.1f" % float(r["p25"]),
                        y_p75_ns="%.1f" % float(r["p75"]),
                        y_p95_ns="%.1f" % float(r["p95"]),
                        stall_frac="%.4f" % float(r["stall_frac"]),
                        n_reps=3, run_id=run))
    out.sort(key=lambda d: float(d["x_gib_s"]))
    return out, path


def write_csv(path, cols, rows, dry):
    if dry:
        print("  would write %s (%d rows)" % (os.path.relpath(path, HERE),
                                              len(rows)))
        return
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=cols)
        w.writeheader()
        w.writerows(rows)
    print("  wrote %s (%d rows)" % (os.path.relpath(path, HERE), len(rows)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--no-write-ladder", action="store_true",
                    help="freeze only the read curves")
    a = ap.parse_args()

    # F16: the iMC dual-handle audit.  All five nopf runs predate the fix, so
    # every absolute uncore_imc count in them is low by 4/6.  Nothing this
    # figure DRAWS is affected -- x and y are software timing -- but the
    # provenance has to say so, because the same CSVs carry the counter
    # columns and the next reader will reach for them.
    imc_mux = dict(
        audit="doc/opened_issues/host_bw_lat/imc_mux_audit.md",
        verdict="affected (rpq_witness present, imc_mux_frac absent)",
        runs=["log/host_bw_lat/nopf_coarse2", "log/host_bw_lat/nopf_refine1",
              "log/host_bw_lat/nopf_lowband",
              "log/host_bw_lat/nopf_s1cpu_s0mem",
              "log/host_bw_lat/nopf_s1cpu_s0mem_hi"],
        factor=1.5,
        factor_is="a MODEL, not a measurement: raw/ never recorded the perf "
                  "timing fields, so no affected run can be rescaled exactly. "
                  "18 later runs measure imc_mux_frac at 0.66667 +- 0.00002",
        affected_columns=["imc_cas_rd", "imc_cas_wr", "rpq_inserts",
                          "rpq_occupancy", "wpq_inserts",
                          "solo_cas_per_hop", "cas_rd/op"],
        unaffected=["achieved_bw_gib_s", "lat_p50_ns", "lat_p95_ns",
                    "delta_p50_ns", "solo_before_p50_ns",
                    "rpq_occupancy / rpq_inserts (same-handle ratio)",
                    "every tor_*, cha_ev*, vcore_* column"],
        drawn_here="NONE of the affected columns.  x is achieved_bw_gib_s and "
                   "y is lat_p50_ns; the frozen CSVs carry no iMC column at "
                   "all.  A witness strip built on these runs would need the "
                   "x1.5 factor and the word ESTIMATE")
    prov = dict(imc_mux_estimate=imc_mux,
                generated_utc=datetime.now(timezone.utc).isoformat(),
                git_sha=git_sha(), instrument="bin/host_bw_lat_probe",
                why=("decision 8 of the round-2 work order: the Path 2 / Path 4 "
                     "host self-load curve must come from the same instrument "
                     "as the queue bar that decomposes its top; the "
                     "home_interf_probe curve in summary_gdir_*.csv reads "
                     "1.7x higher at the same bandwidth and stays unplotted"),
                band="across reps (3-5), NOT across samples: this probe writes "
                     "no per-sample vector",
                paths={})

    for tag in ("p2", "p4"):
        print("%s:" % tag)
        rows, dropped = freeze_read(tag)
        write_csv(os.path.join(DATA, "hostbwlat_%s.csv" % tag),
                  READ_COLS, rows, a.dry_run)
        runs = {}
        for run in READ_LADDERS[tag]["runs"]:
            m = manifest(run)
            # `dir` carries the repo-relative run directory as a VALUE, not
            # only as the key: dataindex_scan.py walks dict VALUES looking for
            # "log/..." strings, so a run named only by its key is invisible to
            # --check and would never be reported when it leaves the disk.
            runs[run] = dict(
                dir=os.path.relpath(os.path.join(LOG, run), REPO),
                sha256=sha256(os.path.join(LOG, run, "result.csv")),
                git_sha=m.get("git_sha"), prefetch=m.get("prefetch"),
                msr_1a4_before_run=m.get("msr_1a4_before_run"),
                pressure_threads=m.get("pressure_workers"),
                victim_target=m.get("victim_target"), reps=m.get("reps"),
                targets=m.get("targets"), date=m.get("date"))
        entry = dict(topology=READ_LADDERS[tag]["node"], read_runs=runs,
                     read_rungs=len(rows),
                     dropped_duplicate_targets=dropped)

        if not a.no_write_ladder:
            # The SAME-OP ladder is what the figure draws; the NT one is kept
            # frozen beside it, unplotted, so the comparison in
            # wr_selfload/README.md 2b stays reproducible from data/.
            wbrows, wbpath = freeze_write(tag, WB_LADDERS)
            if wbrows:
                write_csv(os.path.join(DATA, "hostbwlat_%s_wb.csv" % tag),
                          WRITE_COLS, wbrows, a.dry_run)
                entry["write_run"] = dict(
                    source=os.path.relpath(wbpath, REPO),
                    sha256=sha256(wbpath), rungs=len(wbrows),
                    band="SAMPLE-level p25/p75 from the occ group's sample "
                         "vectors (wr_selfload/README.md 6.2)",
                    note="SAME-OP self-load (--pressure-dir wb): the pressure "
                         "is the probe's own seed-then-flush loop, so the x "
                         "axis and the y axis describe one request.  Nine "
                         "rungs at k/8 of this path's own achieved WRITEBACK "
                         "ceiling, which is 15.8 / 7.6 GiB/s -- CLFLUSH's own "
                         "ordering limit, not the path's.  Results: "
                         "doc/opened_issues/wr_selfload/README.md 2e")
            else:
                entry["write_run"] = None
            wrows, wpath = freeze_write(tag)
            if wrows:
                write_csv(os.path.join(DATA, "hostbwlat_%s_wr.csv" % tag),
                          WRITE_COLS, wrows, a.dry_run)
                entry["write_run_nt_superseded"] = dict(
                    source=os.path.relpath(wpath, REPO),
                    sha256=sha256(wpath), rungs=len(wrows),
                    note="NOT PLOTTED since 2026-09-03.  The NT-store "
                         "pressure ladder: same probe, but the load is a "
                         "different opcode from the probe's writeback, so its "
                         "x is not this figure's Self-Load BW.  Kept frozen "
                         "for wr_selfload/README.md 2b")
        prov["paths"][tag] = entry

    if not a.dry_run:
        with open(os.path.join(DATA, "provenance_hostbwlat_nopf.json"), "w") as fh:
            json.dump(prov, fh, indent=1, sort_keys=True)
        print("wrote data/provenance_hostbwlat_nopf.json")
    return 0


if __name__ == "__main__":
    sys.exit(main())
