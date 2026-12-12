#!/usr/bin/env python3
"""
File: doc/writing/plots/path1/queue_bar/extract_queue_bar_threads.py

THE QUEUE BREAKDOWN AT THREE POINTS OF THE THREAD LADDER, for the two curves
that have a shape worth decomposing: `Host R` and `Host NT W`.

    data/segments_path2_threads.csv
    data/segments_path4_threads.csv
    data/provenance_threads.json

Source: log/host_bw_lat/selfload_{arm}_{stamp}_analysis/selfload_summary.csv
        (python/experiments/host_bw_lat/reduce_selfload_ladder.py)
Design spec: doc/specs/2026-09-03-host-selfload-threads-ds.zh.md
Results:     doc/opened_issues/host_selfload/README.md

WHICH THREE POINTS, AND WHY BY RULE.  On the bw-lat figure each of these two
curves traces a reverse "C": it runs right along the bottom, turns up, bulges
out at its widest bandwidth, and comes back left as the latency climbs.  Three
points describe that shape, and each is picked by a rule so the choice is
reproducible rather than an eyeball:

    bottom   argmax(GB/s per ns) -- the most efficient rung, where the curve
             stops buying bandwidth cheaply.  The bottom of the C.
    middle   the EARLIEST rung within 0.5 % of max(GB/s) -- the widest
             point, the bulge.  Past it, adding threads costs bandwidth AND
             latency.  (Was a bare argmax until 2026-09-04: on the rev-2
             ladder the far read's plateau is flat to 0.1 % from N = 12 to
             31, so argmax picked the TOP rung by noise, the middle and top
             rows collided and the plot stacked them into one bar.  0.5 % is
             the rung's rep-to-rep spread, so "within it" means "the same
             width"; the rule keeps N = 16 on the P2 read and N = 6 on both
             NT writes, and gives N = 12 on the P4 read.)
    top      argmax(p50)         -- the highest-latency rung, the top of the C.

On this campaign that rule gives N = 10 / 16 / 31 for the P2 read and
4 / 6 / 31 for the P2 NT write; the elbow it finds is the point a reader would
pick by eye from the curve, which is the test a rule like this has to pass.

NO `Core` SEGMENT, AND AN `Unknown` ONE (author, 2026-09-04: "把 core 拿掉，然后把
bar 到 mean 的那部分补成 unknown").  The Core this sheet used to carry was
`parked p50 - parked ia_res - parked ing_res`, and `ia_res` is the AGGREGATE-IA
TOR window: at the parked rung it holds every core's ambient requests beside
the probe's, so it reads about half the probe's own class window (P4 read
84.6 against 163.4 ns) and the subtraction inflated Core to 31 / 65 ns -- which
is exactly how far the P2 / P4 read bars overshot the probe's mean.  The
class-window rule the chain reducer uses gives a negative number on the reads
(the class window already exceeds the parked p50, the probe's p50 having its
fence frame subtracted), i.e. no Core at all.  So the bar is now IRQ + TOR
only, and the part of the probe's MEAN that no counter covers is drawn as one
segment, `unknown` = mean - (IRQ + TOR), in the reserved residual red.  Where
IRQ + TOR exceeds the mean there is no `unknown` and the tick falls inside the
bar.  The retired Core value is kept in each row's note for the record.

THE BAR IS THE AVERAGE REQUEST, NOT THE PROBE'S.  Every segment is a socket-
level counter window -- occupancy over inserts, Little's law -- so it is the
mean over EVERY request of that class in the window, which under load is
overwhelmingly the pressure's.  The probe's own p50 is drawn separately as a
black tick.  The gap between the two is the point of the figure and not an
error in it: see the note column of every row.

WHY NOT THE PROBE'S OWN WINDOW.  The ds asked for exactly that and the campaign
measured that this machine cannot give it.  `FILTER0.tid` gates TOR_INSERTS and
does NOT gate TOR_OCCUPANCY (0.00044 against the socket vs 0.38, from one
control register), so the tid pair counts one core's requests and times nobody's;
and the CHA-X difference has no resolution at load, because the probe is ~3 % of
the slice and its own working set perturbs the other 97 %.  Both facts are
recorded in the ds section 5.2.

WHY THE WRITE CURVE HAS NO WPQ SEGMENT.  The NT probe's MFENCE releases when the
store is globally observed -- the CHA has taken it -- and the iMC write queue
drains after that.  It is outside what the probe times, so drawing it inside the
bar would claim time the probe never waited.  Same decision, for the same
reason, as the knees variant's write rows.

    python3 extract_queue_bar_threads.py --stamp <stamp>
"""
import argparse
import csv
import json
import os
import sys
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.dirname(HERE)))))
DATA = os.path.join(HERE, "data")
LOG = os.path.join(REPO, "log", "host_bw_lat")

GBPS = 1.073741824                     # GiB/s -> GB/s
ARM = {2: "s1mem", 4: "s0mem"}
# The curve label the bw-lat figure uses, so the two figures name one thing
# the same way.
LABEL = {"rd": "Host R", "nt": "Host NT W"}
# Which iMC queue belongs inside each kernel's TOR window.  The read's RPQ is
# inside it; the write's WPQ is after it and is deliberately absent (see above).
NESTED_Q = {"rd": ("rpq", "rpq_res_ns")}
# The HOME CHA's own window on a cross-socket row (Path 4 only), and WHICH
# CLASS it arrives in depends on the kernel.  A read reaches the far home on
# the RRQ; a streaming store reaches it on the WBQ.  Until 2026-09-06 this
# file took `rrq_res` for BOTH kernels, so the Path 4 `Host NT W` rows drew
# the read-side window -- 11.9 / 16.5 / 96.5 ns, against the write's own
# 67.0 / 68.7 / 186.9 -- under a legend entry that said `Home RRQ`.  The
# chain extractor (extract_queue_bar_chain.py, NESTED_HOME) has had the
# per-kernel rule since it was written; this is the same rule, and the two
# sheets now agree on the P4 write rows to about 1 %.
NESTED_HOME = {"rd": ("home_rrq", "rrq_res"), "nt": ("home_wbq", "wbq_res")}

COLS = ["path", "bar", "actor", "segment", "kind", "ns", "total_ns",
        "unloaded_ns", "load_gb_s", "p25_ns", "p75_ns", "stall_frac",
        "source", "note", "probe_p50_ns", "threads", "point",
        # appended 2026-09-04 (author): THE TICK IS THE PROBE'S MEAN now, so
        # a mean bar is read against a mean marker.  probe_p50_ns stays for
        # the record; the point rule (bottom/middle/top) still selects on p50
        # because the queue-chain census was run at exactly those rungs.
        "probe_mean_ns"]


def f(r, k):
    v = r.get(k)
    try:
        return float(v) if v not in ("", None) else 0.0
    except ValueError:
        return 0.0


def summary(arm, stamp):
    return os.path.join(LOG, "selfload_%s_%s_analysis" % (arm, stamp),
                        "selfload_summary.csv")


MIDDLE_TOL = 0.005      # 0.5 %: the rung's rep-to-rep bandwidth spread


def pick(rows):
    """The three points of the reverse C, by the rules in the header."""
    live = [r for r in rows if r.get("p50")]
    if not live:
        return []
    bw = lambda r: f(r, "ach_total_gib_s") * GBPS
    peak = max(bw(r) for r in live)
    # THE BULGE: the earliest rung at the plateau, not the argmax -- see the
    # header.  Rungs ascend in `live` (the summary is written in rung order),
    # so the first one within the tolerance is the earliest.
    middle = next(r for r in sorted(live, key=lambda r: int(r["threads"]))
                  if bw(r) >= (1.0 - MIDDLE_TOL) * peak)
    top = max(live, key=lambda r: f(r, "p50"))
    pts = [("bottom", max(live, key=lambda r: bw(r) / f(r, "p50"))),
           ("middle", middle), ("top", top)]
    # Two points on one rung would be drawn as one bar of doubled segments
    # (seen 2026-09-04 before the rule change).  Keep the later name.
    out, seen = [], set()
    for name, r in reversed(pts):
        if r["threads"] in seen:
            print("  NOTE: %s and a later point share rung N=%s; dropped %s"
                  % (name, r["threads"], name))
            continue
        seen.add(r["threads"])
        out.append((name, r))
    return list(reversed(out))


def bars_for(path, kernel, stamp):
    src = summary(ARM[path], stamp)
    if not os.path.exists(src):
        return [], src
    rows = [r for r in csv.DictReader(open(src, newline=""))
            if r["kernel"] == kernel and r["arm"] == ARM[path]]
    if not rows:
        return [], src
    solo = next((r for r in rows if r["threads"] == "0"), None)
    if solo is None:
        return [], src

    # The RETIRED Core (see the header): computed only so the note can say
    # what the sheet used to draw.  It is not a segment any more.
    core_retired = f(solo, "p50") - f(solo, "ia_res") - f(solo, "ing_res")
    out = []
    for point, top in pick(rows):
        irq, tor = f(top, "ing_res"), f(top, "class_res")
        segs = [dict(segment="irq", ns=irq, kind="added"),
                dict(segment="tor", ns=tor, kind="added")]
        if kernel in NESTED_Q:
            name, col = NESTED_Q[kernel]
            segs.append(dict(segment=name, ns=f(top, col), kind="nested"))
        home_ns = 0.0
        if path == 4 and kernel in NESTED_HOME:
            # The home CHA's own window, which on a cross-socket row lives
            # INSIDE the requester's TOR entry -- the requester is still
            # holding its entry while the home works.
            hname, hcol = NESTED_HOME[kernel]
            home_ns = f(top, hcol)
            if home_ns > 0.0:
                segs.append(dict(segment=hname, ns=home_ns, kind="nested"))
        counted = irq + tor
        p50 = f(top, "p50")
        mean = f(top, "mean")
        if not mean:
            raise SystemExit("no `mean` in %s -- re-run "
                             "reduce_selfload_ladder.py" % src)
        unknown = mean - counted
        if unknown > 0.0:
            segs.append(dict(segment="unknown", ns=unknown, kind="added"))
        total = max(mean, counted)
        note = (
            "%s of the reverse C, N = %s threads.  AVERAGE request of this "
            "class from the socket counter windows: ingress %.1f ns (parked "
            "%.1f), %s-class TOR %.1f (parked aggregate-iA %.1f), %s.%s  "
            "Counted (IRQ + TOR) %.1f vs probe MEAN %.1f (p50 %.1f): %s.  "
            "No Core segment since 2026-09-04 -- the retired Core (parked p50 "
            "%.1f - parked aggregate-iA - parked ingress) was %.1f ns and was "
            "inflated by the aggregate window's ambient dilution.  The bar is "
            "every request in the window, the tick is the one that was timed, "
            "both means.  Cells %s/%s valid.  host_bw_lat_probe --threads, "
            "prefetch OFF, uncore pinned."
            % (point, top["threads"], irq, f(solo, "ing_res"),
               "DRd" if kernel == "rd" else "WCiLF", tor, f(solo, "ia_res"),
               ("RPQ %.1f inside it (parked %.1f)"
                % (f(top, "rpq_res_ns"), f(solo, "rpq_res_ns")))
               if kernel == "rd" else
               "no WPQ segment: the MFENCE releases at GO and the write queue "
               "drains after that, outside what the probe times",
               ("  Home CHA window %.1f ns, %s class, nested inside the "
                "requester's TOR entry."
                % (home_ns, NESTED_HOME[kernel][0].split("_")[-1].upper()))
               if home_ns > 0.0 else "",
               counted, mean, p50,
               ("%.1f ns of the mean is in no counted queue, drawn as "
                "`unknown`" % unknown) if unknown > 0.0 else
               ("the counted queues OVER-count the mean by %.1f ns, so there "
                "is no `unknown` segment and the tick falls inside the bar"
                % (-unknown)),
               f(solo, "p50"), core_retired,
               top.get("nvalid", "?"), top.get("ncells", "?")))
        meta = dict(total_ns=total, unloaded_ns=f(solo, "p50"),
                    load_gb_s=f(top, "ach_total_gib_s") * GBPS,
                    probe_p50_ns=p50, probe_mean_ns=mean, p25_ns=f(top, "p25"),
                    p75_ns=f(top, "p75"), stall_frac=f(top, "stall_frac"),
                    source=os.path.relpath(src, REPO), note=note,
                    threads=top["threads"], point=point)
        out.append((LABEL[kernel], segs, meta))
    return out, src


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[3])
    ap.add_argument("--stamp", required=True)
    ap.add_argument("--paths", default="2,4")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    prov = dict(generated_utc=datetime.now(timezone.utc).isoformat(),
                instrument="bin/host_bw_lat_probe --threads",
                design_spec="doc/specs/2026-09-03-host-selfload-threads-ds.zh.md",
                point_rule=dict(
                    bottom="argmax(GB/s per ns) -- the elbow, bottom of the C",
                    middle="earliest rung within 0.5 % of max(GB/s) -- the "
                           "bulge, widest bandwidth (argmax until 2026-09-04)",
                    top="argmax(p50) -- the top of the C"),
                bar_is="IRQ + TOR, the AVERAGE request of the class from the "
                       "socket counter windows, plus an `unknown` segment = "
                       "probe mean - (IRQ + TOR) where that is positive; no "
                       "Core segment (retired 2026-09-04, value in each "
                       "note); the black tick is the probe's own MEAN "
                       "(probe_p50_ns kept for the record)",
                paths={})
    rc = 0
    for path in [int(x) for x in a.paths.split(",") if x]:
        rows, srcs = [], set()
        for kernel in ("rd", "nt"):
            got, src = bars_for(path, kernel, a.stamp)
            srcs.add(os.path.relpath(src, REPO))
            if not got:
                print("  (no %s rows for path %d)" % (kernel, path))
                rc = 1
                continue
            for label, segs, meta in got:
                for s in segs:
                    rows.append(dict(path=path, bar=label, actor="host",
                                     **s, **meta))
        if not rows:
            continue
        out = os.path.join(DATA, "segments_path%d_threads.csv" % path)
        if a.dry_run:
            print("  would write %s (%d rows)" % (os.path.relpath(out, REPO),
                                                  len(rows)))
        else:
            with open(out, "w", newline="") as fh:
                w = csv.DictWriter(fh, fieldnames=COLS, extrasaction="ignore")
                w.writeheader()
                for r in rows:
                    w.writerow(r)
            print("  wrote %s (%d rows, %d bars)"
                  % (os.path.relpath(out, REPO), len(rows),
                     len({(r["bar"], r["threads"]) for r in rows})))
        prov["paths"][str(path)] = dict(source=sorted(srcs),
                                        bars=sorted({"%s N=%s" % (r["bar"],
                                                                  r["threads"])
                                                     for r in rows}))
    if not a.dry_run:
        with open(os.path.join(DATA, "provenance_threads.json"), "w") as fh:
            json.dump(prov, fh, indent=1, sort_keys=True)
        print("wrote data/provenance_threads.json")
    return rc


if __name__ == "__main__":
    sys.exit(main())
