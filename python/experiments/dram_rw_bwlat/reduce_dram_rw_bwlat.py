#!/usr/bin/env python3
"""Reduce a `dram_rw_bwlat` run into the admitted line set and the four figures.

Design spec:    doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md (authority)
Execution plan: doc/specs/2026-08-31-dram-bwlat-path2-path4-plan.zh.md Task 5
Twin document:  doc/specs/2026-08-28-dram-bwlat-ds.zh.md -- everything about the
                four probe paths, the two IMC relations, the common CHA set,
                the rate ladder and the eleven original gate bits is that
                experiment's, reused verbatim.
Results owner:  doc/opened_issues/dram_rw_bwlat/README.md

THIS IS THE PREDECESSOR'S REDUCER PLUS ONE AXIS. `python/experiments/dram_bwlat/
reduce_dram_bwlat.py` is the model: same helpers, same two join gates, same
three output files. What this file adds is `probe_dir` / `pressure_dir` (read | write) and
`figure` (path2 | path4), which turn one 2x2 panel into EIGHT panels of exactly
four lines each:

    path2_read  path2_write   IntraC-same IntraC-diff InterD-same  InterD-diff
    path4_read  path4_write   InterC-same InterC-diff InterCD-same InterCD-diff

WHAT THIS FILE OWNS, and what it deliberately does not.

The C probe judges every gate a single cell can judge, including this
experiment's two new ones (G_TOPOLOGY, G_MEDIA_DIR). Two gates need more than
one cell and therefore live here:

  G_CHA_MATCH   compares the `same IMC` arm's MEASURED home-CHA vector against
                the `different IMC` arm's, within ONE (figure, pressure_dir,
                probe_path, rate_level, rep, pass). Both arms are drawn from
                one common set with one uniform template, so the two vectors
                must agree -- if they do not, the arms differ in something
                besides the controller and the panel's two curves are not
                comparable. The C side always writes this bit CLEAR.
  G_PASS_MATCH  compares the counter passes of ONE logical cell on completed
                pressure ops, window duration and core frequency. With a
                single pass it has nothing to compare and is left clear.

INPUT REFUSAL (ds section 11). Between 2026-08-31 and 09-01 a DIFFERENT,
withdrawn design ran forty times under this experiment's name: five lines per
figure, HDM rows on a soft x, device-generated pressure. Its rows carry neither
`experiment` nor `rw_schema_version`, so load() refuses them on the ABSENCE of
the two identity columns rather than on a version comparison they could win.
Their data stays on disk; none of it may enter a new figure or a new caption.

THE X AXIS IS VERIFIED DRAM BANDWIDTH IN THE CELL'S OWN DIRECTION: the net
CAS_COUNT.RD (read cells) or CAS_COUNT.WR (write cells) on the arm's own target
controller, times 64 B, over the window; `x_witness` names which one. The y axis
is loaded minus interpolated solo, per path, and the two ESTIMATORS ARE
DIFFERENT FRAMES -- a host chase timed by the TSC and a device read timed by the
FPGA's 400 MHz clock. Panels may be compared on where the knee falls; they may
never be compared on absolute y (ds section 10 blind spot 3). The write panel's
y is still COLD-READ latency (blind spot 1).
"""

import argparse
import csv
import json
import math
import os
import statistics
import sys

EXPERIMENT_ID = "dram_rw_bwlat.p24.v4"
RW_SCHEMA_MIN = 5
DS_PATH = "doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md"

PATHS = ["IntraC", "InterC", "InterD", "InterCD"]
RELS = ["same_imc", "different_imc"]
REL_LABEL = {"same_imc": "same IMC", "different_imc": "different IMC"}
REL_CLI = {"same_imc": "same", "different_imc": "diff"}

FIGURES = ["path2", "path4"]
DIRS = ["read", "write"]
# The figure IS the home socket under another name (ds section 3.1): path2 is
# the two paths homed on S1, path4 the two homed on S0.
FIG_PATHS = {"path2": ["IntraC", "InterD"], "path4": ["InterC", "InterCD"]}
# The eight line names a legend is allowed to carry, in legend order. Four per
# figure, host path first -- mirrors rw_line_id() in rw_plan.c.
FIG_LINES = {f: [f"{p}-{REL_CLI[r]}" for p in ps for r in RELS]
             for f, ps in FIG_PATHS.items()}

# Mirrors db_plan.h (0x001..0x400) plus rw_plan.h (0x800..0x200000).
# tests/unit/test_dram_rw_bwlat_csv_schema.py compares this table against the
# two headers bit for bit, so a gate added on one side and not the other is a
# test failure rather than a silently unnamed bit in a reject_reason.
# A SET bit means the gate FAILED.
GATES = [
    (0x001, "G_PATH"),
    (0x002, "G_IMC_TARGET"),
    (0x004, "G_CHA_COVER"),
    (0x008, "G_CHA_UNIFORM"),
    (0x010, "G_CHA_MATCH"),
    (0x020, "G_DISJOINT"),
    (0x040, "G_RATE"),
    (0x080, "G_PASS_MATCH"),
    (0x100, "G_SOLO_DRIFT"),
    (0x200, "G_DEVICE"),
    (0x400, "G_IDLE"),
    (0x800, "G_TOPOLOGY"),
    (0x1000, "G_MEDIA_DIR"),
    # ds rev 2 section 5.3. Seven bits for the probe itself: rev 2 is the first
    # version whose probe can be a WRITE, and a write probe that fails can
    # retire, report SUCCESS and still never reach memory.
    (0x2000, "G_PROBE_DIR"),
    (0x4000, "G_PROBE_OPCODE"),
    (0x8000, "G_PROBE_MEDIA"),
    (0x10000, "G_PROBE_STATE"),
    (0x20000, "G_PROBE_DATA"),
    (0x40000, "G_PROBE_COMPLETE"),
    (0x80000, "G_PMON_AVAIL"),
    # The reducer's own two: each compares a cell against OTHER cells, so the
    # C side always writes them clear.
    (0x100000, "G_QUEUE_CLASS"),
    (0x200000, "G_PMON_PASS_MATCH"),
]
G_CHA_MATCH = 0x010
G_PASS_MATCH = 0x080

# Reducer thresholds. Mirrors db_thresh_default() for the two bits judged here.
THR_CHA_MATCH_L1 = 0.05
THR_PASS_OPS_REL = 0.05
THR_PASS_TIME_REL = 0.05
THR_PASS_FREQ_REL = 0.02


def gate_names(mask):
    return "|".join(n for b, n in GATES if mask & b) or ""


def fnum(s):
    """A CSV field to a float. An EMPTY field is a counter that never opened,
    and it comes back as NaN -- never as 0, which a reader could not tell from
    a measured zero."""
    if s is None or s == "":
        return float("nan")
    try:
        return float(s)
    except ValueError:
        return float("nan")


def fvec(s):
    return [fnum(x) for x in s.split("|")] if s else []


def l1(a, b):
    if not a or not b or len(a) != len(b):
        return float("inf")
    return sum(abs(x - y) for x, y in zip(a, b))


def phase_of(pass_id):
    return pass_id.split(".", 1)[0] if pass_id else ""


def pass_of(pass_id):
    return pass_id.split(".", 1)[1] if pass_id and "." in pass_id else ""


def first_nonempty(vals):
    for v in vals:
        if v:
            return v
    return ""


def load(path):
    """Read <run>/result.csv -- the RUN ROOT, never raw_data/ (ds section 7).

    Refuses anything that is not this design's schema. The two identity columns
    are checked for PRESENCE first: the withdrawn 2026-08-31 design wrote
    neither, and absence is the refusal it cannot argue with."""
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        raise SystemExit(f"{path}: no rows")

    def refuse(why):
        raise SystemExit(
            f"{path}: {why}\n"
            f"  this reducer reads ONLY `experiment` == {EXPERIMENT_ID!r} with "
            f"`rw_schema_version` >= {RW_SCHEMA_MIN}.\n"
            "  A file that carries NEITHER column is from the WITHDRAWN "
            "2026-08-31 design (five lines per figure, HDM rows on a soft x, "
            "device-generated pressure). Its runs stay on disk as a "
            "wrong-design predecessor and none of their numbers may enter a "
            "new figure or caption.\n"
            f"  See {DS_PATH} section 11."
        )

    head = rows[0]
    exp = head.get("experiment")
    ver = head.get("rw_schema_version")
    if exp is None and ver is None:
        refuse("no `experiment` column and no `rw_schema_version` column")
    if exp is None:
        refuse("no `experiment` column")
    if ver is None:
        refuse("no `rw_schema_version` column")
    if exp != EXPERIMENT_ID:
        refuse(f"experiment is {exp!r}, not {EXPERIMENT_ID!r}")
    try:
        v = int(str(ver).strip() or "0")
    except ValueError:
        refuse(f"rw_schema_version is {ver!r}, which is not an integer")
    if v < RW_SCHEMA_MIN:
        refuse(f"rw_schema_version {v} < {RW_SCHEMA_MIN}")
    return rows


def apply_reducer_gates(rows):
    """Set G_CHA_MATCH and G_PASS_MATCH, and return the per-row extra mask."""
    extra = {id(r): 0 for r in rows}

    # G_CHA_MATCH: the two arms of one
    # (figure, probe_dir, pressure_dir, path, rate, rep, pass) must carry the
    # same CHA vector. All three identity axes are in the key on purpose -- a read
    # cell and a write cell of the same path/rel/rung/rep are two different
    # measurements and must NEVER be joined as same-vs-diff arms of each other.
    #
    # WHICH vector is `cha_witness`'s answer, not this function's (ds section
    # 5.4). On the read arm it is the measured per-CHA DIR_LOOKUP census, which
    # a cold read pays at ~1.00 lookups per pressure op. On the write arm a
    # full-line NT store pays ~0.001-0.066, so the measured census is a census
    # of the AMBIENT -- and two independent ambient censuses are nowhere near
    # each other. Joining on it cost 146 of the 168 non-parked write cells of
    # the 2026-09-01 formal run, every one of them on a cell whose
    # selected-direction CAS share on the target controller was above 0.91.
    # The write arm joins on `pressure_cha_planned`, the pool's exact per-CHA
    # line count of the slice it handed out.
    # BOTH DIRECTION AXES ARE IN THE KEY. `pressure_dir` was there in rev 1;
    # `probe_dir` has to join it, or the read-probe and write-probe rows of one
    # panel collapse into a single logical cell and G_CHA_MATCH would compare
    # the `same` arm of one panel against the `diff` arm of another. They are
    # two different measurements that happen to share a figure, a path, a rung
    # and a rep.
    by_arm = {}
    for r in rows:
        key = (r["figure"], r["probe_dir"], r["pressure_dir"], r["probe_path"],
               r["rate_level"], r["rep"], r["pass_id"])
        by_arm.setdefault(key, {})[r["imc_rel"]] = r
    for key, arms in by_arm.items():
        a, b = arms.get("same_imc"), arms.get("different_imc")
        if not a or not b:
            continue
        # A parked cell issues no pressure op, so both vectors are all-zero and
        # there is nothing to compare -- "never asked" is not "failed".
        if a["rate_level"] == "parked":
            continue
        # Both arms must name the SAME witness -- they always do inside one
        # pressure_dir, and a pair that did not would be comparing two
        # different quantities, which is a failure and not a skip.
        wa, wb = a.get("cha_witness", ""), b.get("cha_witness", "")
        if wa != wb:
            extra[id(a)] |= G_CHA_MATCH
            extra[id(b)] |= G_CHA_MATCH
            continue
        col = "pressure_cha_planned" if wa == "planned" else "pressure_cha_vector"
        d = l1(fvec(a[col]), fvec(b[col]))
        if not (d <= THR_CHA_MATCH_L1):
            extra[id(a)] |= G_CHA_MATCH
            extra[id(b)] |= G_CHA_MATCH

    # G_PASS_MATCH: the passes of one logical cell must agree on what they ran.
    # `logical_cell_id` already carries figure and direction
    # ("path4.write.InterCD.diff.0.70.r2"), so the two new axes are in this key
    # too.
    by_cell = {}
    for r in rows:
        by_cell.setdefault((r["logical_cell_id"], phase_of(r["pass_id"])), []).append(r)
    for _, group in by_cell.items():
        if len(group) < 2:
            continue
        ref = group[0]
        for r in group[1:]:
            for col, thr in (
                ("pressure_completed_ops", THR_PASS_OPS_REL),
                ("phase_time_ns", THR_PASS_TIME_REL),
                ("probe_core_khz", THR_PASS_FREQ_REL),
            ):
                x, y = fnum(ref[col]), fnum(r[col])
                base = max(abs(x), abs(y))
                if base <= 0:
                    continue
                if math.isnan(x) or math.isnan(y) or abs(x - y) / base > thr:
                    extra[id(ref)] |= G_PASS_MATCH
                    extra[id(r)] |= G_PASS_MATCH
    return extra


def quantile(vals, q):
    """Nearest-rank quantile of a sorted copy. With n = 3 reps p25 and p75 are
    the min and the max, which is the honest reading of three points."""
    if not vals:
        return float("nan")
    s = sorted(vals)
    if len(s) == 1:
        return s[0]
    i = min(len(s) - 1, max(0, int(round(q * (len(s) - 1)))))
    return s[i]


def _med(vals):
    keep = [v for v in vals if not math.isnan(v)]
    return statistics.median(keep) if keep else float("nan")


def summarise(rows, extra):
    """One record per (figure, dir, path, rel, rate_level) over the ADMITTED
    ladder rows."""
    out = {}
    for r in rows:
        if phase_of(r["pass_id"]) != "ladder":
            continue
        if pass_of(r["pass_id"]) != "base":
            continue  # only the base pass carries the CAS witness
        mask = int(r["gate_mask"], 16) | extra[id(r)]
        if mask:
            continue
        key = (r["figure"], r["probe_dir"], r["pressure_dir"],
               r["probe_path"], r["imc_rel"], r["rate_level"])
        out.setdefault(key, {"x": [], "y": [], "solo": [], "loaded": [],
                             "reps": [], "resid": [], "opp": [],
                             "line_id": [], "witness": [], "panel": []})
        # A PARKED cell issues no pressure op, so its x is 0 BY CONSTRUCTION.
        # The net CAS it measures is an ambient residual, not a bandwidth the
        # pressure delivered -- one parked cell of the predecessor measured
        # 3.2 GB/s of it and took its place on the curve beside the 0.10 rung.
        # The residual is kept in `parked_residual_gbps` rather than dropped.
        parked = r["rate_level"] == "parked"
        out[key]["x"].append(0.0 if parked else fnum(r["pressure_dram_gbps"]))
        out[key]["resid"].append(fnum(r["pressure_dram_gbps"]) if parked else 0.0)
        out[key]["y"].append(fnum(r["delta_latency_ns"]))
        out[key]["solo"].append(fnum(r["solo_interp_ns"]))
        out[key]["loaded"].append(fnum(r["loaded_latency_ns"]))
        out[key]["opp"].append(fnum(r.get("opposite_gbps", "")))
        out[key]["reps"].append(r["rep"])
        # line_id and x_witness are the C side's words, taken as written --
        # a reducer that re-derived them could disagree with the figure.
        out[key]["line_id"].append(r.get("line_id", ""))
        out[key]["witness"].append(r.get("x_witness", ""))
        out[key]["panel"].append(r.get("panel", ""))
    recs = []
    for (fig, pd, sd, p, rel, lvl), v in out.items():
        xs = [x for x in v["x"] if not math.isnan(x)]
        ys = [y for y in v["y"] if not math.isnan(y)]
        if not xs or not ys:
            continue
        recs.append(
            {
                "figure": fig,
                "panel": first_nonempty(v["panel"]) or
                         f"{fig}_probe_{pd}_pressure_{sd}",
                "probe_dir": pd,
                "pressure_dir": sd,
                "probe_path": p,
                "imc_rel": rel,
                "imc_rel_label": REL_LABEL.get(rel, rel),
                "line_id": first_nonempty(v["line_id"]),
                "rate_level": lvl,
                "n_rep": len(ys),
                "reps": "|".join(sorted(v["reps"])),
                "x_gbps_med": statistics.median(xs),
                "parked_residual_gbps": _med(v["resid"]) if any(
                    not math.isnan(z) for z in v["resid"]) else 0.0,
                "x_gbps_min": min(xs),
                "x_gbps_max": max(xs),
                "opposite_gbps_med": _med(v["opp"]),
                "delta_ns_med": statistics.median(ys),
                "delta_ns_p25": quantile(ys, 0.25),
                "delta_ns_p75": quantile(ys, 0.75),
                "solo_ns_med": _med(v["solo"]),
                "loaded_ns_med": _med(v["loaded"]),
                "x_witness": first_nonempty(v["witness"]),
            }
        )
    # Sorted in REVIEW-SHEET order: figure, then probe_dir (the row), then
    # pressure_dir (the column), then the four lines. summary.txt then reads
    # top-left to bottom-right exactly as the 4x2 sheet does.
    recs.sort(key=lambda rec: (rec["figure"], rec["probe_dir"],
                               rec["pressure_dir"],
                               PATHS.index(rec["probe_path"])
                               if rec["probe_path"] in PATHS else 9,
                               rec["imc_rel"], rec["x_gbps_med"]))
    return recs


def missing_lines(recs):
    """Which of the four line_ids a PANEL does not carry.

    A WARNING, never a gate: a run may legitimately cover one figure or one
    probe direction. But a panel that ends with three lines is not promotable
    (ds section 3.1 -- the legend allows exactly eight names, four per panel),
    and that has to be visible in summary.txt rather than discovered at plot
    time. rev 2 keys this on the PANEL, so a complete read-probe row cannot
    mask an incomplete write-probe one."""
    seen = {}
    for rec in recs:
        seen.setdefault((rec["figure"], rec["probe_dir"],
                         rec["pressure_dir"]), set()).add(rec["line_id"])
    warn = []
    for key in sorted(seen):
        fig, pd, sd = key
        name = f"{fig}_probe_{pd}_pressure_{sd}"
        want = FIG_LINES.get(fig)
        if want is None:
            warn.append(f"{name}: unknown figure {fig!r}; expected one of "
                        + ", ".join(sorted(FIG_LINES)))
            continue
        miss = [ln for ln in want if ln not in seen[key]]
        alien = sorted(ln for ln in seen[key] if ln not in want)
        if miss:
            warn.append(f"{name}: {len(want) - len(miss)}/4 lines -- "
                        "MISSING " + ", ".join(miss))
        if alien:
            warn.append(f"{name}: line_id not in this figure: "
                        + ", ".join(alien))
    return warn


def write_tables(outdir, rows, extra, recs):
    os.makedirs(outdir, exist_ok=True)

    with open(os.path.join(outdir, "result.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(recs[0].keys()) if recs
                           else ["figure", "pressure_dir", "probe_path"])
        w.writeheader()
        for rec in recs:
            w.writerow(rec)

    # points.csv is the plot-ready projection of result.csv: one row per point
    # that enters a figure, named the way the figure names it (ds section 7).
    pt_cols = ["figure", "pressure_dir", "line_id", "probe_path", "imc_rel",
               "rate_level", "n_rep", "x_gbps", "opposite_gbps", "delta_ns",
               "delta_ns_p25", "delta_ns_p75", "x_witness"]
    # `panel` and `probe_dir` lead, because the extractor facets on them and a
    # points.csv that carried only pressure_dir would silently stack the
    # read-probe and write-probe rows of one column onto one curve.
    pt_cols = ["panel", "probe_dir"] + pt_cols
    with open(os.path.join(outdir, "points.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=pt_cols)
        w.writeheader()
        for rec in recs:
            w.writerow({
                "panel": rec["panel"], "probe_dir": rec["probe_dir"],
                "figure": rec["figure"], "pressure_dir": rec["pressure_dir"],
                "line_id": rec["line_id"], "probe_path": rec["probe_path"],
                "imc_rel": rec["imc_rel"], "rate_level": rec["rate_level"],
                "n_rep": rec["n_rep"], "x_gbps": rec["x_gbps_med"],
                "opposite_gbps": rec["opposite_gbps_med"],
                "delta_ns": rec["delta_ns_med"],
                "delta_ns_p25": rec["delta_ns_p25"],
                "delta_ns_p75": rec["delta_ns_p75"],
                "x_witness": rec["x_witness"],
            })

    with open(os.path.join(outdir, "gates.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["logical_cell_id", "figure", "pressure_dir", "line_id",
                    "pass_id", "phase", "probe_path", "imc_rel", "rate_level",
                    "rep", "gate_mask_c", "gate_mask_reducer",
                    "gate_mask_final", "failed", "admitted"])
        for r in rows:
            c = int(r["gate_mask"], 16)
            e = extra[id(r)]
            w.writerow([r["logical_cell_id"], r["figure"], r["pressure_dir"],
                        r.get("line_id", ""), r["pass_id"],
                        phase_of(r["pass_id"]), r["probe_path"], r["imc_rel"],
                        r["rate_level"], r["rep"],
                        f"0x{c:04x}", f"0x{e:04x}", f"0x{c | e:04x}",
                        gate_names(c | e), 1 if (c | e) == 0 else 0])
    return recs


def summary_text(rows, extra, recs):
    lines = []
    n_by_phase = {}
    fail_by_gate = {n: 0 for _, n in GATES}
    for r in rows:
        ph = phase_of(r["pass_id"])
        mask = int(r["gate_mask"], 16) | extra[id(r)]
        d = n_by_phase.setdefault(ph, [0, 0])
        d[0] += 1
        if mask == 0:
            d[1] += 1
        for b, n in GATES:
            if mask & b:
                fail_by_gate[n] += 1
    lines.append("cells by phase (total / gate-clean):")
    for ph in sorted(n_by_phase):
        t, ok = n_by_phase[ph]
        lines.append(f"  {ph:<8} {ok:4d} / {t:4d}")
    lines.append("")
    lines.append("gate failures (a cell may fail more than one):")
    for _, n in GATES:
        if fail_by_gate[n]:
            lines.append(f"  {n:<14} {fail_by_gate[n]}")
    if not any(fail_by_gate.values()):
        lines.append("  none")
    lines.append("")
    lines.append("admitted ladder points, per PANEL "
                 "(figure x probe_dir x pressure_dir):")
    seen_panel = None
    for rec in recs:
        panel = (rec["figure"], rec.get("probe_dir", "read"),
                 rec["pressure_dir"])
        if panel != seen_panel:
            seen_panel = panel
            lines.append("")
            lines.append(f"  {rec['figure']}"
                         f"_probe_{rec.get('probe_dir', 'read')}"
                         f"_pressure_{rec['pressure_dir']}"
                         f"   (x = {rec['x_witness'] or '?'})")
            lines.append(f"    {'line':<15}{'arm':<16}{'rate':<9}{'n':>3}"
                         f"{'x GB/s':>10}{'opp GB/s':>10}"
                         f"{'delta ns':>11}{'[p25,p75]':>20}")
        opp = rec["opposite_gbps_med"]
        opp_s = "       nan" if math.isnan(opp) else f"{opp:>10.2f}"
        lines.append(
            f"    {rec['line_id']:<15}{rec['imc_rel_label']:<16}"
            f"{rec['rate_level']:<9}{rec['n_rep']:>3}{rec['x_gbps_med']:>10.2f}"
            f"{opp_s}{rec['delta_ns_med']:>11.2f}"
            f"   [{rec['delta_ns_p25']:.2f}, {rec['delta_ns_p75']:.2f}]"
        )
    if not recs:
        lines.append("  none admitted")
    lines.append("")
    lines.append("four-line completeness "
                 "(ds 3.1 -- each of the eight panels needs all four):")
    warn = missing_lines(recs)
    if warn:
        for w in warn:
            lines.append(f"  WARNING {w}")
        lines.append("  A figure short of four lines is NOT promotable.")
    else:
        lines.append("  ok -- every panel present carries all four lines.")
    lines.append("")
    lines.append("READING THIS TABLE. x is VERIFIED DRAM CAS bandwidth in the")
    lines.append("cell's OWN direction -- the net CAS on the arm's target")
    lines.append("controller, `x_witness` naming which counter -- not the")
    lines.append("offered load. y is loaded minus interpolated solo, in that")
    lines.append("path's OWN estimator frame: the host paths are TSC-timed")
    lines.append("dependent chases and the device paths are FPGA-timed, at")
    lines.append("400 MHz, quantised to 2.5 ns. Compare panels on WHERE the")
    lines.append("knee falls, never on absolute y.")
    lines.append("")
    lines.append("TWO DIRECTIONS, TWO AXES. `pressure_dir` names what the")
    lines.append("PRESSURE does to the media and therefore what x means;")
    lines.append("`probe_dir` names what the ONE timed access does and")
    lines.append("therefore what y is. A read-probe row's y is added cold-read")
    lines.append("latency; a write-probe row's y is added writeback latency --")
    lines.append("a host CLFLUSH of a dirty line, or a device WOWrInvF plus its")
    lines.append("Write-Barrier. They are not the same microoperation, so their")
    lines.append("absolute heights are not comparable across rows.")
    return "\n".join(lines) + "\n"


def draw(outdir, recs, title):
    """The 2x2 overview: one panel per (figure, direction), four lines each.

    Colour is the probe path, line style the IMC relation -- the plan's Task 8
    rule. The paper figures are drawn by
    doc/writing/plots/mod_imc/path{2,4}/, not here; this is the run's own
    look-at-it plot and it must never become a test dependency."""
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as e:                                   # pragma: no cover
        print(f"[plot] skipped: {e}", file=sys.stderr)
        return None

    fig, axes = plt.subplots(2, 2, figsize=(10.0, 7.5))
    color = {"IntraC": "#1f4e9c", "InterD": "#c2571a",
             "InterC": "#1f4e9c", "InterCD": "#c2571a"}
    style = {"same_imc": "-", "different_imc": "--"}
    mark = {"same_imc": "o", "different_imc": "s"}

    panels = [(f, d) for f in FIGURES for d in DIRS]
    for ax, (figname, d) in zip(axes.flat, panels):
        pts = [r for r in recs if r["figure"] == figname
               and r["pressure_dir"] == d]
        for p in FIG_PATHS[figname]:
            for rel in RELS:
                sel = sorted([r for r in pts if r["probe_path"] == p
                              and r["imc_rel"] == rel],
                             key=lambda rec: rec["x_gbps_med"])
                if not sel:
                    continue
                x = [r["x_gbps_med"] for r in sel]
                y = [r["delta_ns_med"] for r in sel]
                lo = [max(0.0, r["delta_ns_med"] - r["delta_ns_p25"]) for r in sel]
                hi = [max(0.0, r["delta_ns_p75"] - r["delta_ns_med"]) for r in sel]
                ax.errorbar(x, y, yerr=[lo, hi], marker=mark[rel], ms=4.5,
                            lw=1.4, ls=style[rel], capsize=2.5, color=color[p],
                            label=f"{p}-{REL_CLI[rel]}")
        ax.set_title(f"{figname}_{d}", fontsize=11)
        ax.grid(True, which="both", lw=0.4, alpha=0.45)
        ax.axhline(0.0, lw=0.6, color="#444444")
        ax.set_xlabel(f"verified DRAM {d} bandwidth (GB/s)", fontsize=9)
        ax.set_ylabel("added cold-read latency (ns)", fontsize=9)
        ax.tick_params(labelsize=8)
        # Every axis anchors at 0; a negative arm still has to be visible.
        ys = ([r["delta_ns_p25"] for r in pts]
              + [r["delta_ns_p75"] for r in pts])
        lo_y = min([0.0] + ys) if ys else 0.0
        hi_y = max([0.0] + ys) if ys else 1.0
        pad = 0.06 * (hi_y - lo_y or 1.0)
        ax.set_xlim(left=0.0)
        ax.set_ylim(lo_y - pad, hi_y + pad)
        if not pts:
            # A panel with no admitted point stays BLANK with its reason, never
            # a zero: an unbuildable or fully-rejected arm is a topology or
            # validity answer, not a measurement of no effect.
            ax.text(0.5, 0.5, "no admitted cell", ha="center", va="center",
                    transform=ax.transAxes, fontsize=9, color="#888888")
        else:
            ax.legend(fontsize=7.5, frameon=False)

    fig.suptitle(title, fontsize=11)
    fig.tight_layout(rect=(0, 0, 1, 0.96))
    png = os.path.join(outdir, "dram_rw_bwlat_2x2.png")
    fig.savefig(png, dpi=160)
    fig.savefig(os.path.join(outdir, "dram_rw_bwlat_2x2.pdf"))
    plt.close(fig)
    return png


def selftest():
    fails = 0

    def check(cond, msg):
        nonlocal fails
        if not cond:
            fails += 1
            print(f"  FAIL {msg}")

    check(gate_names(0) == "", "a clean mask names nothing")
    check(gate_names(0x041) == "G_PATH|G_RATE", "a mask names every failed gate")
    check(gate_names(0x1000) == "G_MEDIA_DIR", "the 13th bit has a name")
    check(gate_names(0x800) == "G_TOPOLOGY", "the 12th bit has a name")
    check(math.isnan(fnum("")), "an EMPTY field is NaN, never 0")
    check(fnum("1.5") == 1.5, "a number parses")
    check(l1([0.5, 0.5], [0.5, 0.5]) == 0.0, "identical vectors")
    check(abs(l1([0.6, 0.4], [0.5, 0.5]) - 0.2) < 1e-12, "L1 is the sum of |diff|")
    check(l1([0.5], [0.5, 0.5]) == float("inf"), "different lengths never match")
    check(phase_of("ladder.base") == "ladder" and pass_of("ladder.base") == "base",
          "pass_id splits into phase and pass")
    check(FIG_LINES["path2"] == ["IntraC-same", "IntraC-diff",
                                 "InterD-same", "InterD-diff"],
          "path2 carries its four line ids in legend order")
    check(FIG_LINES["path4"] == ["InterC-same", "InterC-diff",
                                 "InterCD-same", "InterCD-diff"],
          "path4 carries its four line ids in legend order")

    def row(fig, d, path, rel, lvl, rep, vec, mask="0x0", pid="ladder.base",
            x="10", y="5", ops="1000", t="1e6", khz="3000", pd="read"):
        return {
            "experiment": EXPERIMENT_ID,
            "rw_schema_version": str(RW_SCHEMA_MIN),
            "figure": fig, "probe_dir": pd, "pressure_dir": d,
            "panel": f"{fig}_probe_{pd}_pressure_{d}",
            "line_id": f"{path}-{REL_CLI[rel]}",
            "schema_version": "3",
            "logical_cell_id": (f"{fig}.probe_{pd}.pressure_{d}."
                                f"{path}.{REL_CLI[rel]}.{lvl}.r{rep}"),
            "pass_id": pid, "probe_path": path, "imc_rel": rel,
            "rate_level": lvl, "rep": rep, "pressure_cha_vector": vec,
            "pressure_cha_planned": vec,
            "cha_witness": "measured" if d == "read" else "planned",
            "gate_mask": mask, "pressure_dram_gbps": x, "delta_latency_ns": y,
            "solo_interp_ns": "100", "loaded_latency_ns": "105",
            "pressure_completed_ops": ops, "phase_time_ns": t,
            "probe_core_khz": khz, "opposite_gbps": "1.0",
            "x_witness": "imc_cas_rd" if d == "read" else "imc_cas_wr",
        }

    even = "|".join(["0.2500"] * 4)
    skew = "|".join(["0.4000", "0.2000", "0.2000", "0.2000"])

    rows = [row("path2", "read", "IntraC", "same_imc", "0.50", "0", even),
            row("path2", "read", "IntraC", "different_imc", "0.50", "0", even)]
    ex = apply_reducer_gates(rows)
    check(all(v == 0 for v in ex.values()), "matching arms set no bit")

    rows = [row("path2", "read", "IntraC", "same_imc", "0.50", "0", even),
            row("path2", "read", "IntraC", "different_imc", "0.50", "0", skew)]
    ex = apply_reducer_gates(rows)
    check(all(v & G_CHA_MATCH for v in ex.values()),
          "arms with different CHA vectors BOTH get G_CHA_MATCH")

    rows = [row("path2", "read", "IntraC", "same_imc", "parked", "0",
                "|".join(["0.0000"] * 4)),
            row("path2", "read", "IntraC", "different_imc", "parked", "0",
                "|".join(["0.0000"] * 4))]
    ex = apply_reducer_gates(rows)
    check(all(v == 0 for v in ex.values()),
          "a parked cell issues no pressure op, so G_CHA_MATCH is not judged")

    rows = [row("path2", "read", "IntraC", "same_imc", "0.50", "0", even,
                pid="ladder.base"),
            row("path2", "read", "IntraC", "same_imc", "0.50", "0", even,
                pid="ladder.queue", ops="2000")]
    ex = apply_reducer_gates(rows)
    check(all(v & G_PASS_MATCH for v in ex.values()),
          "passes that disagree on completed ops BOTH get G_PASS_MATCH")

    rows = [row("path2", "read", "IntraC", "same_imc", "0.50", "0", even,
                pid="ladder.base"),
            row("path2", "read", "IntraC", "same_imc", "0.50", "0", even,
                pid="ladder.queue")]
    ex = apply_reducer_gates(rows)
    check(all(v == 0 for v in ex.values()), "agreeing passes set no bit")

    # THE NEW AXIS HAS TO SEPARATE. A read cell and a write cell of the same
    # figure/path/rung/rep are two measurements, not the two arms of one: the
    # read pair below is skewed and must fail, and the write pair beside it
    # must stay clean.
    rows = [row("path2", "read", "IntraC", "same_imc", "0.50", "0", even),
            row("path2", "read", "IntraC", "different_imc", "0.50", "0", skew),
            row("path2", "write", "IntraC", "same_imc", "0.50", "0", even),
            row("path2", "write", "IntraC", "different_imc", "0.50", "0", even)]
    ex = apply_reducer_gates(rows)
    check(all(ex[id(r)] & G_CHA_MATCH for r in rows if r["pressure_dir"] == "read"),
          "the skewed READ pair is joined and fails")
    check(all(ex[id(r)] == 0 for r in rows if r["pressure_dir"] == "write"),
          "a write cell is never an arm of a read cell")

    # The mirror image: a clean read arm must not be rescued or condemned by a
    # write arm of the same path, rel and rung.
    rows = [row("path2", "read", "IntraC", "same_imc", "0.50", "0", even),
            row("path2", "write", "IntraC", "different_imc", "0.50", "0", skew)]
    ex = apply_reducer_gates(rows)
    check(all(v == 0 for v in ex.values()),
          "cells of different directions are never each other's arms")

    # Only ladder+base rows reach the curve, and a failed cell never does.
    rows = [row("path2", "read", "IntraC", "same_imc", "0.50", str(k), even,
                y=str(10 + k)) for k in range(3)]
    rows.append(row("path2", "read", "IntraC", "same_imc", "0.50", "9", even,
                    y="99", mask="0x40"))
    rows.append(row("path2", "read", "IntraC", "same_imc", "0.50", "8", even,
                    y="88", pid="warmup.base"))
    rows.append(row("path2", "read", "IntraC", "same_imc", "0.50", "7", even,
                    y="77", pid="ladder.queue"))
    rows.append(row("path2", "read", "IntraC", "same_imc", "0.50", "6", even,
                    y="66", mask="0x1000"))
    ex = apply_reducer_gates(rows)
    recs = summarise(rows, ex)
    check(len(recs) == 1, f"one summary record, got {len(recs)}")
    check(recs[0]["n_rep"] == 3, f"three reps, got {recs[0]['n_rep']}")
    check(recs[0]["delta_ns_med"] == 11.0, "median of 10,11,12 is 11")
    check(recs[0]["delta_ns_p25"] == 10.0 and recs[0]["delta_ns_p75"] == 12.0,
          "with three reps p25/p75 are the min and the max")
    check(recs[0]["line_id"] == "IntraC-same", "line_id comes from the CSV")
    check(recs[0]["figure"] == "path2" and recs[0]["pressure_dir"] == "read",
          "the record carries both new axes")
    check(missing_lines(recs) == ["path2_probe_read_pressure_read: 1/4 lines "
                                  "-- MISSING IntraC-diff, InterD-same, "
                                  "InterD-diff"],
          f"a one-line panel names its three missing lines: {missing_lines(recs)}")

    # A parked cell's x is 0 by construction; the measured residual is kept.
    rows = [row("path4", "write", "InterCD", "same_imc", "parked", str(k),
                "|".join(["0.0000"] * 4), x="3.2", y="0.5") for k in range(3)]
    recs = summarise(rows, apply_reducer_gates(rows))
    check(len(recs) == 1 and recs[0]["x_gbps_med"] == 0.0,
          "a parked cell sits at x = 0")
    check(recs[0]["parked_residual_gbps"] == 3.2,
          "the parked residual is published, not dropped")

    check(math.isnan(quantile([], 0.5)), "an empty quantile is NaN")
    print("selftest: ok" if not fails else f"selftest: {fails} FAILURE(S)")
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run", help="a log/dram_rw_bwlat/<run_id>/ directory")
    ap.add_argument("--out", help="analysis output dir (default <run>/analysis)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.run:
        ap.error("--run is required")

    # The RUN ROOT, never raw_data/ -- that path is in .gitignore and it is
    # what lost the withdrawn campaign's results (ds section 7).
    rows = load(os.path.join(a.run, "result.csv"))
    extra = apply_reducer_gates(rows)
    recs = summarise(rows, extra)
    outdir = a.out or os.path.join(a.run, "analysis")
    write_tables(outdir, rows, extra, recs)

    label = ""
    mpath = os.path.join(a.run, "manifest.json")
    if os.path.exists(mpath):
        try:
            label = json.load(open(mpath)).get("label", "")
        except Exception:
            pass
    txt = summary_text(rows, extra, recs)
    with open(os.path.join(outdir, "summary.txt"), "w") as f:
        f.write(f"run: {a.run}\nlabel: {label}\n\n")
        f.write(txt)
    png = draw(outdir, recs,
               f"dram_rw_bwlat — {os.path.basename(a.run.rstrip('/'))}")
    print(txt)
    print(f"wrote {outdir}/result.csv, points.csv, gates.csv, summary.txt"
          + (f", {os.path.basename(png)}" if png else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
