#!/usr/bin/env python3
"""hdm_perop_summary — per-op directory-signal brief for HDM-homed corners.

Unlike hdm_trace_summary.py (page-level AR/AW/lines), this asks the directory
question per op: within each op window, is there a SAME-LINE repeated AR (the
inline-metadata fingerprint), an OTHER address (separate-DRAM-dir fingerprint),
or only ordinary data (+ M-state AW->AR writeback)? This turns the page-level
"R > lines" surplus into a per-op verdict.

Input: a staging dir (log/hdm_trace_<ts>/) with one subdir per corner, each
holding trace_<corner>.csv + run.log (test_line_addr=0x..) and, for host-op
corners, host_win_<corner>.csv.

Output (into <staging>/chart/ by default, or --out-dir):
  hdm_perop_summary.csv   full per-corner table
  hdm_perop_brief.md      human-readable per-state table + interpretation

Usage: hdm_perop_summary.py <staging_dir> [--out-dir DIR]
"""
import csv, glob, os, sys
from collections import defaultdict
import analyze_hdm_perop as A


def display_corner(name):
    # mirror hdm_trace_summary.display_corner: I start_state pins start_node=S0,
    # so 'HDM.S0_I.S0_R' -> 'HDM.S0_R'. E/S/M pass through.
    p = name.split(".")
    return f"{p[0]}.{p[2]}" if len(p) == 3 and p[1].rsplit("_", 1)[-1] == "I" else name


def state_op_of(corner):
    p = corner.split(".")                  # HDM . <node>_<state> . <onode>_<op>[-hint]
    state = p[1].rsplit("_", 1)[-1]        # I/S/E/M
    op = p[2].split("_", 1)[1][0]          # 'S0_R'->'R', 'CXL_W-nc_push'->'W'
    return state, op


def summarize(rundir):
    r = A.analyze_corner(rundir)
    if not r:
        return None
    ops = r["ops"]
    src = ops[0]["src"] if ops else "?"
    d_ar = sum(o["cls"]["DATA_AR"] for o in ops)
    d_aw = sum(o["cls"]["DATA_AW"] for o in ops)
    other = sum(o["cls"]["OTHER_AR"] + o["cls"]["OTHER_AW"] for o in ops)
    # directory-relevant per-op signals (robust even with construction ops mixed in,
    # because each is evaluated WITHIN a single op window):
    multi_ar = any(s.count("AR") > 1 for o in ops for s in o["lines"].values())
    writeback = any("AW" in s and "AR" in s for o in ops for s in o["lines"].values())
    return dict(corner=r["corner"], label=r.get("label", r["corner"]),
                base=r["base"], src=src, ops=len(ops),
                d_ar=d_ar, d_aw=d_aw, other=other,
                multi_ar=multi_ar, writeback=writeback)


def verdict(s):
    if s["multi_ar"]:
        return "SAME-LINE MULTI-AR (inline-metadata candidate!)"
    if s["other"] > 0:
        return f"OTHER x{s['other']} (separate-dir candidate / background)"
    if s["writeback"]:
        return "read + AW->AR writeback (M dirty / data write-back)"
    if s["d_ar"] > 0:
        return "ordinary data reads only (no surplus same-line AR)"
    if s["d_aw"] > 0:
        return "data writes only (writeback/push)"
    return "no on-page HDM DRAM inside op windows (DCOH hit / host-served)"


def main(argv):
    if len(argv) < 2:
        print(__doc__); return 1
    stage = argv[1]
    out = stage
    if "--out-dir" in argv:
        out = argv[argv.index("--out-dir") + 1]
    chart = os.path.join(out, "chart")
    os.makedirs(chart, exist_ok=True)

    results = {}
    for d in sorted(glob.glob(os.path.join(stage, "*"))):
        if not os.path.isdir(d):
            continue
        s = summarize(d)
        if s and s["corner"].startswith("HDM."):   # HDM-homed (trace name HDM.<state>.<op>)
            results[s["label"]] = s                 # key by dir name -> hint variants stay distinct
    if not results:
        print("no HDM traces summarized", file=sys.stderr); return 1

    # 1) CSV
    sp = os.path.join(chart, "hdm_perop_summary.csv")
    with open(sp, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["corner", "rendered", "state", "op", "src", "base_line_hex",
                    "n_ops", "inwin_DATA_AR", "inwin_DATA_AW", "inwin_OTHER",
                    "same_line_multi_AR", "has_AW_AR_writeback", "verdict"])
        for cn in sorted(results):
            s = results[cn]; st, op = state_op_of(s["corner"])
            w.writerow([cn, display_corner(s["corner"]), st, op, s["src"], hex(s["base"]),
                        s["ops"], s["d_ar"], s["d_aw"], s["other"],
                        int(s["multi_ar"]), int(s["writeback"]), verdict(s)])

    # headline tallies
    n = len(results)
    n_multi = sum(1 for s in results.values() if s["multi_ar"])
    n_other = sum(1 for s in results.values() if s["other"] > 0)
    n_dev = sum(1 for s in results.values() if s["src"] == "dev")
    n_host = sum(1 for s in results.values() if s["src"] == "host")
    other_corners = sorted(f"{cn} (x{results[cn]['other']})"
                           for cn in results if results[cn]["other"] > 0)

    # 2) brief md grouped by state
    L = ["# HDM per-op directory-signal brief — HDM-homed corners", "",
         "Each op window (device op = TGEN issue->complete; host op = "
         "`host_win_<corner>.csv`) is classified for the **directory question**:",
         "",
         "- **same-line multi-AR** = a repeated `AR` on the *same* line inside one op "
         "= the inline-hidden-metadata fingerprint (H-inline-hidden).",
         "- **OTHER** = a DRAM beat at a non-test address inside an op window = the "
         "separate-DRAM-directory fingerprint (H-separate-dram).",
         "- **AW->AR** = read preceded by a write-back = M-state dirty data (not a dir read).",
         "",
         f"**Headline ({n} corners = {n_dev} device-op + {n_host} host-op):**",
         f"- same-line multi-AR: **{n_multi}/{n}** corners.",
         f"- in-window OTHER: **{n_other}/{n}** corners"
         + (f" ({', '.join(other_corners)})" if other_corners else "") + ".",
         "",
         "Note: `n_ops` and `inwin_DATA_AR` count ALL op windows incl. control/seed "
         "(device corners); the multi-AR / OTHER verdicts are per-op and robust. When "
         "phase stamps are present, restrict attention to the `measure` phase via "
         "`analyze_hdm_perop.py`. Host-op corners use host_win windows (host R/W rarely "
         "touch HDM DRAM -> mostly 0 D_AR).",
         ""]
    by_st = defaultdict(list)
    for cn in sorted(results):
        by_st[state_op_of(results[cn]["corner"])[0]].append(cn)
    for st in ["I", "S", "E", "M"]:
        if st not in by_st:
            continue
        L += [f"### start_state = {st}", "",
              "| corner | base_line | src | n_ops | D_AR | D_AW | OTHER | multiAR | verdict |",
              "|---|---|---|---:|---:|---:|---:|:---:|---|"]
        for cn in by_st[st]:
            s = results[cn]
            L.append(f"| {cn} | {hex(s['base'])} | {s['src']} | "
                     f"{s['ops']} | {s['d_ar']} | {s['d_aw']} | {s['other']} | "
                     f"{'YES' if s['multi_ar'] else 'no'} | {verdict(s)} |")
        L.append("")
    bp = os.path.join(chart, "hdm_perop_brief.md")
    open(bp, "w").write("\n".join(L) + "\n")
    print(f"wrote {sp}\nwrote {bp}  ({n} corners; multi-AR {n_multi}/{n}, OTHER {n_other}/{n})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
