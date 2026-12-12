#!/usr/bin/env python3
"""Freeze the five-bar Path 2 variant of the queue bar: the AVERAGE request's
queue breakdown at the read knees and ceiling, and at the write knee and
ceiling.

Asked for 2026-09-03.  Author's definition (same day): the bar is the average
request of the loaded traffic, read straight from the counter windows -- NOT
the single low-rate probe's p50.  The probe and the pressure are the same kind
of request on the same path, so the class-average residency IS the request's
residency; the probe's MEAN (p50 until 2026-09-04) is one sample of that
traffic and is drawn as a marker on the bar, not as the bar's length.

NOT the figure of record -- `queue_bar_path2.pdf` / `data/segments_path2.csv`
are untouched.  This writes `data/segments_path2_knees.csv` +
`data/provenance_knees.json`; `plot_queue_bar_knees.py` draws them.

Segments (every counter residency = occupancy / inserts, uncore 2.3 GHz, iMC
DCLK 2.4 GHz assumed).  Author's simplifications, 2026-09-03 evening: one TOR
segment (Svc and Queue merged -- it is the TOR residency, full stop), every
loaded residency drawn in full, the iMC queues drawn where they sit:

  read rows (the average demand read)
    Core   parked p50 - parked TOR residency - parked ingress residency:
           the part of a read outside every CHA window (core front end, mesh
           out and back, fill) -- the leg frame's T_req plus ~2 ns in the
           core.  From the parked run, ASSUMED load-independent.
    IRQ    loaded ingress residency (RxC.IRQ), in full
    TOR    loaded demand-class TOR residency, in full
    RPQ    loaded iMC read-pending-queue residency, in full, drawn INSIDE
           the TOR segment: a read's TOR entry lives until the data returns,
           so the RPQ time is part of the TOR time (not added to the total)
    total  Core + IRQ + TOR

  write rows (the average WRITEBACK -- 2026-09-03: the pressure is now the
  probe's OWN operation, so this is the same request the marker is)
    Core   parked p50 - parked CLFlush-class window.  The write rows did not
           have a Core piece until the pressure became a writeback: on the
           parked rung the CLFlush window's TOR inserts equal the victim's
           sample count exactly (14 336 = 14 336), so it is the probe alone.
           The parked INGRESS window is NOT subtracted -- it is ambient
           (119x the probe's inserts) and subtracting it drives Core negative.
           ds doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md revision 1.
    IRQ    loaded ingress residency, in full
    TOR    loaded CLFlush-class TOR residency, in full -- the class the probe
           itself inserts into, which is what the same-op rewrite bought
    total  Core + IRQ + TOR
    NO WPQ SEGMENT, and that is the measurement.  The old NT-store rows drew
           the iMC write-pending queue AFTER the TOR and added it, on the
           event-11 reading that a write's TOR entry ends at the WPQ-accept
           ack.  Under the same-op load that overshoots the probe's own p50 by
           58 % (160.0 against 101.0) while Core + IRQ + TOR closes to within
           1 %.  So `CLFLUSH` + `MFENCE` retires at the point of coherence and
           the WPQ's 60 ns drains after the probe has stopped timing.  The
           number is in the row's note, not in the bar.

The six rungs (GB/s = GiB/s x 1.073741824), all Path 2, all prefetch OFF:

  Host R   42.9   target 40 GiB/s of `decomp_s1mem_20260903_knees`.  The first
                  knee.  This row used to read "no counter bar": only the
                  `occ` group had ever been run at 40, so the ingress and
                  demand-class windows did not exist.  The 2026-09-03 pass
                  (ds section 12) ran all four groups at 40 and 80 and filled
                  both holes.
  Host R   69.8   target 65 GiB/s of `decomp_s1mem_20260902_e2b`.  Second
                  knee (the 64-86 GB/s plateau), at its start.
  Host R   85.9   target 80 GiB/s of `decomp_s1mem_20260903_knees`.  The same
                  plateau, at its end.
  Host R  134.6   unpaced, e2b.  The read ceiling.
  Host W    8.5   the 7.9 GiB/s rung (half the ceiling) of the same-op ladder
                  `wbladder_s1mem_20260903`.
  Host W   16.9   unpaced, same ladder.  The write ceiling THIS KERNEL can
                  reach -- 15.8 GiB/s, a seventh of the NT-store ceiling,
                  because `CLFLUSH` is architecturally ordered against other
                  `CLFLUSH`es.  Both write rows are drawn because they are
                  nearly identical: that is the result.

Usage:  python3 doc/writing/plots/path1/queue_bar/extract_queue_bar_knees.py
"""
from __future__ import annotations

import csv
import datetime
import json
import os
import statistics
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from extract_queue_bar import (REPO, PLOTS, DATA, COLS, U_GHZ, DCLK_GHZ,   # noqa: E402
                               SRC, note_src, rows_of)

GBPS = 1.073741824
TAG = "path2_knees"
# probe_mean_ns appended 2026-09-04 (author): the tick is the probe's MEAN;
# probe_p50_ns stays for the record.
KCOLS = COLS + ["probe_p50_ns", "probe_mean_ns"]

E2B = os.path.join(REPO, "log", "host_bw_lat",
                   "decomp_s1mem_20260902_e2b_analysis", "decomp_summary.csv")
# The 2026-09-03 pass that filled the 40 and 80 GiB/s holes (ds section 12).
# Same probe, same four groups, same prefetch state as E2B, one day later.
KNEES = os.path.join(REPO, "log", "host_bw_lat",
                     "decomp_s1mem_20260903_knees_analysis",
                     "decomp_summary.csv")
# The SAME-OP write ladder (ds 2026-09-03).  The superseded NT-store ladder is
# log/host_bw_lat/wrladder_s1mem_20260902_211618_analysis and is not read here.
LADDER = os.path.join(REPO, "log", "host_bw_lat",
                      "wbladder_s1mem_20260903_analysis",
                      "wr_decomp_summary.csv")


def g(r, k):
    v = r.get(k)
    return float(v) if v not in ("", None) else 0.0


def _mean(r, src):
    """The probe's MEAN at this rung (summary `mean`, 2026-09-04).  A summary
    without it is a stale reduction, not a zero."""
    v = g(r, "mean")
    if not v:
        raise SystemExit("no `mean` in %s -- re-run its reducer" % src)
    return v


# ------------------------------------------------------- Host R, any rung ---
def r_counter_bar(src, target, where):
    """The average demand read at one rung, from the four CHA groups."""
    note_src(TAG, src)
    rr = {float(r["target"]): r for r in rows_of(src)}
    solo, top = rr[0.0], rr[target]
    core = g(solo, "p50") - g(solo, "ia_res") - g(solo, "ing_res")
    irq, tor, rpq = g(top, "ing_res"), g(top, "drd_res"), g(top, "rpq_res_ns")
    segs = [dict(segment="core", ns=core, kind="unloaded"),
            dict(segment="irq", ns=irq, kind="added"),
            dict(segment="tor", ns=tor, kind="added"),
            dict(segment="rpq", ns=rpq, kind="nested")]     # inside TOR
    total = core + irq + tor
    p50 = g(top, "p50")
    note = ("%s | average demand read from the counter windows, full loaded "
            "residencies: ingress %.1f (parked %.1f), demand-class TOR %.1f "
            "(parked aggregate-IA %.1f; unloaded TOR Svc if ever split), RPQ "
            "%.1f inside it (parked %.1f).  Core %.1f = parked p50 %.1f - "
            "parked TOR - parked ingress, assumed load-independent.  Probe "
            "p50 %.1f = %+.0f ns against the average; probe offcore window "
            "%.1f ns per hop.  host_bw_lat_probe, prefetch OFF, %s" %
            (where, irq, g(solo, "ing_res"), tor, g(solo, "ia_res"), rpq,
             g(solo, "rpq_res_ns"), core, g(solo, "p50"), p50, p50 - total,
             g(top, "vc_perhop"), os.path.basename(os.path.dirname(src))))
    return segs, dict(total_ns=total, unloaded_ns=g(solo, "p50"),
                      load_gb_s=g(top, "ach_gib_s") * GBPS, probe_p50_ns=p50,
                      probe_mean_ns=_mean(top, src),
                      source=os.path.relpath(src, REPO), note=note)


# ------------------------------------------------------------ Host W ------
def w_bar(target, where):
    """The average WRITEBACK at one rung of the SAME-OP ladder: Core from the
    parked CLFlush window, then the loaded ingress and CLFlush-class windows.

    The pressure is the probe's own operation, so one opcode filter picks out
    one kind of request everywhere: at the ceiling the CLFlush class takes
    1.004 TOR inserts per flushed line and the RFO class 1.004, which is the
    evidence that the bar and the marker describe the same request.
    """
    note_src(TAG, LADDER)
    rr = {float(r["target"]): r for r in rows_of(LADDER)}
    solo, top = rr[0.0], rr[target]
    core = g(solo, "core_ns")
    irq, tor = g(top, "ing_res"), g(top, "clf_res")
    segs = [dict(segment="core", ns=core, kind="unloaded"),
            dict(segment="irq", ns=irq, kind="added"),
            dict(segment="tor", ns=tor, kind="added")]
    total = core + irq + tor
    p50 = g(top, "p50")
    note = ("%s | average WRITEBACK from the counter windows -- the pressure "
            "is the probe's own operation (--pressure-dir wb), so bar and "
            "marker are the same request: %.3f CLFlush and %.3f RFO TOR "
            "inserts per flushed line.  Full loaded residencies: ingress "
            "%.2f (parked %.1f, ambient), CLFlush-class TOR %.1f (parked "
            "%.1f -- it does not grow).  Core %.1f = parked p50 %.1f - parked "
            "CLFlush window; the parked ingress is NOT subtracted because it "
            "is ambient (ds revision 1).  Stack %.1f vs probe p50 %.1f "
            "(%+.1f %%).  iMC WPQ %.0f -> %.0f ns is NOT in the bar: adding "
            "it overshoots the p50 by 58 %%, so it drains after CLFLUSH + "
            "MFENCE retires.  Probe p25/p75 %.0f/%.0f, %.2f %% stalled.  "
            "host_bw_lat_probe, prefetch OFF, wbladder_s1mem_20260903" %
            (where, g(top, "clf_ins_op"), g(top, "rfo_ins_op"), irq,
             g(solo, "ing_res"), tor, g(solo, "clf_res"), core, g(solo, "p50"),
             total, p50, 100.0 * (total / p50 - 1.0) if p50 else 0.0,
             g(solo, "wpq_res_ns"), g(top, "wpq_res_ns"),
             g(top, "p25"), g(top, "p75"), 100.0 * g(top, "stall_frac")))
    return segs, dict(total_ns=total, unloaded_ns=g(solo, "p50"),
                      load_gb_s=g(top, "ach_gib_s") * GBPS, probe_p50_ns=p50,
                      probe_mean_ns=_mean(top, LADDER),
                      p25_ns=g(top, "p25"), p75_ns=g(top, "p75"),
                      stall_frac=g(top, "stall_frac"),
                      source=os.path.relpath(LADDER, REPO), note=note)


BARS = [
    ("Host R", "host", r_counter_bar,
     (KNEES, 40.0, "first knee, all four groups (2026-09-03 pass)")),
    ("Host R", "host", r_counter_bar,
     (E2B, 65.0, "second knee: the 64-86 GB/s plateau, at its start")),
    ("Host R", "host", r_counter_bar,
     (KNEES, 80.0, "the same plateau, at its end (2026-09-03 pass)")),
    ("Host R", "host", r_counter_bar, (E2B, -1.0, "read ceiling")),
    ("Host W", "host", w_bar, (7.9, "half the write ceiling")),
    ("Host W", "host", w_bar, (-1.0, "write ceiling -- CLFLUSH's own limit, "
                                     "a seventh of the NT-store ceiling")),
]


def main():
    os.makedirs(DATA, exist_ok=True)
    out = os.path.join(DATA, "segments_path2_knees.csv")
    with open(out, "w", newline="") as fh:
        w = csv.DictWriter(fh, KCOLS)
        w.writeheader()
        for label, actor, fn, args in BARS:
            segs, meta = fn(*args)
            for s in segs:
                w.writerow({"path": 2, "bar": label, "actor": actor,
                            "segment": s["segment"], "kind": s["kind"],
                            "ns": "%.2f" % s["ns"],
                            "total_ns": "%.2f" % meta["total_ns"],
                            "unloaded_ns": "%.2f" % meta["unloaded_ns"],
                            "load_gb_s": "%.2f" % meta["load_gb_s"],
                            "probe_p50_ns": "%.2f" % meta["probe_p50_ns"],
                            "probe_mean_ns": "%.2f" % meta["probe_mean_ns"],
                            "p25_ns": ("%.2f" % meta["p25_ns"]
                                       if "p25_ns" in meta else ""),
                            "p75_ns": ("%.2f" % meta["p75_ns"]
                                       if "p75_ns" in meta else ""),
                            "stall_frac": ("%.4f" % meta["stall_frac"]
                                           if "stall_frac" in meta else ""),
                            "source": meta["source"], "note": meta["note"]})
            print("%-7s %6.1f GB/s  average %6.1f ns  probe mean %6.1f "
                  "(p50 %6.1f)  %s" % (
                label, meta["load_gb_s"], meta["total_ns"],
                meta["probe_mean_ns"], meta["probe_p50_ns"],
                "  ".join("%s %.0f" % (s["segment"], s["ns"]) for s in segs)))
    print("wrote %s" % os.path.relpath(out, REPO))
    prov = {"generated_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
            "script": os.path.relpath(os.path.abspath(__file__), REPO),
            "variant": "five Path 2 host bars at the knees and ceilings; the "
                       "bar is the AVERAGE request from the counter windows, "
                       "the probe MEAN is a marker (since 2026-09-04; p50 "
                       "kept in probe_p50_ns); not the figure of record",
            "uncore_ghz": U_GHZ, "imc_dclk_ghz_assumed": DCLK_GHZ,
            "imc_mux_estimate": {
                "audit": "doc/opened_issues/host_bw_lat/imc_mux_audit.md",
                "drawn_here": "nothing affected: every number drawn is a "
                              "same-handle residency ratio or a p50.  "
                              "nopf_refine1 (the 42.9 GB/s row) is inside "
                              "the bug's range; only its p50 and residency "
                              "ratios are used, and only in the note"},
            "sources": SRC.get(TAG, {})}
    try:
        prov["git_sha"] = subprocess.run(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            capture_output=True, text=True).stdout.strip()
    except Exception:
        prov["git_sha"] = "unknown"
    pf = os.path.join(DATA, "provenance_knees.json")
    with open(pf, "w") as fh:
        json.dump(prov, fh, indent=2)
    print("wrote %s" % os.path.relpath(pf, REPO))


if __name__ == "__main__":
    sys.exit(main())
