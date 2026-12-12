#!/usr/bin/env python3
"""
File: doc/writing/plots/path1/queue_bar/extract_queue_bar_chain.py

THE WHOLE QUEUE CHAIN, core to memory controller, at the same points of the
thread ladder the `_threads` variant decomposes.

    data/segments_path2_chain.csv
    data/segments_path4_chain.csv
    data/provenance_chain.json

Source: log/host_bw_lat/qchain_<stamp>_analysis/qchain_summary.csv
        (python/experiments/host_bw_lat/reduce_selfload_qchain.py)
Design spec: doc/specs/2026-09-04-selfload-queue-chain-ds.zh.md
Results:     doc/opened_issues/host_selfload/queue_chain.md

WHAT THIS ADDS OVER THE `_threads` VARIANT, WHICH IS THE POINT OF THE RUN.
That sheet draws four segments -- Core, IRQ, TOR and one nested memory queue --
because those were the only queues anyone had programmed.  The census
programmed EVERY queue between the probe core and the iMC that publishes an
occupancy event and an inserts event beside it: six mesh pairs, the M2M's
ingress and its two write trackers, and on the cross-socket arm the requester's
M3UPI ingress and flow queues, the UPI link layer, the home mesh egress and the
home CHA's own queues.  Nineteen segments on Path 4, twelve on Path 2.

THE BAR IS THE PROBE'S MEAN, DECOMPOSED -- and that is the change of shape.
(It was the p50 until 2026-09-04; the author then asked for the mean, so that
a bar of counter means closes on a mean.  The reducer's p50-based `gap_ns`
is still the ds's deliverable and every row's note quotes it.)
The `_threads` sheet draws a bar that is SHORTER than the probe tick and leaves
the reader to measure the difference off the axis.  Here the unaccounted part
is a SEGMENT, drawn in the reserved residual red at the end of the bar, so the
bar and the tick end together and the hole is a thing with a length and a
number rather than a gap between two marks.  On Path 2 NT it is the largest
segment after the TOR.

    bar total  ==  probe mean           when the chain under-counts (gap > 0)
    bar total  ==  sum_visible_ns       when it over-counts (gap < 0); the
                                        probe tick then falls INSIDE the bar
                                        and the row's note says by how much

WHY THE SMALL SEGMENTS ARE ONE BLOCK.  Every mesh pair, the M2M ingress, the
M2M write tracker and the whole UPI leg are between 0.4 and 6.6 ns against an
axis that runs to 948 -- 0.05 % to 0.7 % each.  Drawn separately they are
sub-pixel slivers that no reader can measure and that cost the legend six
entries.  They are summed into one hatched `Interconnect` block whose value is
printed, and the components are listed per row in the `note` column and in
`caption.md`.  The finding is that they are small; a figure that spends six
colours saying so has the emphasis backwards.

WHICH SEGMENTS ARE IN THE SUM IS THE REDUCER'S DECISION, NOT THIS SCRIPT'S.
A pair that failed the identity gate is excluded from `sum_visible_ns` (design
spec section 11 item 4: drop the pair, keep running, do not tune the encoding),
and this script must exclude exactly the same ones or the bar and the reported
gap would disagree.  So it rebuilds the segments from the summary's own columns
and then ASSERTS their total against `sum_visible_ns`; a mismatch is a bug in
this file, not a number to publish.  The excluded pairs are named in the note
column of every row -- most importantly `m2m_tracker`, whose residency tracks
the gap's shape but whose identity is 0.14 inserts per line, so its magnitude
cannot be trusted and it may not be stacked.

ROWS.  The loaded rungs only, in the ladder's order: the census ran at the
points the `_threads` variant picked by rule, plus a parked rung that this
sheet drops (it is the control, and it is in the results doc).  Path 2 gets
seven rows because the P2 NT write has a fourth loaded rung -- the plateau at
N = 8, added by the author because the gap opens between N = 4 and N = 6 and
the plateau is where it settles.  Path 4 gets six.

PREVIEW ONLY.  Design spec section 11 item 6: this is a variant stem, not a
figure of record.  It does not go in `figs/` and it does not go in
`_all_figs/`.
"""
import argparse
import csv
import glob
import json
import os
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
LOG = os.path.join(REPO, "log", "host_bw_lat")
DATA = os.path.join(HERE, "data")

ARM = {2: "s1mem", 4: "s0mem"}
LABEL = {"rd": "Host R", "nt": "Host NT W"}
KERNELS = ["rd", "nt"]

# The nested queue each kernel's requests actually enter.  A read waits in the
# iMC READ pending queue and a streaming store in the WRITE one -- and the
# probe only ever programs one of the two (bw_pmon.h: the read flavour of the
# iMC handle takes RPQ_OCCUPANCY + WPQ_INSERTS, the write flavour the reverse),
# so the other column is a counter nobody programmed.
NESTED_Q = {"rd": ("rpq", "rpq_res_ns"), "nt": ("wpq", "wpq_res_ns")}
# The home CHA's own window on a cross-socket row.  NESTED, because the
# requester still holds its TOR entry while the home works: the home's window
# is inside the requester's, not after it.  That is also why the summing rule
# does not add it (design spec section 7.3).
NESTED_HOME = {"rd": ("home_rrq", "rrq_res"), "nt": ("home_wbq", "wbq_res")}

# THE INTERCONNECT BLOCK, per kernel, in chain order.  The class that carries
# the request differs: a read sends its request on AD and gets its line back on
# BL, a streaming store carries its data on BL (design spec section 5.1 rows 4
# and 6), and the summing rule takes the class that carries THIS kernel's
# request.  Everything after the TOR is here too -- on Path 2 the M2M ingress
# and the posted write tracker, on Path 4 the whole cross-socket leg.
IC_MESH = {
    "rd": ["cms_tx_h_ad_res", "cms_tx_v_ad_res", "cms_rx_ad_res"],
    "nt": ["cms_tx_h_bl_res", "cms_tx_v_bl_res", "cms_rx_bl_res"],
}
# Added only where the summing rule adds them: after the TOR on the NEAR arm.
# On the far arm the M2M and the iMC handles are opened on the HOME socket, so
# they are inside the requester's TOR entry and adding them would count the
# same nanoseconds twice.
IC_M2M_NEAR_NT = ["m2m_rxc_ad_res", "m2m_wr_posted_res", "m2m_wr_nonposted_res"]
# The cross-socket leg, added on the far arm.  ONE ingress class and ONE flow
# queue per kernel, not both: the reducer's rule takes the class that carries
# THIS kernel's request (AD for a read, BL for a streaming store), and adding
# the other one counts a message the probe never sent.  The first version of
# this file added all four and the assert below caught it -- P4 read came out
# 2.23 ns long, which is exactly `m3_rxc_blwb`.
IC_UPI_FAR = {
    "rd": ["m3_rxc_adreq_res", "m3_flq_ad_req_res",
           "upi_txl_res", "upi_rxl_home_res",
           "m3_cms_home_bl_res", "m3_flq_ad_rsp_home_res"],
    "nt": ["m3_rxc_blwb_res", "m3_flq_bl_wb_res",
           "upi_txl_res", "upi_rxl_home_res",
           "m3_cms_home_bl_res", "m3_flq_ad_rsp_home_res"],
}

# summary column -> the identity-gate pair name the reducer records failures
# under.  A column with no pair (core, the iMC queues) is never excluded.
PAIR_OF = {
    "cms_tx_h_ad_res": "cms_tx_h_ad", "cms_tx_v_ad_res": "cms_tx_v_ad",
    "cms_tx_h_bl_res": "cms_tx_h_bl", "cms_tx_v_bl_res": "cms_tx_v_bl",
    "cms_rx_ad_res": "cms_rx_ad", "cms_rx_bl_res": "cms_rx_bl",
    "irq_res": "irq", "class_res": "class",
    "m2m_rxc_ad_res": "m2m_rxc_ad",
    "m2m_wr_posted_res": "m2m_wr_posted",
    "m2m_wr_nonposted_res": "m2m_wr_nonposted",
    "m3_rxc_adreq_res": "m3_rxc_adreq", "m3_rxc_blwb_res": "m3_rxc_blwb",
    "m3_flq_ad_req_res": "m3_flq_ad_req", "m3_flq_bl_wb_res": "m3_flq_bl_wb",
    "upi_txl_res": "upi_txl", "upi_rxl_home_res": "upi_rxl_home",
    "m3_cms_home_bl_res": "m3_cms_home_bl",
    "m3_flq_ad_rsp_home_res": "m3_flq_ad_rsp_home",
    "rrq_res": "rrq", "wbq_res": "wbq",
}

COLS = ["path", "bar", "actor", "segment", "kind", "ns", "total_ns",
        "unloaded_ns", "load_gb_s", "p25_ns", "p75_ns", "stall_frac",
        "source", "note", "probe_p50_ns", "threads", "point",
        # appended 2026-09-04 (author): THE TICK IS THE PROBE'S MEAN and the
        # residual segment is mean - sum_visible, so a bar of means closes on
        # a mean.  The reducer's p50-based `gap_ns` (the ds's deliverable)
        # is untouched and quoted in every row's note.
        "probe_mean_ns"]

GBPS = 1.073741824              # GiB/s -> GB/s, as the bw-lat figure plots


def f(r, k):
    v = r.get(k)
    try:
        return float(v) if v not in ("", None) else 0.0
    except (TypeError, ValueError):
        return 0.0


def fnone(r, k):
    v = r.get(k)
    try:
        return float(v) if v not in ("", None) else None
    except (TypeError, ValueError):
        return None


def newest_stamp():
    """The most recent qchain analysis directory."""
    dirs = sorted(glob.glob(os.path.join(LOG, "qchain_*_analysis")))
    dirs = [d for d in dirs if "_p0" not in os.path.basename(d)]
    if not dirs:
        return None
    for d in reversed(dirs):
        if os.path.exists(os.path.join(d, "qchain_summary.csv")):
            base = os.path.basename(d)
            return base[len("qchain_"):-len("_analysis")]
    return None


def take(row, cols, fail):
    """Sum @cols, skipping any whose identity pair the reducer excluded.

    Returns (total, [(column, value)] kept, [column] dropped)."""
    tot, kept, dropped = 0.0, [], []
    for c in cols:
        v = fnone(row, c)
        if v is None:
            continue
        if PAIR_OF.get(c) in fail:
            dropped.append(c)
            continue
        tot += v
        kept.append((c, v))
    return tot, kept, dropped


def bars_for(path, kernel, stamp):
    src = os.path.join(LOG, "qchain_%s_analysis" % stamp, "qchain_summary.csv")
    if not os.path.exists(src):
        return [], src
    rows = [r for r in csv.DictReader(open(src, newline=""))
            if r["kernel"] == kernel and r["arm"] == ARM[path]]
    if not rows:
        return [], src
    rows.sort(key=lambda r: int(r["threads"]))
    parked = next((r for r in rows if r["threads"] == "0"), None)
    loaded = [r for r in rows if r["threads"] != "0"]

    out = []
    for r in loaded:
        fail = set(x for x in (r.get("ident_fail") or "").split(";") if x)
        p50 = f(r, "p50")
        mean = f(r, "mean")
        if not mean:
            raise SystemExit("no `mean` in %s -- re-run "
                             "reduce_selfload_qchain.py" % src)
        visible = f(r, "sum_visible_ns")

        core = f(r, "core_ns")
        ic_cols = list(IC_MESH[kernel])
        if path == 2 and kernel == "nt":
            ic_cols += IC_M2M_NEAR_NT
        if path == 4:
            ic_cols += IC_UPI_FAR[kernel]
        ic, ic_kept, ic_drop = take(r, ic_cols, fail)
        irq, irq_kept, _ = take(r, ["irq_res"], fail)
        tor, tor_kept, _ = take(r, ["class_res"], fail)

        stacked = core + ic + irq + tor
        # THE ASSERT.  Which pairs are in the sum is the reducer's decision and
        # this script only re-adds them; if the two disagree the bar would be
        # drawn against a gap that was computed from something else.
        assert abs(stacked - visible) < 0.05, (
            "path %d %s N=%s: rebuilt %.3f ns against the reducer's "
            "sum_visible_ns %.3f -- the segment lists in this file have "
            "drifted from reduce_selfload_qchain.py's summing rule"
            % (path, kernel, r["threads"], stacked, visible))

        gap = mean - visible                 # the FIGURE's residual (mean)
        gap_p50 = p50 - visible              # the reducer's gap_ns (ds)
        segs = [("core", "added", core),
                ("mesh", "added", ic),
                ("irq", "added", irq),
                ("tor", "added", tor)]
        if gap > 0.0:
            segs.append(("gap", "added", gap))
        # The nested ones: measured, real, and INSIDE a segment already
        # counted, so they are drawn within the bar and never added to it.
        for tbl in (NESTED_Q, NESTED_HOME):
            if kernel not in tbl:
                continue
            name, col = tbl[kernel]
            if col in ("rrq_res", "wbq_res") and path != 4:
                continue
            v = fnone(r, col)
            if v is None or PAIR_OF.get(col) in fail:
                continue
            segs.append((name, "nested", v))

        drop_note = ""
        if fail:
            drop_note = ("  EXCLUDED by the identity gate at this rung: %s."
                         % ", ".join(sorted(fail)))
        trk = fnone(r, "m2m_tracker_res")
        trk_note = ""
        if trk is not None and "m2m_tracker" in fail:
            trk_note = ("  The M2M tracker read %.0f ns here and is NOT "
                        "stacked: its identity is %s inserts per line, so its "
                        "magnitude cannot be trusted even though its shape "
                        "tracks the gap."
                        % (trk, r.get("m2m_tracker_ins_op") or "?"))
        gap_note = (("  Gap %.0f ns = %.0f %% of the probe MEAN %.1f, drawn "
                     "as the residual segment" % (gap, 100.0 * gap / mean, mean))
                    if gap > 0 else
                    ("  The chain OVER-counts the probe MEAN %.1f by %.0f ns "
                     "here, so there is no residual segment and the probe "
                     "tick falls inside the bar" % (mean, -gap)))
        gap_note += (" (against the p50 %.1f the reducer's gap_ns is %+.0f)."
                     % (p50, gap_p50))
        note = ("%s rung, N = %s threads.  Every segment is a socket counter "
                "window -- occupancy over inserts, Little's law -- so it is "
                "the mean over EVERY request of that class in the window, "
                "which under load is overwhelmingly the pressure's; the probe "
                "tick is the MEAN of the one request that was timed.  "
                "Interconnect %.1f ns "
                "= %s.%s%s%s  Cells %s/%s valid.  host_bw_lat_probe --threads "
                "with the census counter sets, prefetch OFF, uncore pinned."
                % (r["point"], r["threads"], ic,
                   " + ".join("%s %.1f" % (c.replace("_res", ""), v)
                              for c, v in ic_kept) or "nothing measured",
                   gap_note, trk_note, drop_note,
                   r.get("nvalid", "?"), r.get("ncells", "?")))

        meta = {"total_ns": max(mean, visible),
                "unloaded_ns": f(parked, "p50") if parked else 0.0,
                "load_gb_s": f(r, "ach_total_gib_s") * GBPS,
                "p25_ns": f(r, "p25"), "p75_ns": f(r, "p75"),
                "stall_frac": f(r, "stall_frac"),
                "source": os.path.relpath(src, REPO),
                "note": note, "probe_p50_ns": p50, "probe_mean_ns": mean,
                "threads": r["threads"], "point": r["point"]}
        out.append((LABEL[kernel], segs, meta))
    return out, src


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--stamp", default=None,
                    help="the qchain campaign stamp; default = the newest "
                         "qchain_*_analysis that is not a phase-0 one")
    ap.add_argument("--out-dir", default=DATA)
    a = ap.parse_args(argv)

    stamp = a.stamp or newest_stamp()
    if stamp is None:
        raise SystemExit("no qchain_*_analysis/qchain_summary.csv under %s"
                         % LOG)
    os.makedirs(a.out_dir, exist_ok=True)

    prov = {"stamp": stamp, "generator": os.path.relpath(__file__, REPO),
            "design_spec": "doc/specs/2026-09-04-selfload-queue-chain-ds.zh.md",
            "results": "doc/opened_issues/host_selfload/queue_chain.md",
            "preview_only": True, "paths": {},
            "tick_is": ("the probe's MEAN since 2026-09-04 (author); the "
                        "residual segment is mean - sum_visible_ns, the "
                        "reducer's p50-based gap_ns is quoted in each note")}
    try:
        prov["git_sha"] = subprocess.check_output(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            text=True).strip()
    except Exception:
        prov["git_sha"] = "unknown"

    for path in (2, 4):
        rows_out, srcs = [], set()
        nbars = 0
        for kernel in KERNELS:
            bars, src = bars_for(path, kernel, stamp)
            srcs.add(os.path.relpath(src, REPO))
            for bar, segs, meta in bars:
                nbars += 1
                for name, kind, ns in segs:
                    r = {"path": path, "bar": bar, "actor": "host",
                         "segment": name, "kind": kind, "ns": ns}
                    r.update(meta)
                    rows_out.append(r)
        out = os.path.join(a.out_dir, "segments_path%d_chain.csv" % path)
        with open(out, "w", newline="") as fh:
            w = csv.DictWriter(fh, fieldnames=COLS, extrasaction="ignore")
            w.writeheader()
            for r in rows_out:
                w.writerow(r)
        prov["paths"][str(path)] = {"csv": os.path.relpath(out, REPO),
                                    "bars": nbars,
                                    "sources": sorted(srcs)}
        print("wrote %s (%d bars, %d segment rows)"
              % (os.path.relpath(out, REPO), nbars, len(rows_out)))

    pj = os.path.join(a.out_dir, "provenance_chain.json")
    with open(pj, "w") as fh:
        json.dump(prov, fh, indent=2, sort_keys=True)
        fh.write("\n")
    print("wrote %s" % os.path.relpath(pj, REPO))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
