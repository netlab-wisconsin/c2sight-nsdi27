#!/usr/bin/env python3
"""hdm_trace_summary.py — summarize the HDM-monitor DRAM-access fingerprint per
HDM-homed corner of a cacheline_state_lat run, and ADD it to the chart briefs.

Input: a staging dir (log/hdm_trace_<ts>/) with one subdir per corner, each
holding trace_<corner>.csv (unified CLST+HDM+TGEN event trace) and a run.log
carrying "test_line_addr=0x.." (the test page line addr = pg.phys>>6).

On THIS FPGA build the HDM-AXI device-offset addr equals the CXL PA line
(pg.phys>>6) for the test page (verified: in-window beats have delta=+0x0 vs the
TGEN op PA; off-page clusters are background HDM traffic). So on-page = HDM beats
with base <= addr < base+64. The measurement replay (clst_phase, <=64 ops over
the page lines) is a tight cluster after a >GAP-cycle idle gap that follows the
positive-control build; we split on that gap.

Per corner we report, over the on-page MEASUREMENT beats:
  AR = DRAM reads  (a device/host op that MISSED the DCOH cache -> read HDM DRAM)
  AW = DRAM writes (a write-back / directory or data update riding the op;
                    AW on a READ op = the directory/data write-back fingerprint)
  n  = distinct test lines touched in the measurement window (the denominator)
  -> AR/line, AW/line.

Outputs (into <results_dir>/chart/):
  hdm_dram_summary.csv         full per-corner table
  hdm_dram_brief.md            human-readable per-state table + interpretation
  chart_<state>_<op>_brief.md  gains a trailing `hdm_dram` column (HDM rows only;
                               other rows blank). Existing columns are untouched.

Usage: hdm_trace_summary.py <staging_dir> <results_dir> [--briefs]
"""
import csv, glob, os, re, sys
from collections import defaultdict

GAP = 8_000_000   # st_clk cycles (~20 ms @400 MHz): control/measurement boundary

def display_corner(name):
    # mirror merge_bucket_chart.display_corner: I start_state pins start_node=S0,
    # so 'HDM.S0_I.S0_R' -> 'HDM.S0_R'. E/S/M pass through.
    p = name.split(".")
    return f"{p[0]}.{p[2]}" if len(p) == 3 and p[1].rsplit("_", 1)[-1] == "I" else name

def base_of(d):
    rl = os.path.join(d, "run.log")
    if not os.path.isfile(rl): return None
    for ln in open(rl, errors="replace"):
        if "test_line_addr=0x" in ln:
            return int(ln.split("test_line_addr=0x")[1].split()[0], 16)
    return None

def load_hdm_onpage(trace, base):
    """on-page HDM beats (carry an address: AR/AW), in capture order."""
    rows = []
    with open(trace) as f:
        rd = csv.reader(f); next(rd, None)
        for r in rd:
            if len(r) < 8 or r[2] != "HDM": continue
            try: addr = int(r[5], 16)
            except ValueError: continue
            if base <= addr < base + 64:
                rows.append((int(r[0]), addr, r[6].split()[0]))  # ts, addr, phase
    rows.sort()
    return rows

def measurement_cluster(rows):
    if not rows: return rows
    cut = 0
    for i in range(1, len(rows)):
        if rows[i][0] - rows[i-1][0] > GAP: cut = i
    return rows[cut:]

def analyze(d):
    tr = glob.glob(os.path.join(d, "trace_*.csv"))
    base = base_of(d)
    if not tr or base is None: return None
    onpage = load_hdm_onpage(tr[0], base)
    meas = measurement_cluster(onpage)
    ar = sum(1 for r in meas if r[2] == "AR")
    aw = sum(1 for r in meas if r[2] == "AW")
    lines = defaultdict(list)
    for ts, addr, ph in meas:
        lines[addr - base].append(ph)
    n = len(lines)
    return dict(corner=os.path.basename(d), base=base, ar=ar, aw=aw, n=n,
                onpage_total=len(onpage), meas_total=len(meas),
                ar_pl=(ar/n if n else 0.0), aw_pl=(aw/n if n else 0.0),
                lines=lines)

def fingerprint(r):
    if r["meas_total"] == 0:           return "silent (DCOH hit: no HDM DRAM access)"
    if r["aw"] == 0:                   return "DRAM read only (miss->read; no writeback)"
    if r["ar"] == 0:                   return "DRAM write only (writeback/push)"
    return "read + writeback (dir/data write-back fingerprint)"

def cell(r):
    """compact inline brief column value."""
    if r is None:                return ""
    if r["meas_total"] == 0:     return "silent"
    return f"R{r['ar']}/W{r['aw']}/{r['n']}ln"

# ---- state/op routing for the per-corner -> brief-file mapping ----
def state_op_of(corner):
    p = corner.split(".")                  # HDM . <node>_<state> . <onode>_<op>[-hint]
    state = p[1].rsplit("_", 1)[-1]        # I/S/E/M
    op = p[2].split("_", 1)[1][0]          # 'S0_R'->'R', 'CXL_W-nc_push'->'W'
    return state, op

def main(argv):
    stage = argv[1]; res = argv[2]
    do_briefs = "--briefs" in argv[3:]
    chart = os.path.join(res, "chart")
    results = {}
    for d in sorted(glob.glob(os.path.join(stage, "HDM.*"))):
        if not os.path.isdir(d): continue
        r = analyze(d)
        if r: results[r["corner"]] = r
    if not results:
        print("no HDM traces analyzed", file=sys.stderr); return 1

    # 1) full summary CSV
    os.makedirs(chart, exist_ok=True)
    sp = os.path.join(chart, "hdm_dram_summary.csv")
    with open(sp, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["corner", "rendered", "state", "op", "base_line_hex",
                    "meas_ar", "meas_aw", "n_lines", "ar_per_line", "aw_per_line",
                    "onpage_total", "fingerprint"])
        for cn in sorted(results):
            r = results[cn]; st, op = state_op_of(cn)
            w.writerow([cn, display_corner(cn), st, op, hex(r["base"]),
                        r["ar"], r["aw"], r["n"], f"{r['ar_pl']:.2f}", f"{r['aw_pl']:.2f}",
                        r["onpage_total"], fingerprint(r)])
    print(f"wrote {sp}  ({len(results)} corners)")

    # 2) standalone human brief grouped by state
    L = ["# HDM-monitor DRAM-access fingerprint — HDM-homed corners",
         "",
         "On-page = HDM-AXI DRAM beats whose device-offset line == the test page "
         "(`pg.phys>>6`), in the clst_phase **measurement** replay (after the "
         "positive-control build). AR = DRAM read (DCOH miss), AW = DRAM write "
         "(write-back / directory or data update). AW on a READ = write-back "
         "fingerprint. `silent` = no on-page DRAM beat (DCOH cache hit).",
         "",
         "Caveat: for **device-built** start states (`CXL_*`) the per-line device "
         "re-seed (e.g. RdOwn for E/M) is interleaved with the measured op, so AR "
         "includes that one construction read; host-built states (`S0_*`/`S1_*`) "
         "seed before the replay, so their counts are the measured op alone.",
         ""]
    by_st = defaultdict(list)
    for cn in sorted(results): by_st[state_op_of(cn)[0]].append(cn)
    for st in ["I", "S", "E", "M"]:
        if st not in by_st: continue
        L += [f"### start_state = {st}", "",
              "| corner | base_line | AR | AW | lines | AR/ln | AW/ln | fingerprint |",
              "|---|---|---:|---:|---:|---:|---:|---|"]
        for cn in by_st[st]:
            r = results[cn]
            L.append(f"| {display_corner(cn)} | {hex(r['base'])} | {r['ar']} | {r['aw']} | "
                     f"{r['n']} | {r['ar_pl']:.2f} | {r['aw_pl']:.2f} | {fingerprint(r)} |")
        L.append("")
    bp = os.path.join(chart, "hdm_dram_brief.md")
    open(bp, "w").write("\n".join(L) + "\n")
    print(f"wrote {bp}")

    # 3) inject a trailing hdm_dram column into the 8 chart briefs (HDM rows only)
    if do_briefs:
        # rendered-corner -> cell value
        cellmap = {display_corner(cn): cell(results[cn]) for cn in results}
        for bf in sorted(glob.glob(os.path.join(chart, "chart_*_brief.md"))):
            inject_brief(bf, cellmap)
    return 0

def inject_brief(path, cellmap):
    lines = open(path).read().splitlines()
    if any(l.startswith("| corner") and "hdm_dram" in l for l in lines):
        print(f"skipped {os.path.basename(path)}: hdm_dram column already present")
        return
    out = []; changed = 0
    for ln in lines:
        if not ln.startswith("|"):
            out.append(ln); continue
        cells = ln.split("|")              # ['', ' c1 ', ' c2 ', ..., '']
        col1 = cells[1].strip()
        if col1 == "corner":               # header
            if "hdm_dram" not in ln: ln = ln.rstrip() + " hdm_dram |"
        elif set(col1) <= set("-: ") and col1:   # separator row (---)
            ln = ln.rstrip() + "---|"
        else:                              # data row
            val = cellmap.get(col1, "")
            ln = ln.rstrip() + f" {val} |"
            if val: changed += 1
        out.append(ln)
    open(path, "w").write("\n".join(out) + "\n")
    print(f"injected {os.path.basename(path)}: {changed} HDM cells filled")

if __name__ == "__main__":
    sys.exit(main(sys.argv))
