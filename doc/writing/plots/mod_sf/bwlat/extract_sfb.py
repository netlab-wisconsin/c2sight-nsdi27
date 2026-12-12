#!/usr/bin/env python3
"""
extract_sfb -- reduce ldir_sf_busy runs into the frozen inputs of plot_sfb.py,
AND carry the sample-level distributions along so the figure never again
depends on a run directory that only exists on one disk.

Design doc (the methodology authority):
  doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md  v2 -- §5.3 (gates, G14 / G15),
  §7 (schema 4 AND schema 5, the 4 -> 5 mapping table, the line key, raw/
  policy, G13), §7.5 (what the figure needs)
Model:
  ../../path1/bwlat/extract_ldir.py (same sink, same join, same gates)

INPUT   one or more run directories, log/ldir_sf_busy/<campaign>/<row>/, each
        holding manifest.json, result.csv (schema 4 or schema 5) and
        raw_data/samples.txt (the plat_samples v1 sparse-histogram sink that
        exp_init arms).

OUTPUT  data/summary_sfb.csv          one line per (line, rung) -- the plot input
        data/provenance.json          runs, git sha, the sample join, every gap
        data/samples/sfb_pooled_hist.txt.gz
                                      the pooled co-run histogram behind EVERY
                                      summary line, plat_samples v1 text, in
                                      the probe's ORIGINAL domain (TSC ticks or
                                      ps) with the conversion factors on the
                                      label line -- any percentile is
                                      recomputable offline, exactly as here
        data/samples/<campaign>__<run_id>.samples.txt.gz
                                      with --archive-full: the run's entire
                                      sink, verbatim.  Off by default because
                                      a campaign is hundreds of MB of text;
                                      say so in log.md when you turn it on.
                                      Named by CAMPAIGN and run because run_id
                                      alone repeats across campaigns, and an
                                      overwritten archive is exactly the loss
                                      this file exists to prevent -- an
                                      existing destination is a hard error.

THE RAW-DATA GATE (G13, ds §7).  A run whose manifest says the histogram sink
was not armed (`sample_capture != "on"`) or that dropped records
(`samples_dropped > 0`) is REFUSED, not warned about: the figure's p25/p75 are
sample-level quartiles and there is no substitute for them.  The predecessor
only listed such runs in provenance; this extractor stops.  Override with
--allow-missing-samples, which leaves the sample columns EMPTY (never filled
from the across-rep quartiles) and names the run in provenance.

THE JOIN.  A result.csv line is matched to its histogram by the label the probe
set for that cell: host rows `cell=<seq> rep=<r> ... pass=co_run hops=<h>`
(TSC ticks per chase of `hops` lines; ns = ticks / tsc_per_ns / hops), device
rows `row=... rep=<r> cell=<seq> ... pass=measured` (ps; ns = ps / 1000).  A
line whose p50 the pooled histogram does not reproduce within one quantum
is a hard error: the artifact must be checkable, not plausible.

THE TWO SCHEMAS THIS SCRIPT READS (ds §7).  A run is schema 4 (v1, 97 columns)
or schema 5 (v2, 103).  Schema 5 is schema 4 with the axis column `press_owner`
RENAMED `victim_owner`, plus six columns appended after `same_set_k`:
    press_site press_hint arena_lines arena_band_k
    press_holder_late_blocks dev_ops_per_s

A SCHEMA-4 ROW IS MAPPED IN, and ds §7's table is the ONLY entry point for a v1
run.  It exists because those runs are the LS ladders the figure already stands
on: the axis rename does not make them wrong, and re-measuring them would cost
hours of machine time that a rename does not justify.

    press_owner=home   ->  victim_owner=host  press_site=home
    press_owner=xsock  ->  victim_owner=host  press_site=xsock
    press_owner=dev    ->  victim_owner=dev   press_site=home
                           press_hint=RdShared arena_lines=8192 arena_band_k=0

On the mapped HOST rows `press_hint` / `arena_lines` / `arena_band_k` stay
EMPTY: v1 never recorded an arena size, and empty means "not measured" while a
0 would be a claim.  `press_release` is not mapped at all -- v1 already writes
`cleanevict` on its `alloc.dev` line, which is exactly the control v2 calls by
that name (ds §3.4).

THE LINE KEY (ds §7) is
  (row, press_sf, victim_owner, press_site, press_release, press_hint,
   cha_rel, same_set_k, press_ncpu, campaign_kind, ring_lines)
and one output line is that key at one target.  `campaign_kind` comes from the
run's manifest and is "normal" when the key is absent -- every v1 run predates
it.  It is in the key because a `quick` campaign is a 16-rep / 3-rung demo
ladder (ds §4.1; §11 item 6 picks which three rungs): pooling its samples with
a normal run's would build one point out of two different experiments.
`press_sf` is the ONE key member whose VALUE is renamed on the way in: the raw
`fwd` becomes `lookup` (see read_run).  Run ids keep the probe's spelling.

COLUMNS THIS SCRIPT RELIES ON, in either schema (the schema-3 names are the
ones extract_ldir.py already consumes):
  row press_sf <owner> press_release cha_rel same_set_k pmon_pass
  press_target_gib_s press_achieved_gib_s co_p50_ns fwd_per_hop
  gate_flags cell_seq rep run_id schema_version
where <owner> is `press_owner` on schema 4 and `victim_owner` on schema 5, and
schema 5 must also carry press_site press_hint arena_lines arena_band_k
dev_ops_per_s.  Anything missing is reported by name and the run is refused.

Usage:
  python3 extract_sfb.py log/ldir_sf_busy/c1/sfb_intraC [more runs...]
  python3 extract_sfb.py --archive-full ...
"""

import argparse
import csv
import gzip
import json
import os
import subprocess
import sys
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python", "lib"))
import run_samples                                             # noqa: E402
import sample_pool                                             # noqa: E402

DATA_DIR = os.path.join(HERE, "data")
SAMPLES_DIR = os.path.join(DATA_DIR, "samples")      # NOT raw_data/: that name is gitignored
OUT_CSV = os.path.join(DATA_DIR, "summary_sfb.csv")
OUT_PROV = os.path.join(DATA_DIR, "provenance.json")
OUT_POOL = os.path.join(SAMPLES_DIR, "sfb_pooled_hist.txt.gz")

NEEDED = ["row", "press_sf", "press_release", "cha_rel", "same_set_k",
          "pmon_pass", "press_target_gib_s", "press_achieved_gib_s", "co_p50_ns",
          "fwd_per_hop", "gate_flags", "cell_seq", "rep", "run_id", "schema_version"]
# The one column whose NAME is the schema (ds §7): v1 called the pressure axis
# `press_owner`, v2 calls it `victim_owner` and means something narrower by it
# (whose SF entry the victimisation invalidates, not where the requester sits).
# Everything downstream speaks v2, so the schema-4 name is translated on the
# way in and never appears again below.
# Schemas 6, 7 and 8 are schema 5 with columns APPENDED (hi_sfb.h): the pin
# construction's five, --clst's three, and the mixture line's five.  Every one
# of them still calls the axis `victim_owner` and still carries schema 5's 103
# columns in place, so they come through this door unchanged -- what a schema
# adds is read by name, below, or not at all.
OWNER_COL = {"4": "press_owner", "5": "victim_owner", "6": "victim_owner",
             "7": "victim_owner", "8": "victim_owner"}
# What schema 5 must carry ON TOP of NEEDED: the v2 axis's site and hint, the
# two arena facts, and G14's denominator.  A schema-5 run missing any of them
# is a probe/extractor version mismatch, which is worth a named refusal rather
# than a column of blanks nobody can tell from "this pass did not run".
NEEDED_V2 = ["press_site", "press_hint", "arena_lines", "arena_band_k",
             "dev_ops_per_s"]
# ds §7's mapping table, the only door a v1 run comes through.  Read the
# header for why the host rows leave the arena columns EMPTY and why
# press_release is not in here.
SCHEMA4_OWNER_MAP = {
    "home":  {"victim_owner": "host", "press_site": "home", "press_hint": "",
              "arena_lines": "", "arena_band_k": ""},
    "xsock": {"victim_owner": "host", "press_site": "xsock", "press_hint": "",
              "arena_lines": "", "arena_band_k": ""},
    "dev":   {"victim_owner": "dev", "press_site": "home", "press_hint": "RdShared",
              "arena_lines": "8192", "arena_band_k": "0"},
}
# THE PMON COLUMNS, CARRIED THROUGH TO data/ (added 2026-08-23).
#
# WHY THEY HAVE TO BE HERE.  ds §7 says the figure must be re-derivable without
# the machine, and `log/` is not in git -- so until these were carried, the
# only copy of "no reject was SF-attributed at any rung" lived in one
# gitignored result.csv on one disk.  The FIGURE does not plot them (its axes
# are achieved bandwidth and delta p50, ds §7.5), but ds §6 reads H2, H3, H5
# and H8 off exactly these numbers, and ds §4.1's SECOND x axis is
# chaX_ins_per_s.  A claim whose evidence is not in `data/` is a claim nobody
# can check.
#
# HOW THEY ARE REDUCED, and this is the one rule that matters.  A counter
# column is non-empty only on the rows of the PMON pass that carried it -- the
# probe publishes each row's ratio against ITS OWN triple's pass-1
# denominator, and leaves it empty when that pass did not run (see this file's
# header, rule 2).  So the reduction is a median over the cells that HAVE the
# value and nothing else: never a fill from a neighbouring pass, never a ratio
# re-derived here from two different cells' numerators and denominators.  An
# all-empty group stays empty rather than becoming 0.
COUNTER_COLS = [
    # pass 1 -- the ingress queue the PROBE arrives on.  On the three lines
    # where the PRESSURE arrives on the other queue, the two insert columns
    # come from pass 5 instead (WITNESS_COLS below;
    # opened_issues/ldir_sf_busy/gate_witness_queue.md)
    "chaX_ins_per_s", "chaX_rej_per_ins", "chaX_occ_per_ins", "chaY_ins_per_s",
    "chaXreq_ins_per_s", "chaXreq_rej_per_ins", "chaXreq_occ_per_ins",
    # pass 2 -- the reject REASONS, split structural vs credit.  The first two
    # are the SF-attributed ones H2 and H8 are decided on.
    "rej_sf_victim_per_ins", "rej_way_per_ins", "rej_pa_match_per_ins",
    "rej_any0_per_ins", "rej_ad_req_per_ins", "rej_ak_per_ins",
    "rej_iv_per_ins", "rd_no_credit_per_ins",
    # passes 3 and 4 -- SF state and directory.  BLANK AT MOST RUNGS unless the
    # run passed --pass34-all: hi_sfb_pass34_here() runs them at the first,
    # middle and last rung only.
    "sf_evict_per_s", "sf_hit_per_ins", "dir_lookup_per_ins",
    "dir_update_per_ins",
    # the iMC witness (G6)
    "imc_rd_gib", "imc_wr_gib", "imc_cas_rd_per_op",
    # schema 5 only (ds §7): the device pressure's achieved op rate.  It is a
    # counter, not an axis -- G14's back half is a RATIO against it (PRQ
    # inserts per device op, SF evictions per device op, ds §5.3), so the
    # figure's reader needs the denominator in `data/` beside the numerators.
    # Host lines leave it empty and the plain rule keeps it empty.
    "dev_ops_per_s",
]

# THE MIXTURE LINE'S FIVE (schema 8, mixture-line ds §7).  They are reduced
# exactly like COUNTER_COLS -- a median over the cells that carry them, empty
# where no cell did -- but they are a SEPARATE list and they are APPENDED to
# OUT_COLS after press_ncpu, so every column a reader already knows keeps its
# index.  Three of them are constants of the (line, rung) and their median is
# that constant; the two byte rates are measurements.
#
# WHY THE ACHIEVED RATES ARE CARRIED AT ALL, when press_bytes_per_s already
# holds their sum: r_achieved is the quotient, and the sum cannot be split
# back into two halves.  G-M2 is judged in the probe, but a reader of `data/`
# who cannot see the split cannot check it -- and "the mixture was the one
# commanded" is the premise the whole additive comparison rests on.
MIX_COLS = ["mix_ratio", "mix_host_gib_s", "mix_dev_mops",
            "press_bytes_per_s_host", "press_bytes_per_s_dev"]

OUT_COLS = ["row", "press_sf", "victim_owner", "press_release", "cha_rel", "same_set_k",
            "rung", "press_target_gib_s", "press_bytes_per_s", "p50_ns", "p25_ns", "p75_ns",
            "n_samples", "g1", "gate_flags", "reps", "passes", "cells",
            "cells_dropped", "run_ids"] + COUNTER_COLS + [
            "press_site", "press_hint", "arena_lines", "arena_band_k",
            "campaign_kind", "press_ncpu"] + MIX_COLS + ["ring_lines"]
# press_ncpu is the TRAILING column on purpose (ds §13.4): it is the resolved
# pressure-worker count from each run's manifest (`pressure_workers`), it joins
# the line KEY below -- without it the §13.2 population sweep's five unpaced
# points would pool into one -- and appending it keeps every older column at
# its old index.
#
# THE FIVE v2 COLUMNS SIT IN FRONT OF IT (ds §7).  `victim_owner` replaces
# `press_owner` IN PLACE -- it is the same axis under a narrower name, so the
# figure's colour column keeps index 2 -- while press_site / press_hint /
# arena_lines / arena_band_k / campaign_kind are appended, because they are new
# facts and every reader of an older column should find it where it was.
# Four of them join the line key; arena_lines / arena_band_k do NOT (ds §7),
# they describe how the line was built and are carried for the caption.
GIB = 1024.0 ** 3
ROW_MAP = {"sfb_intraC": "intraC", "sfb_interC": "interC",
           "sfb_interD_nc": "interD_nc", "sfb_interD_c": "interD_c",
           "sfb_interCD_nc": "interCD_nc", "sfb_interCD_c": "interCD_c"}
DEV_ROWS = {"interD_nc", "interD_c", "interCD_nc", "interCD_c"}
# WHICH GATES DROP A CELL, matched against the bits the probe actually emits
# (hi_plan.h + hi_sfb.h; the probe was built 2026-08-22 and the bit values are
# frozen there).  A dropped cell is NAMED in provenance.json, never silently
# missing.
#
# The rule is "this cell did not measure the path the line claims", and three
# bits mean exactly that:
#   G2  0x400     the probe entered a ring block the holder had not swept, so
#                 some of its reads found a line nobody held;
#   FEW 0x008     the sample buffer filled or the cell fell below
#                 --min-samples, so the window is not the window it says;
#   G10 0x200000  the pressure did NOT concentrate on CHA X -- the cell's x
#                 coordinate is a claim about a load that never existed, and a
#                 flat point there is the most convincing possible version of
#                 the wrong answer.
#
# G1 (0x200) is NOT a drop: ds H10 keeps the point and the figure draws it
# HOLLOW -- a cell whose forward witness fell measured eviction rather than
# queueing, which is a result about a different mechanism, not a void.
# G7 (0x20000, purity) is not a drop either: it is a RUN-level fact and the
# run-level refusal above already covers the case that matters.
#
# 0x8000 was in this list until 2026-08-22 under the name "G5 ring".  That bit
# is HI_GATE_PRESS_LATE (the gdir pressure pool), the sfb rows never set it,
# and the ring cannot "not complete" -- it WRAPS, so a cell's window always
# ends on the clock.  FEW_SAMPLES is the bit that catches the case that name
# was reaching for.
# G8 (0x80000) joined the list on 2026-08-23.  A `diff` point that fails it is
# not a control -- either the pressure missed CHA Y, or something moved CHA X,
# and on 2026-08-23 the something was another tenant on the box.  Neither
# belongs on the figure as a control curve.
# G15 (0x1000000, HI_SFB_GATE_PRESS_HOLDER) joined it on 2026-08-24 with the v2
# axis (ds §5.3).  It is G2 for the `lookup.dev` line's SECOND holder pool: the
# pressure holder must have written the arena block to M before device port 0
# reads it, or that read missed the SF instead of hitting and forwarding.  Same
# criterion, same response as G2 -- the cell did not make the pressure the line
# claims, so it cannot be pooled into the point.
#
# G14 (0x100000, HI_SFB_GATE_PRESS_SELF) is deliberately NOT here.  A device
# `alloc` cell that fails its self-witness still measured a real load; what it
# did not prove is that the load was VICTIM pressure.  ds §5.3 makes the probe
# say so in the data instead of in a bit: the line's `press_release` is written
# `victim?`, not `victim`.  This extractor carries that string through
# verbatim -- see reduce_rows() -- so an unwitnessed line can never be pooled
# with, or read as, a witnessed one.  Do not "clean" it to `victim`.
#
# GATE_NOTE is the channel for a bit that is worth RECORDING beside a point
# rather than dropping it.  It is empty on purpose: every bit this experiment
# defines either voids the cell or is the ladder working as intended.  Adding
# one here is a methodology decision, so it goes through the ds first.
GATE_REFUSE = 0x400 | 0x008 | 0x200000 | 0x80000 | 0x1000000
GATE_NAMES = {0x400: "G2 holder-late", 0x008: "few samples",
              0x200000: "G10 pressure did not concentrate",
              0x80000: "G8 diff control failed",
              0x1000000: "G15 pressure holder late"}
GATE_NOTE = {}
G1_FLAG = 0x200


def fnum(s, default=float("nan")):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default


def median(xs):
    xs = sorted(x for x in xs if x == x)
    if not xs:
        return float("nan")
    n = len(xs)
    return xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])


def git_sha():
    try:
        return subprocess.check_output(["git", "-C", REPO, "rev-parse", "HEAD"],
                                       text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


class Conv:
    """Original sink domain -> ns, per record.  Host: ticks / tpn / hops.
    Device: ps / 1000.  Kept separate from the pooling so the pooled
    histogram stays in the original domain (sample_pool's rule)."""

    def __init__(self, kind, tpn=None, hops=None):
        self.kind, self.tpn, self.hops = kind, tpn, hops

    def ns(self, v):
        if self.kind == "host":
            return int(v / self.tpn) / float(self.hops)     # the probe's own truncation
        return v / 1000.0

    def quantum_ns(self, unit):
        return unit / self.tpn / float(self.hops) if self.kind == "host" else unit / 1000.0


def read_run(path, allow_missing, prov):
    run = run_samples.Run(path)
    man = run.manifest
    with open(os.path.join(path, "result.csv")) as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        sys.exit("%s: no data rows" % path)
    # ---- which schema, and the ds §7 mapping for the older one ------------
    vers = sorted({(r.get("schema_version") or "?") for r in rows})
    if len(vers) != 1 or vers[0] not in OWNER_COL:
        sys.exit("%s: result.csv is not one schema out of {4, 5, 6, 7, 8} "
                 "(saw %s)" % (path, vers))
    schema = vers[0]
    need = NEEDED + [OWNER_COL[schema]] + ([] if schema == "4" else NEEDED_V2)
    if schema == "8":
        need = need + MIX_COLS
    missing = [c for c in need if c not in rows[0]]
    if missing:
        sys.exit("%s: result.csv lacks schema-%s columns %s"
                 % (path, schema, missing))
    if schema == "4":
        for r in rows:
            m = SCHEMA4_OWNER_MAP.get(r["press_owner"])
            if m is None:
                sys.exit("%s: press_owner=%r has no ds §7 mapping into the v2 "
                         "axis (expected one of %s)"
                         % (path, r["press_owner"], sorted(SCHEMA4_OWNER_MAP)))
            r.update(m)
    # THE PROBE'S `fwd` IS THIS FIGURE'S `lookup` (renamed 2026-08-26).  The C
    # probe, its `--press-sf` flag and every raw result.csv still spell the
    # SF-hitting pressure `fwd`.  The figure and the paper call it `lookup`,
    # because the case is named after what the pressure asks the snoop filter
    # for -- a lookup that hits -- and `fwd` read as if the PROBE's forward
    # were the variable, which it is not: the probe forwards on every panel.
    # The name is translated here, on the way in, and `fwd` never appears
    # below.  Run ids and log paths are NOT translated: they are provenance
    # and must keep matching the directories on disk.
    for r in rows:
        if r["press_sf"] == "fwd":
            r["press_sf"] = "lookup"
    names = {r["row"] for r in rows}
    if len(names) != 1 or names.pop() not in ROW_MAP:
        sys.exit("%s: rows %s are not one sfb_* row" % (path, names))
    row_name = ROW_MAP[rows[0]["row"]]
    # ds §7 (v2.1, 2026-08-24): EVERY schema-4 sfb_interC run is the RETIRED
    # orientation (home RS, probe on S1).  ds §3.7 v2.1 flipped that row's home
    # to LS, so a v1 interC run must not share a key with the v2 row: it is
    # renamed here, plot_sfb.py's ROWS does not list it, and it is never drawn.
    if schema == "4" and row_name == "interC":
        row_name = "interC_v1"
    # ds §7: the manifest says which campaign this is.  Absent = "normal": the
    # key was added with v2, so every v1 run predates it and every v1 run was a
    # full ladder.  Defaulting to "quick" would relabel the whole campaign 1.
    camp_kind = str(man.get("campaign_kind") or "normal")

    # ---- G13: the sample sink must have run to completion -----------------
    cap, raw, (dropped, _) = run.kept_samples()
    status = {"run": path, "run_id": rows[0]["run_id"], "row": row_name,
              "schema": schema, "campaign_kind": camp_kind,
              "sample_capture": cap, "samples_dropped": dropped,
              "samples_file": run.hist_path()}
    if cap != "on" or dropped or run.hist_path() is None:
        msg = ("%s: sample sink %s, dropped=%s, file=%s -- G13 refused (the "
               "figure's p25/p75 are sample-level; re-run the row with free disk)"
               % (path, cap, dropped, run.hist_path()))
        if not allow_missing:
            sys.exit(msg)
        prov["runs_without_samples"].append(status)
        hists = {}
    else:
        hists = {}
        for h in run.hists(src="dist_q_u64"):
            f = sample_pool.label_fields(h.label)
            if f.get("pass") not in ("co_run", "measured"):
                continue
            try:
                key = (int(f["cell"]), int(f["rep"]))
            except (KeyError, ValueError):
                continue
            hists.setdefault(key, []).append((h, f))
    prov["runs"].append(status)

    is_dev = row_name in DEV_ROWS
    tpn = fnum(man.get("tsc_per_ns"))
    if not is_dev and not tpn > 0:
        sys.exit("%s: manifest has no tsc_per_ns; host samples cannot reach ns" % path)

    ncpu = man.get("pressure_workers")
    ncpu = "" if ncpu in (None, "") else str(ncpu)
    # v2.7 (ring-shrink ds §6): the probe ring's size is part of the LINE, not
    # a detail of it.  A device row's ring at 2^13 does not fit the DCOH, so
    # every RdShared pays a serial CleanEvict first and the line's base carries
    # an extra link round trip that a 2^10 ring does not.  Two runs of the same
    # row at two ring sizes are two experiments; without this in the key they
    # would pool into one curve whose base is a mixture of both.
    ring_lines = man.get("ring_lines")
    ring_lines = "" if ring_lines in (None, "") else str(ring_lines)
    for r in rows:
        r["__row__"] = row_name
        r["__ncpu__"] = ncpu
        r["__camp__"] = camp_kind
        r["__ring__"] = ring_lines
        r["__samp__"] = []
        got = hists.get((int(fnum(r["cell_seq"])), int(fnum(r["rep"]))))
        if not got:
            if hists:
                prov["join"]["unmatched"] += 1
            continue
        for h, f in got:
            conv = Conv("dev") if is_dev else Conv("host", tpn, int(f.get("hops", "1")))
            r["__samp__"].append((h, conv))
            prov["join"]["attached"] += 1
            d = abs(conv.ns(h.percentile(0.50)) - fnum(r["co_p50_ns"]))
            if d <= conv.quantum_ns(h.unit) + 0.0051:
                prov["join"]["agree"] += 1
            else:
                prov["join"]["differ"] += 1
                prov["join"]["worst_ns"] = max(prov["join"]["worst_ns"], d)
    return rows


# The two columns that PASS 5 also fills, and the reason they need their own
# rule (gate_witness_queue.md, fixed 2026-08-24).
#
# On a line whose pressure arrives on the other ingress queue the probe adds a
# fifth pass that repeats pass 1's ingress group aimed at THAT queue.  Both
# passes then fill chaX_ins_per_s / chaY_ins_per_s, and the two numbers count
# different traffic: pass 1 the probe and its holder, pass 5 the pressure.  A
# median over both is a number that describes neither.
#
# So on a line that HAS pass-5 cells these two columns are reduced over the
# pass-5 cells alone -- the witness, which is what G8 and G10 judged and what
# ds §4.1's second x axis means.  Every other counter column keeps the plain
# rule: pass 5 leaves them empty by construction (the probe blanks the reject
# and occupancy ratios there, because those are defined as the PROBE's
# queueing), so they cannot be contaminated.
WITNESS_COLS = ("chaX_ins_per_s", "chaY_ins_per_s")


def _counters(rs):
    """Median of each PMON column over the cells that carry it (see
    COUNTER_COLS).  A column no cell carried stays EMPTY, never 0 -- an empty
    cell means "this pass did not run here", and a 0 would read as "measured,
    and it was zero", which is the opposite claim."""
    witness = [r for r in rs if str(r.get("pmon_pass") or "").strip() == "5"]
    # ON A MIXTURE LINE PASS 5 IS NOT THE WITNESS, IT IS THE BLIND SPOT
    # (mixture-line ds §10 item 5).  It counts PRQ, and port 0 under
    # TGEN_MODE_PRESSURE puts no insert there -- so `chaX_ins_per_s` taken
    # from it is a flat 0 for a CHA that is doing 55 M inserts/s of the host
    # half's traffic.  Pass 1 is the half G8/G10 judge on that line, so it is
    # the half this summary carries; pass 5's zero stays in the run's own
    # result.csv, which is where the anomaly is recorded.
    if any(r.get("victim_owner") == "mix" for r in rs):
        witness = []
        # ...AND ITS CELLS LEAVE THE PLAIN MEDIAN TOO.  Runs taken before
        # 2026-08-26 wrote `chaX_rej_per_ins` / `chaX_occ_per_ins` as 0.000 on
        # a pass whose queue took no request at all -- a ratio with a zero
        # denominator, spelled as a measurement.  Pooled with pass 1's 255.8
        # that put 127.9 in the frozen summary, half of a number nobody
        # measured.  The probe now leaves those two EMPTY (home_interf_probe.c,
        # "A RATIO WITH NO DENOMINATOR IS EMPTY, NOT 0"), which makes this
        # exclusion redundant for new runs and correct for the old ones.
        #
        # Nothing is lost by dropping the whole pass: on a mixture line pass 5
        # carries only the CHA X/Y columns, and their zeros are the record of
        # the zero-PRQ anomaly -- which lives in the run's own result.csv,
        # never averaged into a summary.
        rs = [r for r in rs if str(r.get("pmon_pass") or "").strip() != "5"]
    out = {}
    for c in COUNTER_COLS + MIX_COLS:
        src = witness if (witness and c in WITNESS_COLS) else rs
        vals = [fnum(r[c]) for r in src if r.get(c) not in (None, "")]
        vals = [v for v in vals if v == v]                  # drop NaN
        out[c] = "%.6g" % median(vals) if vals else ""
    return out


def _line_key(r):
    """ds §7's line key, in the ds's order.  Two members are new in v2 and both
    are load-bearing.

    `press_release` is in the key because it carries G14's verdict (see
    GATE_REFUSE): the probe writes `victim?`, not `victim`, on a device `alloc`
    line whose self-witness failed, so that line lands on its own key and can
    never be pooled with -- or read as -- a witnessed one.  Nothing in this
    file normalises that string.

    `campaign_kind` is in the key because a `quick` ladder is 16 reps over 3
    rungs with quarter-second phases (ds §4.1).  Pooling its samples with
    a normal run's would build one point out of two experiments."""
    return (r["__row__"], r["press_sf"], r["victim_owner"],
            r.get("press_site") or "", r.get("press_release") or "",
            r.get("press_hint") or "", r["cha_rel"],
            r.get("same_set_k") or "", r["__ncpu__"], r["__camp__"],
            r["__ring__"])


def _tag(lkey, tgt=None):
    """A line's name for provenance messages: the ds §7 key with its default
    parts left out, so a message stays as short as it was before v2 widened the
    key.  `tgt` appends the rung's target when there is one."""
    row, sf, own, site, rls, hint, crel, k, ncpu, camp, ring = lkey
    name = "%s/%s.%s" % (row, sf, own)
    if site and site != "home":
        name += "@" + site
    if rls:
        name += ":" + rls
    if hint:
        name += "/" + hint
    name += "/" + crel
    if k:
        name += "(K=%s)" % k
    if camp != "normal":
        name += "[%s]" % camp
    # Only a NON-default ring is named, so every message about the 2^13 runs
    # that predate v2.7 reads exactly as it did.
    if ring and ring != "8192":
        name += "{ring=%s}" % ring
    return name if tgt is None else "%s tgt=%g" % (name, tgt)


def _line_col(rs, col, tag, prov):
    """A column that describes the LINE but is NOT in the key (ds §7 keeps
    arena_lines / arena_band_k out of it).  One value passes through.  Several
    means two differently-built arenas were pooled into one point, which is a
    methodology fault rather than a rounding difference -- so it is joined with
    `|` and named in provenance instead of being silently reduced away."""
    vals = sorted({(r.get(col) or "") for r in rs})
    if len(vals) == 1:
        return vals[0]
    prov["caveats"].append("%s: %s disagrees across the pooled cells (%s)"
                           % (tag, col, ", ".join(v or "-" for v in vals)))
    return "|".join(vals)


def reduce_rows(rows, prov, pool_out):
    lines = {}
    for r in rows:
        lines.setdefault(_line_key(r) + (fnum(r["press_target_gib_s"]),),
                         []).append(r)

    # rung = rank of the target inside its line, so host GiB/s and device
    # Mop/s ladders both count 0, 1, 2, ... and rung 0 is the anchor.
    # `unpaced` is target -1 in the runner's CSV (ds §4.1 ladder ends with it);
    # it is the TOP rung, so a negative target ranks after every finite one.
    ranks = {}
    for key in lines:
        ranks.setdefault(key[:-1], set()).add(key[-1])
    ranks = {lk: sorted(v, key=lambda t: float("inf") if t < 0 else t)
             for lk, v in ranks.items()}

    # A LINE THAT SPELLS ITS RELEASE TWO WAYS IS WORTH SAYING OUT LOUD.  G14 is
    # judged per cell but its verdict is written per line, so the two spellings
    # `victim` and `victim?` should never both appear on one otherwise-identical
    # ladder.  If they do, the rungs get ranked inside each spelling separately
    # and the two half-ladders both look complete -- exactly the kind of quiet
    # mis-ranking that reaches a figure.  Name it; do not merge it.
    spellings = {}
    for key in lines:
        k = key[:4] + key[5:-1]                       # the key minus release
        spellings.setdefault(k, set()).add(key[4])
    for k, v in sorted(spellings.items()):
        if len(v) > 1:
            prov["caveats"].append(
                "%s: press_release is spelled %s on the same ladder -- each "
                "spelling was ranked into rungs on its own (G14, ds §5.3)"
                % (_tag(k[:4] + ("*",) + k[4:]), " and ".join(sorted(v))))

    out = []
    for key, rs in sorted(lines.items()):
        row, sf, owner, site, rls, hint, rel, k, ncpu, camp, ring = key[:-1]
        tgt = key[-1]
        tag = _tag(key[:-1], tgt)
        # THE DROP IS PER CELL, NOT PER POINT, and that is the whole reason
        # GATE_REFUSE is checked here rather than on the OR over the group.
        # One (line, rung) is 3 reps x up to 4 PMON passes = up to 12 cells,
        # and every bit in GATE_REFUSE is judged on ONE cell's own numbers:
        # G2 on that cell's block boundaries, G8 on that cell's CHA X and Y,
        # G10 on that cell's own X-vs-Y rule, FEW on that cell's buffer.  OR-ing
        # them threw away up to eleven good cells because of one -- measured
        # 2026-08-23: `intraC/lookup.home/diff tgt=60` vanished from the figure
        # over a single late block in one of its six cells, leaving a hole in
        # the control curve that the other five cells could have filled.
        #
        # So: drop the cells that failed, keep the rest, and let the point
        # disappear only when NOTHING survives.  `gate_flags` in the output is
        # the OR over the KEPT cells, so a point never advertises a bit none of
        # its cells carry; the dropped cells are named in provenance instead.
        keep, drop = [], []
        for r in rs:
            (drop if int(fnum(r["gate_flags"]) or 0) & GATE_REFUSE
                  else keep).append(r)
        if drop:
            why = " + ".join(sorted({
                n for r in drop for b, n in GATE_NAMES.items()
                if int(fnum(r["gate_flags"]) or 0) & b}))
            where = "%s: %d of %d cells dropped, %s" % (tag, len(drop), len(rs),
                                                        why)
            if keep:
                prov["caveats"].append(where + " -- the point is the other "
                                       "%d" % len(keep))
            else:
                prov["gaps"].append(where + " -- NOTHING left, the point is "
                                    "missing from the figure")
                continue
        rs = keep
        gate = 0
        for r in rs:
            gate |= int(fnum(r["gate_flags"]) or 0)
        for b, n in GATE_NOTE.items():
            if gate & b:
                prov["caveats"].append("%s: %s (gate 0x%x)" % (tag, n, gate))
        samp = [s for r in rs for s in r["__samp__"]]
        if samp:
            conv = samp[0][1]
            (q25, q50, q75), n = sample_pool.percentiles([h for h, _ in samp],
                                                         [0.25, 0.50, 0.75])
            p25, p50s, p75 = conv.ns(q25), conv.ns(q50), conv.ns(q75)
            # the pooled histogram, archived in the original domain
            counts, n2 = sample_pool.pool([h for h, _ in samp])
            # THE LABEL IS THE WHOLE ds §7 KEY, not a readable subset of it.
            # This archive outlives `log/`, so a label that does not name its
            # line uniquely leaves two pooled histograms nobody can tell apart
            # -- and since v2 the key has ten members, four of them new.
            label = ("row=%s press_sf=%s victim_owner=%s press_site=%s "
                     "press_release=%s press_hint=%s cha_rel=%s same_set_k=%s "
                     "press_ncpu=%s campaign_kind=%s target=%g "
                     "domain=%s tsc_per_ns=%s hops=%s"
                     % (row, sf, owner, site or "-", rls or "-", hint or "-",
                        rel, k or "-", ncpu or "-", camp, tgt,
                        "ps" if conv.kind == "dev" else "ticks",
                        conv.tpn if conv.kind == "host" else "-",
                        conv.hops if conv.kind == "host" else "-"))
            vals = sorted(counts)
            pool_out.append("R n=%d unit=1 min=%d max=%d type=u64 src=pooled label=%s"
                            % (n2, int(vals[0]), int(vals[-1]), label))
            pool_out.append("H " + " ".join("%d:%d" % (int(v - vals[0]), counts[v])
                                            for v in vals))
        else:
            p25 = p75 = float("nan")
            p50s = None
            n = 0
        p50_rep = median([fnum(r["co_p50_ns"]) for r in rs])
        bps = median([fnum(r["press_achieved_gib_s"]) for r in rs]) * GIB
        if row in DEV_ROWS:
            # THE DEVICE ROWS HAVE NO fwd_per_hop: the probe is the CXL device and
            # there is no core counter to witness the forward.  Their G1 is the
            # iMC form (probe: imc_cas_rd per holder-swept line < 2.2 at rung 0 on
            # an LS-home nc row) and it lands in gate_flags bit 0x200 like the
            # host rows' -- so g1 here is 1.0 when that bit is clear on every cell
            # and 0.0 otherwise, which the plot reads through the same G1_FLOOR.
            g1 = 0.0 if any(int(fnum(r["gate_flags"]) or 0) & G1_FLAG for r in rs) else 1.0
        else:
            g1 = median([fnum(r["fwd_per_hop"]) for r in rs])
        out.append({
            "row": row, "press_sf": sf, "victim_owner": owner,
            # VERBATIM from the key, `victim?` included (G14, ds §5.3).  It used
            # to be read off the first cell; taking it from the key is the same
            # string and says why it cannot vary inside a point.
            "press_release": rls, "cha_rel": rel,
            "same_set_k": k,
            "rung": ranks[key[:-1]].index(tgt),
            "press_target_gib_s": "%g" % tgt,
            "press_bytes_per_s": "%.0f" % bps,
            # p50 is the pooled SAMPLE median when samples exist, else the
            # across-rep median of the printed p50s; the two agree within a
            # quantum (checked in read_run) so the choice only matters when
            # samples are missing -- and then the bars are empty, not faked.
            "p50_ns": "%.2f" % (p50s if p50s is not None else p50_rep),
            "p25_ns": "" if p25 != p25 else "%.2f" % p25,
            "p75_ns": "" if p75 != p75 else "%.2f" % p75,
            "n_samples": str(n) if n else "",
            "g1": "" if g1 != g1 else "%.3f" % g1,
            "gate_flags": "%d" % gate,
            "reps": str(len({r["rep"] for r in rs})),
            "passes": str(len({r["pmon_pass"] for r in rs})),
            "cells": str(len(rs)),
            "cells_dropped": str(len(drop)),
            **_counters(rs),
            "press_site": site, "press_hint": hint,
            "arena_lines": _line_col(rs, "arena_lines", tag, prov),
            "arena_band_k": _line_col(rs, "arena_band_k", tag, prov),
            "campaign_kind": camp,
            "press_ncpu": ncpu,
            "ring_lines": ring,
            "run_ids": " ".join(sorted({r["run_id"] for r in rs})),
        })
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--allow-missing-samples", action="store_true")
    ap.add_argument("--archive-full", action="store_true",
                    help="also copy each run's whole samples.txt, gzipped, into data/samples/")
    ap.add_argument("--out-dir", default=None,
                    help="write summary/provenance/samples HERE instead of data/ (a smoke "
                         "extraction must not overwrite the frozen figure inputs)")
    a = ap.parse_args(argv)
    global DATA_DIR, SAMPLES_DIR, OUT_CSV, OUT_PROV, OUT_POOL
    if a.out_dir:
        DATA_DIR = a.out_dir
        SAMPLES_DIR = os.path.join(DATA_DIR, "samples")
        OUT_CSV = os.path.join(DATA_DIR, "summary_sfb.csv")
        OUT_PROV = os.path.join(DATA_DIR, "provenance.json")
        OUT_POOL = os.path.join(SAMPLES_DIR, "sfb_pooled_hist.txt.gz")
        os.makedirs(SAMPLES_DIR, exist_ok=True)

    prov = {"extractor": "extract_sfb.py", "git_sha": git_sha(),
            "spec": "doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md",
            "extracted_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "runs": [], "runs_without_samples": [],
            "join": {"attached": 0, "unmatched": 0, "agree": 0, "differ": 0, "worst_ns": 0.0},
            "gaps": [], "caveats": [], "archive_full": a.archive_full}
    rows = []
    for run in a.runs:
        rows.extend(read_run(run.rstrip("/"), a.allow_missing_samples, prov))
    if prov["join"]["differ"]:
        sys.exit("samples: %d records do not reproduce the printed p50 (worst %.3f ns) "
                 "-- the join is wrong, not the data; fix before freezing"
                 % (prov["join"]["differ"], prov["join"]["worst_ns"]))

    pool_out = []
    summary = reduce_rows(rows, prov, pool_out)

    os.makedirs(SAMPLES_DIR, exist_ok=True)
    with open(OUT_CSV, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=OUT_COLS)
        w.writeheader()
        w.writerows(summary)
    with gzip.open(OUT_POOL, "wt") as fh:
        fh.write("# plat_samples v1 (pooled by extract_sfb.py) -- one record per summary line,\n"
                 "# ORIGINAL domain (see label: domain=ticks|ps, tsc_per_ns, hops); unit=1.\n")
        fh.write("\n".join(pool_out) + "\n")
    if a.archive_full:
        for st in prov["runs"]:
            if not st["samples_file"]:
                continue
            # NAMED BY CAMPAIGN *AND* RUN, because run_id alone COLLIDES.
            # run_id is basename(--out-dir), and the campaign script gives
            # every campaign the same run names (`sfb_intraC__fwd_home`, ...)
            # under a differently-stamped parent.  Archiving a second campaign
            # under the same name would silently overwrite the first one's raw
            # samples -- which is the one thing this archive exists to prevent,
            # and it would not be noticed until someone needed them.
            camp = os.path.basename(os.path.dirname(
                os.path.abspath(st["run"].rstrip("/"))))
            dst = os.path.join(SAMPLES_DIR,
                               "%s__%s.samples.txt.gz" % (camp, st["run_id"]))
            with open(st["samples_file"], "rb") as src:
                blob = src.read()
            if os.path.exists(dst):
                # RE-EXTRACTING OVER RUNS THAT ARE ALREADY ARCHIVED IS NORMAL,
                # and it is how a NEW line is added without touching the old
                # ones: the summary is rebuilt from every source run at once,
                # so all of them come back through here.  An identical archive
                # is therefore not a collision -- it is the same run, again.
                #
                # A DIFFERENT one still is, and it still stops the run: that is
                # two runs claiming one name, and overwriting would destroy the
                # only copy of one campaign's raw samples.  The comparison is
                # on the DECOMPRESSED bytes, because gzip embeds a timestamp
                # and two gzips of one file do not match byte for byte.
                try:
                    with gzip.open(dst, "rb") as have:
                        same = have.read() == blob
                except OSError:
                    same = False
                if not same:
                    sys.exit("%s already exists with DIFFERENT content: two "
                             "runs would archive to the same file.  Rename one "
                             "--out-dir; nothing was overwritten." % dst)
                st["archived_full"] = os.path.relpath(dst, HERE)
                continue
            with gzip.open(dst, "wb") as out:
                out.write(blob)
            st["archived_full"] = os.path.relpath(dst, HERE)
    with open(OUT_PROV, "w") as fh:
        json.dump(prov, fh, indent=1)
    print("%d summary lines, %d pooled histograms, join %s, %d gaps, "
          "%d kept with a caveat%s"
          % (len(summary), len(pool_out) // 2, prov["join"], len(prov["gaps"]),
             len(prov["caveats"]),
             "; %d runs WITHOUT samples" % len(prov["runs_without_samples"])
             if prov["runs_without_samples"] else ""))


if __name__ == "__main__":
    main()
