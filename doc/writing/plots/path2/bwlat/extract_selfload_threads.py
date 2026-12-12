#!/usr/bin/env python3
"""
File: doc/writing/plots/path2/bwlat/extract_selfload_threads.py

FREEZE THE THREAD LADDER into the six CSVs the Path 2 / Path 4 bw-lat figure
draws its three host curves from.

    data/selfload_p2_rd.csv   data/selfload_p2_nt.csv   data/selfload_p2_wb.csv
    data/selfload_p4_rd.csv   data/selfload_p4_nt.csv   data/selfload_p4_wb.csv
    data/provenance_selfload_threads.json

Source: `log/host_bw_lat/selfload_{arm}_{stamp}_analysis/selfload_summary.csv`,
written by `python/experiments/host_bw_lat/reduce_selfload_ladder.py`.
Design spec: `doc/specs/2026-09-03-host-selfload-threads-ds.zh.md`.
Results:     `doc/opened_issues/host_selfload/README.md`.

WHY THIS REPLACES `extract_hostbwlat_nopf.py` FOR THE HOST CURVES.  Three
things change, and each one was a stated limitation of the frozen data it
supersedes:

  1. THE X AXIS IS NOW LOAD, NOT A PACER'S TARGET.  The old ladders commanded a
     bandwidth with a wave pacer, so a rung below the ceiling was half a period
     saturated and half a period idle.  Here the rung is a THREAD COUNT and the
     x is what those threads delivered.

  2. THE READ CURVE IS FINALLY A SELF-LOAD.  `hostbwlat_p*.csv` timed a 512-hop
     random pointer chase under a sequential AVX2 stream -- a different
     instruction with a different outstanding count.  The thread ladder's probe
     runs the pressure kernel.

  3. ALL THREE BANDS ARE SAMPLE-LEVEL.  The old read CSV's p25/p75 were across
     3-5 REPETITIONS, because that probe wrote no per-sample vector; the write
     one's were sample-level.  Two different quantities under one I-bar.  Every
     band here comes from a 1 ns histogram of every sample in the window, so
     the three curves' bands mean the same thing.

THE THIRD CURVE.  `Host NT W` did not exist before: the NT ladder was frozen
(`hostbwlat_p*_wr.csv`) and deliberately NOT drawn, because its pressure was an
NT store while its probe timed a CLFLUSH -- x and y described different
requests.  In the thread ladder the NT probe IS an NT store, so the curve is
admissible on this axis for the first time.  Its y ends at GO (the CHA has
taken the store), which is NOT the `wb` curve's completion point; the caption
must say so.

    python3 extract_selfload_threads.py --stamp <stamp>
    python3 extract_selfload_threads.py --stamp <stamp> --dry-run
"""
import argparse
import csv
import hashlib
import json
import os
import subprocess
import sys
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.dirname(HERE)))))
LOG = os.path.join(REPO, "log", "host_bw_lat")
DATA = os.path.join(HERE, "data")

GIB_TO_GB = 1.073741824          # the summary is GiB/s; the figure's x is GB/s

# The figure's panel name -> the reducer's arm name.
ARM = {"p2": "s1mem", "p4": "s0mem"}
TOPOLOGY = {"p2": "pressure and probe on socket 1, DRAM on node 1",
            "p4": "pressure and probe on socket 1, DRAM on node 0"}
KERNELS = ["rd", "nt", "wb"]

# The four columns plot_gdir_bwlat.py's `hostnopf` branch reads, plus the
# provenance a reader of data/ needs to know what the point IS.  The loader
# uses x_gb_s / y_p50_ns / y_p25_ns / y_p75_ns and ignores the rest.
COLS = ["threads", "x_gib_s", "x_gb_s", "x_press_gib_s", "x_probe_gib_s",
        "y_p50_ns", "y_p25_ns", "y_p75_ns", "y_p95_ns", "stall_frac",
        "frame_ns", "core_ns", "core_src", "own_res_ns", "x_res_ns",
        "probe_cha", "family_m", "ncells", "nvalid",
        # appended 2026-09-04 (author): the curve's y IS THIS COLUMN now --
        # the probe's arithmetic mean over every sample in the window
        # (summary `mean`, itself the median over the rung's reps).  The
        # p25/p75 band is unchanged and stays sample-level, so the marker can
        # sit outside its own band on a right-tailed rung; that is the
        # statistic, not a drawing error.  y_p50_ns is kept for the record.
        "y_mean_ns"]


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def git_sha():
    try:
        return subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                              capture_output=True, text=True).stdout.strip()
    except OSError:
        return ""


def fnum(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def summary_path(tag, stamp):
    return os.path.join(LOG, f"selfload_{ARM[tag]}_{stamp}_analysis",
                        "selfload_summary.csv")


def freeze(tag, kernel, stamp):
    """One (panel, kernel) curve, ascending in x."""
    p = summary_path(tag, stamp)
    if not os.path.exists(p):
        return [], p
    rows = []
    with open(p, newline="") as fh:
        for r in csv.DictReader(fh):
            if r.get("kernel") != kernel or r.get("arm") != ARM[tag]:
                continue
            x = fnum(r.get("ach_total_gib_s"))
            y = fnum(r.get("p50"))
            ymean = fnum(r.get("mean"))
            lo, hi = fnum(r.get("p25")), fnum(r.get("p75"))
            # A rung with no x or no y is not a point.  It is NOT written as a
            # zero: the loader's _finite() would draw it at the origin.
            if x is None or y is None:
                continue
            rows.append({
                "threads": r.get("threads"),
                "x_gib_s": "%.4f" % x,
                # THE FIGURE'S x IS GB/s.  The ds's achieved_total is GiB/s and
                # includes the probe's own bytes (its blind spot 10); the probe
                # is serialized so that share is small, but it is real load and
                # dropping it would put the curve slightly left of the traffic
                # that produced it.
                "x_gb_s": "%.4f" % (x * GIB_TO_GB),
                "x_press_gib_s": r.get("ach_press_gib_s", ""),
                "x_probe_gib_s": r.get("probe_gib_s", ""),
                "y_p50_ns": "%.1f" % y,
                "y_p25_ns": "" if lo is None else "%.1f" % lo,
                "y_p75_ns": "" if hi is None else "%.1f" % hi,
                "y_p95_ns": r.get("p95", ""),
                "stall_frac": r.get("stall_frac", ""),
                "frame_ns": r.get("frame_ns", ""),
                "core_ns": r.get("core_ns", ""),
                "core_src": r.get("core_src", ""),
                "own_res_ns": r.get("own_res", ""),
                "x_res_ns": r.get("x_res", ""),
                "probe_cha": r.get("probe_cha", ""),
                "family_m": r.get("family_m", ""),
                "ncells": r.get("ncells", ""),
                "nvalid": r.get("nvalid", ""),
                "y_mean_ns": "" if ymean is None else "%.1f" % ymean,
            })
    # RUNG ORDER, not x order.  Past the knee the curve bends back -- more
    # threads deliver LESS bandwidth at higher latency -- and the figure draws
    # the line in the order these rows appear, so this order IS the
    # trajectory.  Sorting by x here would turn the interesting end of every
    # curve into a fold.
    rows.sort(key=lambda r: int(r["threads"]))
    return rows, p


def write_csv(path, rows, dry):
    if dry:
        print("  would write %s (%d rows)" % (os.path.relpath(path, REPO),
                                              len(rows)))
        return
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)
    print("  wrote %s (%d rows)" % (os.path.relpath(path, REPO), len(rows)))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[3])
    ap.add_argument("--stamp", required=True,
                    help="the campaign stamp: log/host_bw_lat/"
                         "selfload_<arm>_<stamp>_analysis/")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    prov = dict(generated_utc=datetime.now(timezone.utc).isoformat(),
                git_sha=git_sha(),
                instrument="bin/host_bw_lat_probe --threads",
                design_spec="doc/specs/2026-09-03-host-selfload-threads-ds.zh.md",
                results="doc/opened_issues/host_selfload/README.md",
                why=("the pacer is gone: the rung is a THREAD COUNT and the x "
                     "axis is what those threads delivered, so no rung is a "
                     "burst average.  The probe runs the pressure's own "
                     "kernel, so x and y describe one request on all three "
                     "curves"),
                y_is=("y_mean_ns since 2026-09-04 (author): the probe's "
                      "arithmetic mean over every sample in the window, "
                      "medianed over the rung's reps.  y_p50_ns is kept "
                      "beside it for the record and is not drawn"),
                band=("SAMPLE-level p25/p75 from a 1 ns histogram of every "
                      "sample in the window -- the same quantity on all three "
                      "curves, unlike the superseded freeze where the read "
                      "band was across repetitions"),
                nt_completion=("the nt curve's y ends when MFENCE releases, "
                               "i.e. at the streaming store's global "
                               "observation, NOT at the media.  It is not the "
                               "wb curve's completion point"),
                paths={})

    missing = 0
    for tag in ("p2", "p4"):
        print("%s (%s):" % (tag, ARM[tag]))
        entry = dict(topology=TOPOLOGY[tag], kernels={})
        for kernel in KERNELS:
            rows, src = freeze(tag, kernel, a.stamp)
            if not rows:
                print("  (no %s rows in %s)" % (kernel,
                                                os.path.relpath(src, REPO)))
                entry["kernels"][kernel] = None
                missing += 1
                continue
            write_csv(os.path.join(DATA, "selfload_%s_%s.csv" % (tag, kernel)),
                      rows, a.dry_run)
            entry["kernels"][kernel] = dict(
                source=os.path.relpath(src, REPO), sha256=sha256(src),
                rungs=len(rows),
                x_range_gb_s=[float(rows[0]["x_gb_s"]),
                              float(rows[-1]["x_gb_s"])],
                y_range_ns=[float(rows[0]["y_mean_ns"] or "nan"),
                            float(rows[-1]["y_mean_ns"] or "nan")],
                y_p50_range_ns=[float(rows[0]["y_p50_ns"]),
                                float(rows[-1]["y_p50_ns"])])
        prov["paths"][tag] = entry

    if not a.dry_run:
        with open(os.path.join(DATA, "provenance_selfload_threads.json"),
                  "w") as fh:
            json.dump(prov, fh, indent=1, sort_keys=True)
        print("wrote data/provenance_selfload_threads.json")
    if missing:
        print("\n%d of 6 curves have no data yet -- the figure draws what "
              "exists and the footnote says what it dropped." % missing)
    return 0


if __name__ == "__main__":
    sys.exit(main())
