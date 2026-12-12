#!/usr/bin/env python3
"""
File: doc/writing/plots/path2/saturation/extract_selfload_saturation.py

FREEZE THE HOST SERIES OF THE PATH 2 / PATH 4 SATURATION FIGURE FROM THE
THREAD LADDER -- the same run, the same stamp, the same rows the bw-lat curve
(../bwlat/extract_selfload_threads.py) and the queue bar
(../../path1/queue_bar/extract_queue_bar_threads.py) freeze.

    data/host_selfload.csv
    data/provenance_selfload.json

WHY (user 2026-09-04; ds 2026-09-03 rev 2 section 1 item 6; figure_plan
decision 12).  saturation, bwlat and queue_bar describe ONE thing -- the host's
own traffic driving this path to its ceiling -- and until this file they did
not share an instrument: the host curves here came from `bw_run --cold-pass`
(512 MiB flush-and-reread, log/bw_hdm_coldsat_v1 and log/wr_saturation) while
the other two came from `host_bw_lat_probe --threads`.  On Path 4 the two
instruments' read ceilings differ 1.5x (62 against 98 GB/s: the cold pass makes
the far home write once per line read; the ladder's steady stream does not),
and the float's panels (c) and (d) contradicted each other.  From this freeze
on, the three slots' host series come from one stamp.

WHAT A ROW IS.  One (arm, kernel, N): x = N pressure threads, y = the delivered
total in GB/s (the reducer's `ach_total_gib_s`, the median over the rung's
reps, x 1.073741824 -- it INCLUDES the probe's own serialized share, ds blind
spot 10), band = the min/max of `achieved_total_gib_s` over the rung's usable
cells (every counter group of the rung, pooled as the reducer pools them),
plus the home iMC's CAS witnesses per
delivered line (`cas_rd_op`, `cas_wr_op`).  The parked rung (N = 0) is not a
saturation point and is left out.

THE SERIES NAMES follow the figure's legend vocabulary: `R` (rd), `NT W` (nt),
`W` (wb -- the same-operation write, seed + `CLFLUSH`, which is what the bw-lat
`Host W` curve and the queue bar are; it cannot reach the DRAM write ceiling,
ds blind spot 3).  The RFO + `CLFLUSHOPT` sweep that `W` used to be here
(38.6 / 28.6 GB/s) answers a different question and is quoted in prose from
doc/opened_issues/wr_saturation/README.md.

    python3 extract_selfload_saturation.py --stamp <stamp>
    python3 extract_selfload_saturation.py --stamp <stamp> --out-dir /tmp/x --dry-run
"""
import argparse
import csv
import hashlib
import importlib.util
import json
import os
import statistics
import subprocess
import sys
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.dirname(HERE)))))
LOG = os.path.join(REPO, "log", "host_bw_lat")
DATA = os.path.join(HERE, "data")
REDUCER = os.path.join(REPO, "python", "experiments", "host_bw_lat",
                       "reduce_selfload_ladder.py")

GIB_TO_GB = 1.073741824

# The figure's arm vocabulary (data/host_saturation.csv) -> the reducer's arm.
ARMS = [("intra-socket", "LS core -> LS DRAM", "s1mem"),
        ("inter-socket", "LS core -> RS DRAM (crosses UPI)", "s0mem")]
KERNELS = [("rd", "R"), ("nt", "NT W"), ("wb", "W")]

COLS = ["arm", "detail", "kernel", "series", "threads", "reps",
        "gib_s_median", "gb_s_median", "gb_s_min", "gb_s_max",
        "cas_rd_op", "cas_wr_op", "nvalid", "ncells"]


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def git_sha():
    try:
        return subprocess.run(["git", "-C", REPO, "rev-parse", "--short",
                               "HEAD"], capture_output=True,
                              text=True).stdout.strip()
    except OSError:
        return ""


def fnum(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def load_reducer():
    """The reducer itself: its cell-acceptance rule (`usable`), its group list
    and its run-directory naming, so the band is taken over EXACTLY the cells
    the summary's median was -- every counter group's cells of the rung, not
    only the occ run's (reduce_selfload_ladder.collect pools them all)."""
    spec = importlib.util.spec_from_file_location("reduce_selfload_ladder",
                                                  REDUCER)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def rep_band(red, kernel, red_arm, stamp):
    """{N: (min, max, ncells)} of achieved_total_gib_s over every usable cell
    of the rung, all groups pooled -- the reducer's own population."""
    by_n = {}
    used = []
    for g in red.ALL_GROUPS:
        d = red.run_dir(REPO, kernel, red_arm, stamp, g, False)
        p = os.path.join(d, "result.csv")
        if not os.path.exists(p):
            continue
        used.append(p)
        with open(p, newline="") as fh:
            for r in csv.DictReader(fh):
                if r.get("ladder_mode") != "threads" or not red.usable(r):
                    continue
                n = int(r.get("press_threads_active") or -1)
                x = fnum(r.get("achieved_total_gib_s"))
                if n < 0 or x is None:
                    continue
                by_n.setdefault(n, []).append(x)
    return {n: (min(xs), max(xs), len(xs)) for n, xs in by_n.items()}, used


def freeze(stamp, red):
    rows, sources = [], {}
    for arm, detail, red_arm in ARMS:
        summ = os.path.join(LOG, f"selfload_{red_arm}_{stamp}_analysis",
                            "selfload_summary.csv")
        if not os.path.exists(summ):
            print("  (no summary for %s: %s)" % (arm, os.path.relpath(summ, REPO)))
            continue
        sources[summ] = sha256(summ)
        with open(summ, newline="") as fh:
            srows = list(csv.DictReader(fh))
        for kernel, series in KERNELS:
            band, used = rep_band(red, kernel, red_arm, stamp)
            for rp in used:
                sources[rp] = sha256(rp)
            n_rows = 0
            for r in srows:
                if r.get("kernel") != kernel or r.get("arm") != red_arm:
                    continue
                n = int(r.get("threads") or 0)
                if n == 0:
                    continue                    # the parked rung: not a point
                x = fnum(r.get("ach_total_gib_s"))
                if x is None:
                    continue
                lo, hi, nreps = band.get(n, (x, x, 0))
                rows.append({
                    "arm": arm, "detail": detail, "kernel": kernel,
                    "series": series, "threads": n, "reps": nreps,
                    "gib_s_median": "%.4f" % x,
                    "gb_s_median": "%.4f" % (x * GIB_TO_GB),
                    "gb_s_min": "%.4f" % (lo * GIB_TO_GB),
                    "gb_s_max": "%.4f" % (hi * GIB_TO_GB),
                    "cas_rd_op": r.get("cas_rd_op", ""),
                    "cas_wr_op": r.get("cas_wr_op", ""),
                    "nvalid": r.get("nvalid", ""),
                    "ncells": r.get("ncells", ""),
                })
                n_rows += 1
            print("  %-12s %-5s %2d rungs" % (arm, series, n_rows))
    rows.sort(key=lambda r: (r["arm"], r["kernel"], r["threads"]))
    return rows, sources


def manifest_shape(stamp):
    """stripe_split / pool_bytes / ws_per_core from the rd occ run's manifest,
    so the provenance says which stripe shape produced the numbers."""
    for _, _, red_arm in ARMS:
        p = os.path.join(LOG, f"selfload_rd_{red_arm}_{stamp}_occ",
                         "manifest.json")
        if os.path.exists(p):
            try:
                m = json.load(open(p))
            except ValueError:
                continue
            return {k: m.get(k) for k in ("stripe_split", "pool_bytes",
                                          "ws_per_core_bytes",
                                          "stripe_bytes_by_rung", "git_sha")}
    return {}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[3])
    ap.add_argument("--stamp", required=True)
    ap.add_argument("--out-dir", default=DATA)
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    rows, sources = freeze(a.stamp, load_reducer())
    if not rows:
        print("REFUSED: no rows for stamp %s" % a.stamp)
        return 1
    out_csv = os.path.join(a.out_dir, "host_selfload.csv")
    prov = dict(
        generated_utc=datetime.now(timezone.utc).isoformat(),
        git_sha=git_sha(), stamp=a.stamp,
        instrument="bin/host_bw_lat_probe --threads (the self-load thread ladder)",
        design_spec="doc/specs/2026-09-03-host-selfload-threads-ds.zh.md (rev 2)",
        results="doc/opened_issues/host_selfload/README.md",
        shape=manifest_shape(a.stamp),
        sources={os.path.relpath(k, REPO): v for k, v in sources.items()},
        units=("GB/s (decimal) of DELIVERED lines, probe included; the "
               "reducer's ach_total_gib_s x 1.073741824.  `W` is the wb "
               "kernel: bytes FLUSHED, with an equal volume of RFO reads on "
               "the media (ds blind spot 9)"),
        band=("min/max of achieved_total_gib_s over every usable cell of the "
              "rung, all counter groups pooled -- the same population the "
              "reducer's median is over (`reps` counts those cells)"),
        why=("one instrument for saturation, bw-lat and queue bar (user "
             "2026-09-04; figure_plan decision 12).  Replaces "
             "host_saturation.csv (bw_run --cold-pass, 2026-08-11) and "
             "host_saturation_wr.csv (wr_saturation, 2026-09-02) as the "
             "figure's host source; both stay frozen and undrawn"),
        rows=len(rows))
    if a.dry_run:
        print("would write %s (%d rows) and provenance_selfload.json"
              % (os.path.relpath(out_csv, REPO), len(rows)))
        for r in rows:
            if r["kernel"] == "rd" or int(r["threads"]) in (1, 31):
                print("   ", {k: r[k] for k in ("arm", "series", "threads",
                                                "gb_s_median", "gb_s_min",
                                                "gb_s_max", "cas_rd_op",
                                                "cas_wr_op")})
        return 0
    os.makedirs(a.out_dir, exist_ok=True)
    with open(out_csv, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(os.path.join(a.out_dir, "provenance_selfload.json"), "w") as fh:
        json.dump(prov, fh, indent=1, sort_keys=True)
    print("wrote %s (%d rows) + provenance_selfload.json"
          % (os.path.relpath(out_csv, REPO), len(rows)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
