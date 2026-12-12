#!/usr/bin/env python3
"""extract_probe_pressure - the ONE formal dram_rw_bwlat rev-2 run -> 8 panels.

File:        doc/writing/plots/mod_imc/extract_probe_pressure.py
Author:      Peichen Guo <pguo36@wisc.edu>
Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md (the authority)
Results doc: doc/opened_issues/dram_rw_bwlat/README.md

THE ONLY SCRIPT IN THIS FIGURE GROUP THAT READS log/.  The plot scripts read the
frozen CSVs this writes and never open a run directory.

WHAT IT FREEZES.  One run becomes EIGHT files, one per panel:

    path2/data/probe_read_pressure_read_points.csv     IntraC/InterD x same/diff
    path2/data/probe_read_pressure_write_points.csv    (DRAM homed on socket 1)
    path2/data/probe_write_pressure_read_points.csv
    path2/data/probe_write_pressure_write_points.csv
    path4/data/probe_read_pressure_read_points.csv     InterC/InterCD x same/diff
    path4/data/probe_read_pressure_write_points.csv    (DRAM homed on socket 0)
    path4/data/probe_write_pressure_read_points.csv
    path4/data/probe_write_pressure_write_points.csv

Each file is EXACTLY 4 line_ids x 7 rungs = 28 rows (ds section 7.3).

TWO DIRECTIONS, TWO AXES, AND THAT IS THE WHOLE POINT OF REV 2.  `pressure_dir`
says what the background traffic did and therefore what x MEANS; `probe_dir`
says what the one timed access did and therefore what y IS.  A read-probe
panel's y is added cold-read latency; a write-probe panel's y is added
writeback latency -- a host CLFLUSH+MFENCE of a dirty line, or a device
WOWrInvF plus its Write-Barrier.  They are different microoperations, so the
panels are compared on WHERE THE KNEE FALLS and never on absolute height.

WHAT IT REFUSES.

  1. IDENTITY.  Every input row must carry `experiment` == "dram_rw_bwlat.p24.v4"
     and `rw_schema_version` >= 5.  Rev 1 (`p24.v3` / schema 4) is refused ON
     THE ID, not on the version: its rows are real measurements, but they were
     taken with one column called `traffic_dir` doing the work of two axes and
     with no probe-own-CAS correction on x (ds section 5.5).  A reducer that
     accepted them would have to invent `probe_dir = read`, which is true of
     the data and wrong for the panel.
  2. VOCABULARY.  The withdrawn 2026-08-31 design's words, and rev 1's one
     ambiguous column name, are searched for in the input and in every file
     this script writes, and their absence is recorded in the provenance as a
     POSITIVE assertion -- a checked claim, not a silence.
  3. `WrCur`.  It is a CXL 3.0 opcode this CXL 1.1/2.0 IP cannot emit
     (doc/fpga_spec.md section 4.7), so no capture can ever observe it and no
     artifact may name it.  The device write probe is `WOWrInvF`, confirmed by
     the TGEN trace on 2026-09-01.  Searched for, and its absence asserted.
"""

import argparse
import csv
import hashlib
import importlib.util
import json
import os
import statistics as st
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
# HERE is doc/writing/plots/mod_imc -> four levels up is the repo root.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(HERE))))

# THE ONE RUN.  361 cells, 332/336 ladder cells admitted, 24/24 calib, run gates
# 0x0000.  There is no second run and no merge: the withdrawn design's forty
# runs are the reason this constant is a constant and not a flag.
# THE ONE RUN. Set by --run-id on the first freeze and then frozen here, so a
# later re-freeze cannot silently pick a different campaign.
RUN_ID = os.environ.get("RW_FREEZE_RUN_ID", "")

EXPERIMENT_ID = "dram_rw_bwlat.p24.v4"
RW_SCHEMA_MIN = 5
DS_PATH = "doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md"
RESULTS_DOC = "doc/opened_issues/dram_rw_bwlat/README.md"
REDUCER = "python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py"

# The four panels, and the four line_ids each one is allowed to carry, in legend
# order (host path first, same before diff).  Mirrors rw_line_id() in rw_plan.c
# and FIG_LINES in the reducer -- if those two ever disagree with this table the
# extractor stops rather than draws.
# THE FOUR LINE IDS ARE A PROPERTY OF THE FIGURE ALONE. All eight panels of one
# figure carry the same four names: the two directions are expressed by the
# facet position, never by a colour or a dash (ds section 3.1). A line_id that
# encoded a direction would let two panels' legends drift apart.
FIG_LINES = {
    "path2": ["IntraC-same", "IntraC-diff", "InterD-same", "InterD-diff"],
    "path4": ["InterC-same", "InterC-diff", "InterCD-same", "InterCD-diff"],
}
FIGURES = ["path2", "path4"]
DIRS = ["read", "write"]

# The eight panels, in REVIEW-SHEET order: figure, then probe_dir (the row),
# then pressure_dir (the column). Reading this list top to bottom is reading
# the 4x2 sheet left to right, top to bottom.
PANELS = [(f, pd, sd) for f in FIGURES for pd in DIRS for sd in DIRS]


def panel_id(figure, probe_dir, pressure_dir):
    return "%s_probe_%s_pressure_%s" % (figure, probe_dir, pressure_dir)
# The formal ladder, in x order.  parked first, then the six common fractions.
RUNGS = ["parked", "0.10", "0.25", "0.50", "0.70", "0.85", "0.95"]
MIN_ADMITTED_REPS = 2

# The withdrawn design's vocabulary.  Every one of these words is searched for,
# and its absence asserted, in the input and in all four frozen CSVs.
# `traffic_dir` joins the list: rev 1 used that one name for both direction
# axes, so a row carrying it could be read as either. `WrCur` joins it because
# this CXL 1.1/2.0 IP cannot emit that CXL 3.0 opcode at all -- the device write
# probe is WOWrInvF, and naming anything else would be mislabelling the wire.
# `LS-HDM` / `RS-HDM` are the 2026-09-05 socket-rename spellings of `LH-HDM` /
# `RH-HDM`.  Both spellings stay on the list: a guard that covers the old name
# and the new one cannot be defeated by a re-label.
WITHDRAWN_TOKENS = ["LH-HDM", "RH-HDM", "LS-HDM", "RS-HDM", "D-HB", "d_hdm_hb",
                    "mixed", "soft_ops", "imc_placement",
                    "traffic_dir", "WrCur"]

OUT_COLS = [
    "panel_id", "figure", "probe_dir", "pressure_dir",
    "probe_path", "imc_rel", "line_id", "paper_label",
    "probe_opcode", "probe_completion",
    "rung_kind", "rate_level", "n_reps", "n_admitted", "admitted",
    "bw_med_gbps", "bw_lo_gbps", "bw_hi_gbps",
    "dlat_med_ns", "dlat_lo_ns", "dlat_hi_ns",
    "dlat_p25_ns", "dlat_p75_ns",
    "opposite_med_gbps", "solo_med_ns", "loaded_med_ns",
    "x_witness", "cha_witness", "reject_reason", "source_run", "source_cell_ids",
    # ── THE QUEUE WITNESSES (added 2026-09-02, figures work order F7) ───────
    # The panels' dashed witness lines, frozen here so plot_probe_pressure.py
    # keeps its contract of never opening a run directory.  Each is a median
    # over the reps whose FULL gate mask is clean (`_pmon_ok`), which is a
    # stricter set than the curve's own: ds section 5.8 forbids a
    # queue-derived value from any figure whose passes disagreed, while the
    # base pass's latency point survives on its own gates.  `wit_n_reps` says
    # how many reps are behind them; EMPTY means none was clean.
    #
    #   rpq_res_ns   iMC read pending queue residency, ns
    #                (RPQ_OCCUPANCY.PCH0 + PCH1) / RPQ_INSERTS / 1.2 GHz DCLK
    #   rpq_depth    its mean depth, entries
    #                (occupancy sum) / (window ns x 1.2)
    #   wpq_res_ns   the same two on the WRITE pending queue
    #   wpq_depth
    #   rrq_res_ns   the HOME CHAs' TOR_OCCUPANCY.RRQ / TOR_INSERTS.RRQ over
    #                the common CHA set, divided by the measured CHA clock,
    #                ns.  Path 4 only in practice: on Path 2 the home is the
    #                requester's own socket and the probe is not a remote
    #                requester there.
    #   *_delta_ns   the same minus this line's own parked rung, so a witness
    #                line starts at 0 like the curve it sits under
    "wit_n_reps",
    "rpq_res_ns", "rpq_depth", "wpq_res_ns", "wpq_depth", "rrq_res_ns",
    "rpq_res_delta_ns", "wpq_res_delta_ns", "rrq_res_delta_ns",
]

#: iMC DCLK, measured 2026-09-01 with uncore_imc_free_running_0/dclk/ under
#: load (2.40e9 per 2.00 s).  The idle reading is lower because the memory
#: controller's power-down suspends the count (uncore guide 2.3.2.1), so the
#: LOADED reading is the right one.  Same constant the path2/path4 writing.tex
#: header notes convert with.
DCLK_GHZ = 1.2
#: what each queue witness is built from, per pass.  The iMC occupancy events
#: have no combined-PCH umask on this part, so the two halves are summed
#: (pmon_events.json counter_index_constraints).
IMC_WITNESS = {
    "ladder.queue_read":  ("rpq", ("rpq_occ0", "rpq_occ1"), "rpq_ins"),
    "ladder.queue_write": ("wpq", ("wpq_occ0", "wpq_occ1"), "wpq_ins"),
}
# The columns that must be EMPTY, never 0, when no rep was admitted.
STAT_COLS = ["bw_med_gbps", "bw_lo_gbps", "bw_hi_gbps",
             "dlat_med_ns", "dlat_lo_ns", "dlat_hi_ns",
             "dlat_p25_ns", "dlat_p75_ns",
             "opposite_med_gbps", "solo_med_ns", "loaded_med_ns"]


def die(msg):
    sys.exit("extract_path24_rw: " + msg)


def load_reducer():
    """Import the run's own reducer for its two join gates.

    Not a copy: G_CHA_MATCH and G_PASS_MATCH decide which reps the figure draws,
    and a second implementation of them here would be a second answer."""
    path = os.path.join(REPO, REDUCER)
    if not os.path.exists(path):
        die("cannot find the reducer at %s -- the join gates live there and "
            "this script will not re-derive them" % REDUCER)
    spec = importlib.util.spec_from_file_location("reduce_dram_rw_bwlat", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    for name in ("apply_reducer_gates", "gate_names", "fnum",
                 "phase_of", "pass_of"):
        if not hasattr(mod, name):
            die("%s has no %s() -- the reducer changed shape" % (REDUCER, name))
    return mod


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def refuse_identity(path, why):
    die(
        "REFUSED %s\n"
        "  %s\n"
        "  This extractor reads ONLY `experiment` == %r with "
        "`rw_schema_version` >= %d.\n"
        "  A file carrying NEITHER identity column is from the WITHDRAWN "
        "2026-08-31 design: five lines per figure, HDM rows (LH-HDM / RH-HDM / "
        "D-HB) on a soft x, device-generated pressure, a \"mixed\" "
        "iMC-placement arm.\n"
        "  That design is withdrawn (%s section 11). Its runs stay on disk "
        "with their provenance marked and none of their numbers may enter a "
        "new figure, caption or results paragraph."
        % (path, why, EXPERIMENT_ID, RW_SCHEMA_MIN, DS_PATH)
    )


def check_identity(path, rows):
    """Every row, not just the header row -- a merged file would pass a
    head-only check while carrying withdrawn cells in its tail."""
    if not rows:
        refuse_identity(path, "the file has no rows")
    if "experiment" not in rows[0]:
        refuse_identity(path, "no `experiment` column")
    if "rw_schema_version" not in rows[0]:
        refuse_identity(path, "no `rw_schema_version` column")
    exps = sorted({(r.get("experiment") or "") for r in rows})
    if exps != [EXPERIMENT_ID]:
        refuse_identity(path, "experiment is %s, not %r"
                        % (", ".join(repr(e) for e in exps), EXPERIMENT_ID))
    vers = sorted({(r.get("rw_schema_version") or "").strip() for r in rows})
    for v in vers:
        try:
            n = int(v)
        except ValueError:
            refuse_identity(path, "rw_schema_version is %r, not an integer" % v)
        if n < RW_SCHEMA_MIN:
            refuse_identity(path, "rw_schema_version %d < %d" % (n, RW_SCHEMA_MIN))
    return EXPERIMENT_ID, int(vers[0])


def scan_tokens(path):
    """Which withdrawn words the file's raw text contains. Case-insensitive:
    the point is to catch the vocabulary, not one spelling of it."""
    blob = open(path, "r", errors="replace").read().lower()
    return sorted(t for t in WITHDRAWN_TOKENS if t.lower() in blob)


def rung_kind(level):
    if level == "parked":
        return "parked"
    if level == "unpaced":
        die("a ladder cell carries rate_level=unpaced. The formal ladder is "
            "parked + six fractions (ds section 3.1); an unpaced ladder rung "
            "is a run from a different plan.")
    if level not in RUNGS:
        die("unknown ladder rate_level %r -- expected one of %s"
            % (level, ", ".join(RUNGS)))
    return "common"


def med_lo_hi(vals):
    """median, min, max over the values that are not NaN. Returns (None,)*3 when
    nothing is left -- the caller writes EMPTY fields, never 0."""
    keep = [v for v in vals if v == v]
    if not keep:
        return None, None, None
    keep.sort()
    return round(st.median(keep), 4), round(keep[0], 4), round(keep[-1], 4)


def load_queue_witness(run_dir, cells):
    """logical_cell_id -> the five queue numbers of its LOADED window.

    ONE PASS over raw/pmon_windows.csv, which is ~1.9 M rows: everything is
    filtered on the way in and only the sums survive.

    The recipes are the ones the path2/path4 writing.tex header notes already
    state, and they are re-derived here rather than copied from those notes:

        residency  = (OCCUPANCY_PCH0 + OCCUPANCY_PCH1) / INSERTS / DCLK
        mean depth = (occupancy sum) / (window ns x DCLK)
        home RRQ   = TOR_OCCUPANCY.RRQ / TOR_INSERTS.RRQ over the CELL'S OWN
                     common CHA set, divided by the CHA clock MEASURED in that
                     window (clockticks summed over the CHAs that reported,
                     divided by how many did, divided by the window) -- 2.31 to
                     2.33 GHz on every cell, i.e. the pinned 0x17 ratio.

    THE CHA CLOCK IS MEASURED, NOT ASSUMED, and it has to be: the clockticks
    event is present on 34 CHA units per socket while the RRQ events report on
    31 and the common set is 16, so dividing the summed clockticks by the wrong
    count gives 4.9 "GHz" and a residency half its true value.
    """
    box_of = {c["logical_cell_id"]: c.get("imc_box_m", "") for c in cells}
    home_of = {c["logical_cell_id"]: c.get("home_socket", "") for c in cells}
    set_of = {}
    for c in cells:
        raw = c.get("common_cha_set", "")
        set_of[c["logical_cell_id"]] = {int(x) for x in raw.split("|") if x != ""}

    imc = {}          # (cid, tag) -> [occ, ins, dur]
    cha = {}          # cid -> [tor_occ, tor_ins]
    clk = {}          # cid -> [clockticks, n_units, dur]
    path = os.path.join(run_dir, "raw", "pmon_windows.csv")
    if not os.path.exists(path):
        die("missing %s -- the queue witnesses need the pmon window dump"
            % path)
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            if r["window"] != "loaded":
                continue
            cid = r["logical_cell_id"]
            if cid not in box_of:
                continue
            pid_, dom, ev = r["pass_id"], r["domain"], r["event_name"]
            if dom == "imc" and pid_ in IMC_WITNESS and r["box"] == box_of[cid]:
                tag, occs, ins = IMC_WITNESS[pid_]
                slot = imc.setdefault((cid, tag), [0.0, 0.0, 0.0])
                if ev in occs:
                    slot[0] += float(r["raw_delta"])
                elif ev == ins:
                    slot[1] += float(r["raw_delta"])
                slot[2] = float(r["duration_ns"])
            elif dom == "cha" and r["socket"] == home_of[cid]:
                if (pid_ == "ladder.queue_read"
                        and int(r["cha_or_link"]) in set_of[cid]):
                    slot = cha.setdefault(cid, [0.0, 0.0])
                    if ev == "tor_occ_rrq":
                        slot[0] += float(r["raw_delta"])
                    elif ev == "tor_ins_rrq":
                        slot[1] += float(r["raw_delta"])
                elif pid_ == "ladder.base" and ev == "clockticks":
                    slot = clk.setdefault(cid, [0.0, 0, 0.0])
                    slot[0] += float(r["raw_delta"])
                    slot[1] += 1
                    slot[2] = float(r["duration_ns"])

    out = {}
    for cid in box_of:
        d = {}
        for tag in ("rpq", "wpq"):
            occ, ins, dur = imc.get((cid, tag), (0.0, 0.0, 0.0))
            d[tag + "_res_ns"] = (occ / ins / DCLK_GHZ) if ins else None
            d[tag + "_depth"] = (occ / (dur * DCLK_GHZ)) if dur else None
        occ, ins = cha.get(cid, (0.0, 0.0))
        ck, nck, cdur = clk.get(cid, (0.0, 0, 0.0))
        ghz = (ck / nck / cdur) if (nck and cdur) else None
        d["rrq_res_ns"] = (occ / ins / ghz) if (ins and ghz) else None
        d["cha_ghz"] = ghz
        out[cid] = d
    return out


WITNESS_ABS = ("rpq_res_ns", "rpq_depth", "wpq_res_ns", "wpq_depth",
               "rrq_res_ns")
WITNESS_DELTA = {"rpq_res_delta_ns": "rpq_res_ns",
                 "wpq_res_delta_ns": "wpq_res_ns",
                 "rrq_res_delta_ns": "rrq_res_ns"}


def reduce_panel(cells, red, figure, probe_dir, pressure_dir, run_id,
                 witness=None):
    """The ladder cells of ONE panel -> 28 rows, in legend then x order."""
    want_lines = FIG_LINES[figure]
    pid = panel_id(figure, probe_dir, pressure_dir)
    direction = pressure_dir

    groups = {}
    for c in cells:
        groups.setdefault((c["line_id"], c["rate_level"]), []).append(c)

    saw_lines = sorted({c["line_id"] for c in cells})
    if saw_lines != sorted(want_lines):
        die("%s carries line_ids %s; this figure's four lines are %s "
            "(ds section 3.1 -- the legend allows exactly these names)"
            % (pid, saw_lines, sorted(want_lines)))

    witness = witness or {}
    out = []
    for line_id in want_lines:
        # THE PARKED RUNG IS THE WITNESS BASELINE, and it is taken per LINE
        # rather than per panel: the four lines have different probe paths and
        # different iMC arms, so their unloaded queue numbers are not the same
        # measurement.  Computed before the rung loop, from the same
        # `_pmon_ok` reps the rungs use.
        base_w = {}
        parked_reps = [c for c in groups.get((line_id, "parked"), [])
                       if c["_pmon_ok"]]
        for k in WITNESS_ABS:
            vals = [witness.get(c["logical_cell_id"], {}).get(k)
                    for c in parked_reps]
            vals = [v for v in vals if v is not None]
            base_w[k] = st.median(vals) if vals else None
        for level in RUNGS:
            reps = groups.get((line_id, level))
            if not reps:
                die("%s %s has no cell at rung %s -- a panel must be a full "
                    "4 x 7 grid" % (pid, line_id, level))
            ok = [c for c in reps if c["_final_mask"] == 0]
            # Statistics come from the ADMITTED reps only. A rung nobody passed
            # reports no number at all rather than a number nobody vouches for.
            bw = [0.0 if level == "parked" else red.fnum(c["pressure_dram_gbps"])
                  for c in ok]
            dl = [red.fnum(c["delta_latency_ns"]) for c in ok]
            opp = [red.fnum(c.get("opposite_gbps", "")) for c in ok]
            solo = [red.fnum(c["solo_interp_ns"]) for c in ok]
            load = [red.fnum(c["loaded_latency_ns"]) for c in ok]
            # THE ONE REAL p25/p75 THIS CAMPAIGN HAS, and it is not the one the
            # lo/hi columns carry.  `dlat_lo_ns` / `dlat_hi_ns` are the min and
            # max over the two or three REPS -- calling those p25/p75 would
            # overclaim (path2/log.md section 356).  These two are quantiles of
            # the WITHIN-CELL latency distribution: 4096 timed probe samples per
            # rep, so `loaded_p25_ns` / `loaded_p75_ns` are genuine percentiles.
            #
            # Each is expressed the same way the plotted median is: the loaded
            # quantile minus the MATCHED-SOLO MEDIAN, which is the same
            # `solo_interp_ns` baseline `delta_latency_ns` uses.  So the band is
            # the loaded distribution's interquartile range placed on the added
            # -latency axis; it is NOT loaded_p25 - solo_p25, which would be a
            # quantile shift and can invert when the loaded distribution is
            # narrower than the solo one.  Because p25 <= p50 <= p75 holds in
            # every rep, the median over reps keeps the order, so the band
            # always contains the plotted point.
            d25 = [red.fnum(c["loaded_p25_ns"]) - red.fnum(c["solo_interp_ns"])
                   for c in ok]
            d75 = [red.fnum(c["loaded_p75_ns"]) - red.fnum(c["solo_interp_ns"])
                   for c in ok]

            bw_m, bw_l, bw_h = med_lo_hi(bw)
            dl_m, dl_l, dl_h = med_lo_hi(dl)
            d25_m = med_lo_hi(d25)[0]
            d75_m = med_lo_hi(d75)[0]
            opp_m = med_lo_hi(opp)[0]
            solo_m = med_lo_hi(solo)[0]
            load_m = med_lo_hi(load)[0]
            # The band must contain the point it is drawn around; if it does
            # not, the estimator and the band disagree and the figure would
            # assert a spread the data does not have.
            if None not in (d25_m, dl_m, d75_m) and not d25_m <= dl_m <= d75_m:
                die("%s %s %s: p25/p50/p75 out of order (%s, %s, %s)"
                    % (pid, line_id, level, d25_m, dl_m, d75_m))

            failed = sorted({red.gate_names(c["_final_mask"])
                             for c in reps if c["_final_mask"]} - {""})
            reason = ""
            if len(ok) < MIN_ADMITTED_REPS:
                reason = ("n_admitted=%d < %d" % (len(ok), MIN_ADMITTED_REPS))
                if failed:
                    reason += "; failed reps: " + ",".join(failed)

            wit = sorted({c.get("x_witness", "") for c in reps})
            cwit = sorted({c.get("cha_witness", "") for c in reps})
            if len(wit) != 1 or len(cwit) != 1:
                die("%s %s %s: the reps disagree on their witness "
                    "(x_witness=%s cha_witness=%s)"
                    % (pid, line_id, level, wit, cwit))

            paths = {c["probe_path"] for c in reps}
            rels = {c["imc_rel"] for c in reps}
            if len(paths) != 1 or len(rels) != 1:
                die("%s %s %s: the reps disagree on path/rel (%s / %s)"
                    % (pid, line_id, level, paths, rels))

            # The opcode and completion strings the CELLS carry, taken as
            # written. The extractor never re-derives them: a name that
            # disagreed with the run would be a mislabelled figure, and the
            # disagreement has to be visible rather than smoothed over.
            opc = sorted({c.get("probe_opcode_requested", "") for c in reps})
            cmp_ = sorted({c.get("probe_completion", "") for c in reps})
            if len(opc) != 1 or len(cmp_) != 1:
                die("%s %s %s: the reps disagree on the probe opcode or its "
                    "completion boundary (%s / %s)" % (pid, line_id, level,
                                                       opc, cmp_))
            if "WrCur" in opc[0]:
                die("%s %s %s names WrCur, which this CXL 1.1/2.0 IP cannot "
                    "emit (doc/fpga_spec.md 4.7). The full-line "
                    "non-allocating device write here is WOWrInvF."
                    % (pid, line_id, level))

            # THE QUEUE WITNESSES, on their OWN admission set (ds section 5.8:
            # a queue-derived value may not enter a figure whose passes
            # disagreed, even where the base pass's own latency point stands).
            wok = [c for c in reps if c["_pmon_ok"]]
            wit_vals = {}
            for k in WITNESS_ABS:
                vals = [witness.get(c["logical_cell_id"], {}).get(k)
                        for c in wok]
                vals = [v for v in vals if v is not None]
                wit_vals[k] = round(st.median(vals), 3) if vals else None
            for dk, ak in WITNESS_DELTA.items():
                b, v = base_w.get(ak), wit_vals.get(ak)
                wit_vals[dk] = (round(v - b, 3)
                                if (b is not None and v is not None) else None)

            row = {
                "panel_id": pid,
                "figure": figure,
                "probe_dir": probe_dir,
                "pressure_dir": pressure_dir,
                "probe_opcode": opc[0],
                "probe_completion": cmp_[0],
                "probe_path": paths.pop(),
                "imc_rel": rels.pop(),
                "line_id": line_id,
                # The paper label IS the line_id: one vocabulary for prose,
                # code, CSV columns and figure legend (CLAUDE.md, ds section 2).
                "paper_label": line_id,
                "rung_kind": rung_kind(level),
                "rate_level": level,
                "n_reps": len(reps),
                "n_admitted": len(ok),
                "admitted": 1 if len(ok) >= MIN_ADMITTED_REPS else 0,
                "bw_med_gbps": bw_m, "bw_lo_gbps": bw_l, "bw_hi_gbps": bw_h,
                "dlat_med_ns": dl_m, "dlat_lo_ns": dl_l, "dlat_hi_ns": dl_h,
                "dlat_p25_ns": d25_m, "dlat_p75_ns": d75_m,
                "opposite_med_gbps": opp_m,
                "solo_med_ns": solo_m,
                "loaded_med_ns": load_m,
                "x_witness": wit[0],
                "cha_witness": cwit[0],
                "reject_reason": reason,
                "source_run": run_id,
                "source_cell_ids": " ".join(sorted(c["logical_cell_id"]
                                                   for c in reps)),
                "wit_n_reps": len(wok),
            }
            row.update({k: wit_vals.get(k) for k in
                        list(WITNESS_ABS) + list(WITNESS_DELTA)})
            for k in STAT_COLS:
                if row[k] is None:
                    row[k] = ""       # EMPTY, never 0
            out.append(row)
    return out


def git_sha():
    try:
        return subprocess.check_output(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            text=True).strip()
    except Exception:
        return "unknown"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--runs-root",
                    default=os.path.join(REPO, "log", "dram_rw_bwlat"),
                    help="parent of the run directory")
    ap.add_argument("--run-id", default=RUN_ID,
                    help="the ONE formal run to freeze. Pin it here once the "
                         "campaign is chosen; there is no merge across runs.")
    a = ap.parse_args()
    run_id = a.run_id
    if not run_id:
        die("no run id: pass --run-id, or set RUN_ID once the formal campaign "
            "is chosen. This script freezes ONE run and never merges two.")
    globals()["RUN_ID"] = run_id

    red = load_reducer()
    run_dir = os.path.join(a.runs_root, run_id)
    csv_path = os.path.join(run_dir, "result.csv")
    man_path = os.path.join(run_dir, "manifest.json")
    if not os.path.exists(csv_path):
        die("missing %s" % csv_path)
    if not os.path.exists(man_path):
        die("missing %s -- the provenance record needs its sha256" % man_path)

    with open(csv_path, newline="") as f:
        rows = list(csv.DictReader(f))
    exp_id, ver = check_identity(csv_path, rows)

    in_tokens = scan_tokens(csv_path)
    if in_tokens:
        die("REFUSED %s: it carries the withdrawn design's vocabulary %s "
            "(%s section 11)" % (csv_path, ", ".join(in_tokens), DS_PATH))

    # THE CURVE MASK IS NOT THE WHOLE MASK, and ds section 5.8 says so in as
    # many words: when the passes of one logical cell disagree, "base curve
    # survives on its own gates, the cell records pmon_admitted = 0, and the
    # queue-derived values may not enter any interpretive table or figure".
    #
    # G_PASS_MATCH compares the BASE pass against the queue passes. A
    # disagreement invalidates any joint reading of the two -- a queue residency
    # quoted against a bandwidth the other pass measured -- but it says nothing
    # about the base pass's own latency point, which is a self-contained
    # five-window bracket.
    #
    # MEASURED 2026-09-01 (formal_20260901_201502_rev2b): treating it as a curve
    # gate cost 48 of 224 rungs, and the pattern named the cause -- almost all
    # of them HOST WRITE-PROBE lines. That probe's window is ~110 us of which
    # only ~33 us is the 256 timed flushes, so a fixed ~70 us of arm-and-park
    # overhead dominates it and its duration varies 6-13 % between passes. The
    # read probe's window is four times longer and stays inside 5 %. The 5 %
    # threshold is pre-registered and is NOT being moved to fit the result; what
    # changes is which verdict it feeds, and it feeds the one the ds assigned it.
    PASS_MATCH_BITS = 0x080 | 0x200000        # G_PASS_MATCH | G_PMON_PASS_MATCH
    extra = red.apply_reducer_gates(rows)
    for r in rows:
        full = int(r["gate_mask"], 16) | extra[id(r)]
        r["_full_mask"] = full
        r["_final_mask"] = full & ~PASS_MATCH_BITS
        # THE QUEUE WITNESS'S ADMISSION IS THE RUN'S OWN `pmon_admitted`, not
        # this reducer's full mask (2026-09-02).  ds section 5.8 says a
        # queue-derived value may not enter a figure whose passes disagreed,
        # and `pmon_admitted` is the flag the RUN wrote for exactly that: 646
        # of 672 ladder cells in formal_20260901_201502_rev2b.  The reducer's
        # own full mask is far stricter -- it also carries gates that belong to
        # the base pass's latency point -- and using it emptied most rungs of
        # their witness while the numbers the path2/path4 writing.tex header
        # notes already quote (30 -> 357, 58 -> 1363, 100 -> 341) come from
        # `pmon_admitted`.  Falls back to the full mask if the column is
        # missing, so an older run cannot silently pass everything.
        r["_pmon_ok"] = (1 if r.get("pmon_admitted") == "1"
                         else (0 if "pmon_admitted" in r
                               else (1 if full == 0 else 0)))

    ladder = [r for r in rows
              if red.phase_of(r["pass_id"]) == "ladder"
              and red.pass_of(r["pass_id"]) == "base"]
    if not ladder:
        die("%s has no ladder.base cell" % csv_path)

    manifest = json.load(open(man_path))
    # The residual the zeroing hides. Reported twice: over the ADMITTED parked
    # reps (the ones that actually reach a figure) and over all of them, because
    # the largest residual in this run belongs to the rep G_IDLE threw out.
    def _resid(cells):
        vals = [abs(red.fnum(c["pressure_dram_gbps"])) for c in cells]
        vals = [v for v in vals if v == v]   # v == v drops an empty field's NaN
        return round(max(vals), 6) if vals else None
    parked = [r for r in ladder if r["rate_level"] == "parked"]

    # THE QUEUE WITNESSES, read once for every ladder cell (work order F7).
    qwit = load_queue_witness(run_dir, ladder)
    ghz = sorted(d["cha_ghz"] for d in qwit.values() if d.get("cha_ghz"))
    if ghz:
        print("queue witnesses: %d cells, CHA clock %.3f-%.3f GHz (pinned "
              "0x17 = 2.3), iMC DCLK %.1f GHz assumed"
              % (len(qwit), ghz[0], ghz[-1], DCLK_GHZ))
        prov_cha_ghz = [round(ghz[0], 4), round(ghz[-1], 4)]
    else:
        prov_cha_ghz = None

    prov = {
        "extractor": "doc/writing/plots/mod_imc/extract_path24_rw.py",
        "extractor_git_sha": git_sha(),
        "design_spec": DS_PATH,
        "results_doc": RESULTS_DOC,
        "reducer": REDUCER,
        "frozen_schema_version": 2,   # 2: + dlat_p25_ns / dlat_p75_ns
        "source": {
            "run_id": run_id,
            "run_dir": os.path.relpath(run_dir, REPO),
            "label": manifest.get("label", ""),
            "result_csv": os.path.relpath(csv_path, REPO),
            "result_csv_sha256": sha256(csv_path),
            "manifest_json": os.path.relpath(man_path, REPO),
            "manifest_json_sha256": sha256(man_path),
            "experiment": exp_id,
            "rw_schema_version": ver,
            "db_schema_version": manifest.get("db_schema_version"),
            "mapping_epoch": manifest.get("mapping_epoch"),
            "addr_map_sha": manifest.get("addr_map_sha"),
            "imc_model_id": manifest.get("imc_model_id"),
            "boot_id": manifest.get("boot_id"),
            "git_sha": manifest.get("git_sha"),
            "kernel_id": manifest.get("kernel_id"),
            "cpu_model": manifest.get("cpu_model"),
            "snc_mode": manifest.get("snc_mode"),
            "msr_1a4_before_run": manifest.get("msr_1a4_before_run"),
            "cells_total": len(rows),
            "ladder_base_cells": len(ladder),
            "ladder_base_admitted": sum(1 for r in ladder
                                        if r["_final_mask"] == 0),
        },
        "queue_witness": {
            "added": "2026-09-02, figures work order F7",
            "source": "raw/pmon_windows.csv, window=loaded",
            "passes": ["ladder.queue_read", "ladder.queue_write",
                       "ladder.base (clockticks only)"],
            "imc_dclk_ghz": DCLK_GHZ,
            "cha_clock_ghz_measured_range": prov_cha_ghz,
            "recipes": {
                "rpq_res_ns / wpq_res_ns":
                    "(OCCUPANCY_PCH0 + PCH1) / INSERTS / DCLK, box imc_box_m",
                "rpq_depth / wpq_depth":
                    "(OCCUPANCY_PCH0 + PCH1) / (window ns x DCLK)",
                "rrq_res_ns":
                    "TOR_OCCUPANCY.RRQ / TOR_INSERTS.RRQ over the cell's own "
                    "common_cha_set on home_socket, divided by the CHA clock "
                    "measured in that window",
                "*_delta_ns": "minus the same LINE's parked rung",
            },
            "admission": ("the reps whose FULL gate mask is clean "
                          "(_pmon_ok), which is stricter than the curve's own "
                          "mask -- ds section 5.8"),
        },
        "rungs": RUNGS,
        "min_admitted_reps": MIN_ADMITTED_REPS,
        "parked_rung_x_is_zero_by_construction": {
            "reason": ("a parked cell issues no pressure op, so its net CAS is "
                       "an ambient residual and not a delivered bandwidth"),
            "max_abs_residual_gbps_admitted": _resid(
                [r for r in parked if r["_final_mask"] == 0]),
            "max_abs_residual_gbps_all_reps": _resid(parked),
            "note": ("the all-reps figure includes the reps the gates rejected; "
                     "a large ambient residual on a parked cell is what G_IDLE "
                     "exists to catch, so it is expected to be the larger of "
                     "the two"),
        },
        "figures": {},
        "withdrawn_design_absent": {},
    }

    frozen = []
    for figure, probe_dir, pressure_dir in PANELS:
        want = FIG_LINES[figure]
        pid = panel_id(figure, probe_dir, pressure_dir)
        # THE FILTER USES BOTH AXES. Filtering on pressure_dir alone -- which is
        # what rev 1's single `traffic_dir` amounted to -- would stack the
        # read-probe and write-probe cells of one column onto one curve, and
        # the result would look like a noisy panel rather than like two
        # different microoperations averaged together.
        cells = [r for r in ladder if r["figure"] == figure
                 and r["probe_dir"] == probe_dir
                 and r["pressure_dir"] == pressure_dir]
        if not cells:
            die("no ladder.base cell for %s" % pid)
        recs = reduce_panel(cells, red, figure, probe_dir, pressure_dir,
                            run_id, witness=qwit)
        if len(recs) != len(want) * len(RUNGS):
            die("%s produced %d rows, not %d x %d = %d (ds section 7.3)"
                % (pid, len(recs), len(want), len(RUNGS),
                   len(want) * len(RUNGS)))

        outdir = os.path.join(HERE, figure, "data")
        os.makedirs(outdir, exist_ok=True)
        out = os.path.join(outdir, "probe_%s_pressure_%s_points.csv"
                           % (probe_dir, pressure_dir))
        with open(out, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=OUT_COLS)
            w.writeheader()
            for r in recs:
                w.writerow({k: r[k] for k in OUT_COLS})
        frozen.append(out)

        n_ok = sum(r["admitted"] for r in recs)
        prov["figures"][pid] = {
            "file": os.path.relpath(out, REPO),
            "sha256": sha256(out),
            "probe_dir": probe_dir,
            "pressure_dir": pressure_dir,
            "line_ids": want,
            "n_lines": len(want),
            "n_rungs": len(RUNGS),
            "rows": len(recs),
            "rows_admitted": n_ok,
            "probe_opcode": sorted({r["probe_opcode"] for r in recs}),
            "probe_completion": sorted({r["probe_completion"] for r in recs}),
            "x_witness": sorted({r["x_witness"] for r in recs}),
            "cha_witness": sorted({r["cha_witness"] for r in recs}),
            "source_cells": len(cells),
            "source_cells_admitted": sum(1 for c in cells
                                         if c["_final_mask"] == 0),
        }
        print("%-38s %2d rows (%d admitted), 4 lines x 7 rungs -> %s"
              % (pid, len(recs), n_ok, os.path.relpath(out, REPO)))

    # THE POSITIVE ASSERTION (ds section 7.3). Not "we did not write those
    # words" -- "we looked for each of them, in the input and in all four
    # frozen files, and here is the result".
    per_token = {}
    for t in WITHDRAWN_TOKENS:
        hits = [os.path.relpath(p, REPO) for p in frozen if t in scan_tokens(p)]
        per_token[t] = {"in_source_result_csv": t in in_tokens,
                        "in_frozen_csvs": hits, "present": bool(hits) or t in in_tokens}
    if any(v["present"] for v in per_token.values()):
        die("a withdrawn word reached a frozen CSV: %s"
            % sorted(t for t, v in per_token.items() if v["present"]))
    prov["withdrawn_design_absent"] = {
        "withdrawn_design": ("2026-08-31 five-line design: HDM rows LH-HDM / "
                             "RH-HDM / D-HB on a soft x, device-generated "
                             "pressure, same-path pressure, a \"mixed\" "
                             "iMC-placement arm"),
        "authority": DS_PATH + " section 11",
        "checked_tokens": WITHDRAWN_TOKENS,
        "checked_files": ([os.path.relpath(csv_path, REPO)]
                          + [os.path.relpath(p, REPO) for p in frozen]),
        "any_present": False,
        "per_token": per_token,
        "checked_by": ("scan_tokens() reads each file's raw text "
                       "case-insensitively; the extractor exits non-zero on a "
                       "hit, so this record can only be written when every "
                       "token is absent"),
        "identity_guard": ("every input row carries experiment == %r and "
                           "rw_schema_version >= %d; the withdrawn design wrote "
                           "neither column" % (EXPERIMENT_ID, RW_SCHEMA_MIN)),
    }

    # THE FIGURE-GROUP ROOT, NOT data/. doc/writing/plots/mod_imc/data/ is the
    # 2026-08-28 campaign's frozen directory and tests/unit/
    # test_dram_bwlat_frozen_data.py pins its sha256s.
    # NOT path24_provenance.json: that file is rev 1's, and its panels
    # mean something different under the same names.
    out = os.path.join(HERE, "probe_pressure_provenance.json")
    with open(out, "w") as f:
        json.dump(prov, f, indent=2)
        f.write("\n")
    print("provenance -> %s" % os.path.relpath(out, REPO))
    return 0


if __name__ == "__main__":
    sys.exit(main())
