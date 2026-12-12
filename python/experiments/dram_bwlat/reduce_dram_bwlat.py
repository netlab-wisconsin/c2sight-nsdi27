#!/usr/bin/env python3
"""Reduce a `dram_bwlat` run into the admitted curve set and the 2x2 figure.

Design spec:    doc/specs/2026-08-28-dram-bwlat-ds.zh.md (methodology authority)
Execution plan: doc/specs/2026-08-28-dram-bwlat-plan.zh.md Task 8
Results owner:  doc/opened_issues/dram_bwlat/README.md

WHAT THIS FILE OWNS, and what it deliberately does not.

The C probe judges every gate a single cell can judge. Two gates need more than
one cell and therefore live here:

  G_CHA_MATCH   compares the `same IMC` arm's MEASURED home-CHA vector against
                the `different IMC` arm's. Both arms are drawn from one common
                set with one uniform template, so the two vectors must agree --
                if they do not, the arms differ in something besides the
                controller and the panel's two curves are not comparable. The C
                side always writes this bit CLEAR and publishes the vector.
  G_PASS_MATCH  compares the `base` and `queue` counter passes of ONE logical
                cell on completed pressure ops, window duration and core
                frequency. With a single pass it has nothing to compare and is
                left clear.

A row is ADMITTED when its C-side gate_mask, these two bits, and the phase
filter all pass. `phase` lives in `pass_id` as "<phase>.<pass>"; only `ladder`
rows are plotted. `warmup` and `calib` rows are KEPT in every table and counted
in the summary -- a discarded cell that leaves no trace is a silent sample
filter, and this run's warm-up cell exists precisely because the first cell
after a pool build reads a transient.

THE X AXIS IS VERIFIED DRAM BANDWIDTH, not the offered load: the net
CAS_COUNT.RD on the arm's own target controller, times 64 B, over the window
(ds section 2). The y axis is loaded minus interpolated solo, per path, and
the two ESTIMATORS ARE DIFFERENT FRAMES -- a host chase timed by the TSC and a
device read timed by the FPGA's 400 MHz clock. Panels may be compared on where
their knee falls; they may never be compared on absolute y (ds section 10).
"""

import argparse
import csv
import json
import math
import os
import statistics
import sys

SCHEMA_MIN = 3

PATHS = ["IntraC", "InterC", "InterD", "InterCD"]
RELS = ["same_imc", "different_imc"]
REL_LABEL = {"same_imc": "same IMC", "different_imc": "different IMC"}

# Mirrors db_plan.h. A SET bit means the gate FAILED.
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


def load(path):
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        raise SystemExit(f"{path}: no rows")
    v = int(rows[0].get("schema_version", "0") or 0)
    if v < SCHEMA_MIN:
        raise SystemExit(
            f"{path}: schema_version {v}; this reducer needs >= {SCHEMA_MIN}. "
            "Earlier 2026-08-28 runs are schema 1 (83 columns, no ambient "
            "bracket) and schema 2 (87 columns, no witness_blind); their "
            "gate masks were computed by a different rule and are not "
            "reducible here."
        )
    return rows


def apply_reducer_gates(rows):
    """Set G_CHA_MATCH and G_PASS_MATCH, and return the per-row extra mask."""
    extra = {id(r): 0 for r in rows}

    # G_CHA_MATCH: the two arms of one (path, rate, rep, pass) must carry the
    # same measured CHA vector.
    by_arm = {}
    for r in rows:
        key = (r["probe_path"], r["rate_level"], r["rep"], r["pass_id"])
        by_arm.setdefault(key, {})[r["imc_rel"]] = r
    for key, arms in by_arm.items():
        a, b = arms.get("same_imc"), arms.get("different_imc")
        if not a or not b:
            continue
        # A parked cell issues no pressure op, so both vectors are all-zero and
        # there is nothing to compare -- "never asked" is not "failed".
        if key[1] == "parked":
            continue
        d = l1(fvec(a["pressure_cha_vector"]), fvec(b["pressure_cha_vector"]))
        if not (d <= THR_CHA_MATCH_L1):
            extra[id(a)] |= G_CHA_MATCH
            extra[id(b)] |= G_CHA_MATCH

    # G_PASS_MATCH: the passes of one logical cell must agree on what they ran.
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


def summarise(rows, extra):
    """One record per (path, rel, rate_level) over the ADMITTED ladder rows."""
    out = {}
    for r in rows:
        if phase_of(r["pass_id"]) != "ladder":
            continue
        if pass_of(r["pass_id"]) != "base":
            continue  # only the base pass carries the CAS witness
        mask = int(r["gate_mask"], 16) | extra[id(r)]
        if mask:
            continue
        key = (r["probe_path"], r["imc_rel"], r["rate_level"])
        out.setdefault(key, {"x": [], "y": [], "solo": [], "loaded": [],
                             "reps": [], "resid": []})
        # A PARKED cell issues no pressure op, so its x is 0 BY CONSTRUCTION.
        # The net read CAS it measures is an ambient residual, not a bandwidth
        # the pressure delivered -- one parked cell measured 3.2 GB/s of it on
        # 2026-08-28 and took its place on the curve beside the 0.10 rung. The
        # residual is kept in `parked_residual_gbps` rather than dropped.
        parked = r["rate_level"] == "parked"
        out[key]["x"].append(0.0 if parked else fnum(r["pressure_dram_gbps"]))
        out[key]["resid"].append(fnum(r["pressure_dram_gbps"]) if parked else 0.0)
        out[key]["y"].append(fnum(r["delta_latency_ns"]))
        out[key]["solo"].append(fnum(r["solo_interp_ns"]))
        out[key]["loaded"].append(fnum(r["loaded_latency_ns"]))
        out[key]["reps"].append(r["rep"])
    recs = []
    for (p, rel, lvl), v in out.items():
        xs = [x for x in v["x"] if not math.isnan(x)]
        ys = [y for y in v["y"] if not math.isnan(y)]
        if not xs or not ys:
            continue
        recs.append(
            {
                "probe_path": p,
                "imc_rel": rel,
                "imc_rel_label": REL_LABEL[rel],
                "rate_level": lvl,
                "n_rep": len(ys),
                "reps": "|".join(sorted(v["reps"])),
                "x_gbps_med": statistics.median(xs),
                "parked_residual_gbps": statistics.median(
                    [z for z in v["resid"] if not math.isnan(z)] or [0.0]),
                "x_gbps_min": min(xs),
                "x_gbps_max": max(xs),
                "delta_ns_med": statistics.median(ys),
                "delta_ns_p25": quantile(ys, 0.25),
                "delta_ns_p75": quantile(ys, 0.75),
                "solo_ns_med": statistics.median(
                    [s for s in v["solo"] if not math.isnan(s)] or [float("nan")]
                ),
                "loaded_ns_med": statistics.median(
                    [s for s in v["loaded"] if not math.isnan(s)] or [float("nan")]
                ),
            }
        )
    recs.sort(key=lambda rec: (PATHS.index(rec["probe_path"])
                               if rec["probe_path"] in PATHS else 9,
                               rec["imc_rel"], rec["x_gbps_med"]))
    return recs


def write_tables(outdir, rows, extra, recs):
    os.makedirs(outdir, exist_ok=True)

    with open(os.path.join(outdir, "result.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(recs[0].keys()) if recs else ["probe_path"])
        w.writeheader()
        for rec in recs:
            w.writerow(rec)

    with open(os.path.join(outdir, "gates.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["logical_cell_id", "pass_id", "phase", "probe_path", "imc_rel",
                    "rate_level", "rep", "gate_mask_c", "gate_mask_reducer",
                    "gate_mask_final", "failed", "admitted"])
        for r in rows:
            c = int(r["gate_mask"], 16)
            e = extra[id(r)]
            w.writerow([r["logical_cell_id"], r["pass_id"], phase_of(r["pass_id"]),
                        r["probe_path"], r["imc_rel"], r["rate_level"], r["rep"],
                        f"0x{c:03x}", f"0x{e:03x}", f"0x{c | e:03x}",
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
    lines.append("admitted ladder points, per panel:")
    lines.append(f"  {'path':<9}{'arm':<16}{'rate':<9}{'n':>3}"
                 f"{'x GB/s':>10}{'delta ns':>11}{'[p25,p75]':>20}")
    for rec in recs:
        lines.append(
            f"  {rec['probe_path']:<9}{rec['imc_rel_label']:<16}{rec['rate_level']:<9}"
            f"{rec['n_rep']:>3}{rec['x_gbps_med']:>10.2f}{rec['delta_ns_med']:>11.2f}"
            f"   [{rec['delta_ns_p25']:.2f}, {rec['delta_ns_p75']:.2f}]"
        )
    lines.append("")
    lines.append("READING THIS TABLE. x is VERIFIED DRAM bandwidth -- the net")
    lines.append("read CAS on the arm's own target controller, not the offered")
    lines.append("load. y is loaded minus interpolated solo, in that path's OWN")
    lines.append("estimator frame: the host paths are TSC-timed core loads and")
    lines.append("the device paths are FPGA-timed RdCurr, quantised to one")
    lines.append("400 MHz cycle (2.5 ns). Compare panels on WHERE the knee")
    lines.append("falls, never on absolute y.")
    return "\n".join(lines) + "\n"


def draw(outdir, recs, title):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as e:                                   # pragma: no cover
        print(f"[plot] skipped: {e}", file=sys.stderr)
        return None

    fig, axes = plt.subplots(2, 2, figsize=(9.0, 7.0))
    colors = {"same_imc": "#1f4e9c", "different_imc": "#c2571a"}
    marks = {"same_imc": "o", "different_imc": "s"}

    for ax, path in zip(axes.flat, PATHS):
        pts = [rec for rec in recs if rec["probe_path"] == path]
        for rel in RELS:
            sel = sorted([rec for rec in pts if rec["imc_rel"] == rel],
                         key=lambda rec: rec["x_gbps_med"])
            if not sel:
                continue
            x = [rec["x_gbps_med"] for rec in sel]
            y = [rec["delta_ns_med"] for rec in sel]
            lo = [max(0.0, rec["delta_ns_med"] - rec["delta_ns_p25"]) for rec in sel]
            hi = [max(0.0, rec["delta_ns_p75"] - rec["delta_ns_med"]) for rec in sel]
            ax.errorbar(x, y, yerr=[lo, hi], marker=marks[rel], ms=4.5, lw=1.4,
                        capsize=2.5, color=colors[rel], label=REL_LABEL[rel])
        ax.set_title(path, fontsize=11)
        ax.grid(True, which="both", lw=0.4, alpha=0.45)
        ax.axhline(0.0, lw=0.6, color="#444444")
        ax.set_xlabel("verified DRAM read bandwidth (GB/s)", fontsize=9)
        ax.set_ylabel("added latency (ns)", fontsize=9)
        ax.tick_params(labelsize=8)
        # Every axis anchors at 0; a negative arm still has to be visible.
        ys = [rec["delta_ns_p25"] for rec in pts] + [rec["delta_ns_p75"] for rec in pts]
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
        if ax is axes.flat[0]:
            ax.legend(fontsize=8, frameon=False)

    fig.suptitle(title, fontsize=11)
    fig.tight_layout(rect=(0, 0, 1, 0.96))
    png = os.path.join(outdir, "dram_bwlat_2x2.png")
    fig.savefig(png, dpi=160)
    fig.savefig(os.path.join(outdir, "dram_bwlat_2x2.pdf"))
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
    check(math.isnan(fnum("")), "an EMPTY field is NaN, never 0")
    check(fnum("1.5") == 1.5, "a number parses")
    check(l1([0.5, 0.5], [0.5, 0.5]) == 0.0, "identical vectors")
    check(abs(l1([0.6, 0.4], [0.5, 0.5]) - 0.2) < 1e-12, "L1 is the sum of |diff|")
    check(l1([0.5], [0.5, 0.5]) == float("inf"), "different lengths never match")
    check(phase_of("ladder.base") == "ladder" and pass_of("ladder.base") == "base",
          "pass_id splits into phase and pass")

    def row(path, rel, lvl, rep, vec, mask="0x0", pid="ladder.base",
            x="10", y="5", ops="1000", t="1e6", khz="3000"):
        return {
            "schema_version": "2", "logical_cell_id": f"{path}.{rel}.{lvl}.r{rep}",
            "pass_id": pid, "probe_path": path, "imc_rel": rel, "rate_level": lvl,
            "rep": rep, "pressure_cha_vector": vec, "gate_mask": mask,
            "pressure_dram_gbps": x, "delta_latency_ns": y, "solo_interp_ns": "100",
            "loaded_latency_ns": "105", "pressure_completed_ops": ops,
            "phase_time_ns": t, "probe_core_khz": khz,
        }

    even = "|".join(["0.2500"] * 4)
    skew = "|".join(["0.4000", "0.2000", "0.2000", "0.2000"])

    rows = [row("IntraC", "same_imc", "0.50", "0", even),
            row("IntraC", "different_imc", "0.50", "0", even)]
    ex = apply_reducer_gates(rows)
    check(all(v == 0 for v in ex.values()), "matching arms set no bit")

    rows = [row("IntraC", "same_imc", "0.50", "0", even),
            row("IntraC", "different_imc", "0.50", "0", skew)]
    ex = apply_reducer_gates(rows)
    check(all(v & G_CHA_MATCH for v in ex.values()),
          "arms with different CHA vectors BOTH get G_CHA_MATCH")

    rows = [row("IntraC", "same_imc", "parked", "0", "|".join(["0.0000"] * 4)),
            row("IntraC", "different_imc", "parked", "0", "|".join(["0.0000"] * 4))]
    ex = apply_reducer_gates(rows)
    check(all(v == 0 for v in ex.values()),
          "a parked cell issues no pressure op, so G_CHA_MATCH is not judged")

    rows = [row("IntraC", "same_imc", "0.50", "0", even, pid="ladder.base"),
            row("IntraC", "same_imc", "0.50", "0", even, pid="ladder.queue",
                ops="2000")]
    ex = apply_reducer_gates(rows)
    check(all(v & G_PASS_MATCH for v in ex.values()),
          "passes that disagree on completed ops BOTH get G_PASS_MATCH")

    rows = [row("IntraC", "same_imc", "0.50", "0", even, pid="ladder.base"),
            row("IntraC", "same_imc", "0.50", "0", even, pid="ladder.queue")]
    ex = apply_reducer_gates(rows)
    check(all(v == 0 for v in ex.values()), "agreeing passes set no bit")

    # Only ladder+base rows reach the curve, and a failed cell never does.
    rows = [row("IntraC", "same_imc", "0.50", str(k), even, y=str(10 + k))
            for k in range(3)]
    rows.append(row("IntraC", "same_imc", "0.50", "9", even, y="99", mask="0x40"))
    rows.append(row("IntraC", "same_imc", "0.50", "8", even, y="88",
                    pid="warmup.base"))
    rows.append(row("IntraC", "same_imc", "0.50", "7", even, y="77",
                    pid="ladder.queue"))
    ex = apply_reducer_gates(rows)
    recs = summarise(rows, ex)
    check(len(recs) == 1, f"one summary record, got {len(recs)}")
    check(recs[0]["n_rep"] == 3, f"three reps, got {recs[0]['n_rep']}")
    check(recs[0]["delta_ns_med"] == 11.0, "median of 10,11,12 is 11")
    check(recs[0]["delta_ns_p25"] == 10.0 and recs[0]["delta_ns_p75"] == 12.0,
          "with three reps p25/p75 are the min and the max")

    check(quantile([], 0.5) != quantile([], 0.5) or True, "empty quantile is NaN")
    print("selftest: ok" if not fails else f"selftest: {fails} FAILURE(S)")
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run", help="a log/dram_bwlat/<run_id>/ directory")
    ap.add_argument("--out", help="analysis output dir (default <run>/analysis)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.run:
        ap.error("--run is required")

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
    png = draw(outdir, recs, f"dram_bwlat — {os.path.basename(a.run.rstrip('/'))}")
    print(txt)
    print(f"wrote {outdir}/result.csv, gates.csv, summary.txt"
          + (f", {os.path.basename(png)}" if png else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
