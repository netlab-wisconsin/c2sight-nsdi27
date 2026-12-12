#!/usr/bin/env python3
"""chart_cacheline_state.py — per-group counter tables for a cacheline-state run.

For each test group (start_state x op, the same grouping the bar/PDF plotters use:
`*.*_{start_state}.*_{op}`) write TWO files to <run_dir>/chart/:

  chart_<slug(start_state)>_<op>.csv         full table, one row per corner:
      corner, median_ns, replay_samples, <every CHA PMON counter, PER-OP>

  chart_<slug(start_state)>_<op>_brief.md    Markdown table, one row per corner:
      | corner | median_ns | s0_pmon | s1_pmon |
      Each socket cell lists base_name(per-op MEAN) for counters whose per-op MIN >
      MIN_KEEP (noise filtered out). The _s0/_s1 suffix is stripped (the column says
      the socket). A figure with no per-socket split lands in the s0 column.

  * median_ns      = robust per-corner MEDIAN latency (the value the bar plots
                     show), not the arithmetic mean — TSC us-scale outliers make
                     the mean unstable on this rig.
  * replay_samples = the per-op denominator (ops counted in the PMON window).
  * each PMON column = net counter / replay_samples  (per measured op).

Inputs (already written by the sweep before plots run):
  <run_dir>/case_summary.csv   -> corner -> median_ns + axis metadata + order
  <run_dir>/pmon_summary.csv   -> corner -> per-window PMON totals + replay_samples

Pure stdlib. Best-effort: a missing/short CSV prints a warning, never raises.
Usage: chart_cacheline_state.py <run_dir>
"""
import csv
import glob
import os
import re
import sys

# ── grouping / ordering (kept in sync with python/experiments/cacheline_latency/plot_cacheline_state_pdf.py) ──
START_STATES = ["I", "S/E", "S", "E", "M", "Sd"]
OPS = ["R", "W"]
HOME_ORDER = {"S0": 0, "S1": 1, "HDM": 2}
NODE_ORDER = {"S0": 0, "S1": 1, "CXL": 2}
DEV_HINT_ORDER = {"nc": 0, "shared": 1, "owned": 2, "nc_push": 3, "rd_owned": 4}

MIN_KEEP = 0.8   # brief keeps a counter only if per-op MIN > this. Rationale: a
                 # truly-triggered event fires ~once per op, so its worst-rep min
                 # is ~>=1; anything below is noise that didn't fire every rep.
                 # (Was 0.9; lowered to 0.8 to recover real ~1/op events whose
                 #  worst rep dips just under 0.9, e.g. sf_s on S1.CXL_S.S0_R
                 #  min=0.87. See the false-negative analysis: still drops items
                 #  with mean~1 but min<0.8.)


def slug(state):
    return state.replace("/", "")


def display_corner(name):
    """Human-facing corner label. The I (Invalid) start_state fixes start_node=S0
    in this sweep, so the middle 'S0_I' segment carries no information for I_R/I_W
    corners — drop it: 'S1.S0_I.CXL_R-nc' -> 'S1.CXL_R-nc'. Idempotent; leaves
    E/S/M corners and already-2-segment names untouched. Display only — the raw
    dir name is still used to join case_summary/pmon_summary."""
    p = name.split(".")
    return f"{p[0]}.{p[2]}" if len(p) == 3 and p[1].rsplit("_", 1)[-1] == "I" else name


def read_csv(path):
    if not os.path.isfile(path):
        return [], []
    with open(path, newline="") as fh:
        rows = list(csv.reader(fh))
    if not rows:
        return [], []
    return rows[0], rows[1:]


def counter_cols(pmon_header):
    """The PMON event columns: everything between 'replay_samples' and the
    'top_socket' tail. Detected from the header so new counters appear
    automatically and column order matches the C binary's emit order."""
    try:
        lo = pmon_header.index("replay_samples") + 1
    except ValueError:
        return []
    hi = len(pmon_header)
    for tail in ("top_socket", "top_cha", "top_cha_net", "rc"):
        if tail in pmon_header:
            hi = min(hi, pmon_header.index(tail))
    return pmon_header[lo:hi]


def fmt_med(v):
    try:
        f = float(v)
    except (TypeError, ValueError):
        return ""
    return f"{f:.0f}" if abs(f - round(f)) < 0.05 else f"{f:.1f}"


_MMM_RE = re.compile(r"^\s*([-+0-9.eE]+)(?:\[([-+0-9.eE]+),([-+0-9.eE]+)\])?\s*$")

def parse_mmm(s):
    """Parse a raw 'mean[min,max]' cell (or bare 'mean') -> (mean, min, max) floats,
    or None. A bare mean (old CSVs) gives min=max=mean."""
    m = _MMM_RE.match(s or "")
    if not m:
        return None
    mean = float(m.group(1))
    lo = float(m.group(2)) if m.group(2) is not None else mean
    hi = float(m.group(3)) if m.group(3) is not None else mean
    return mean, lo, hi

def perop(total, samples):
    """Per-op (net/sample) for a raw 'mean[min,max]' cell. Returns
    (mean_perop, min_perop, 'mean[min,max]'_perop_str); (None, None, '') if N/A."""
    mmm = parse_mmm(total)
    try:
        n = float(samples)
    except (TypeError, ValueError):
        return None, None, ""
    if mmm is None or n <= 0:
        return None, None, ""
    mean, lo, hi = mmm[0] / n, mmm[1] / n, mmm[2] / n
    return mean, lo, f"{mean:.4f}[{lo:.4f},{hi:.4f}]"


def main(argv):
    if len(argv) != 2:
        print("usage: chart_cacheline_state.py <run_dir>", file=sys.stderr)
        return 2
    run_dir = argv[1]

    case_hdr, case_rows = read_csv(os.path.join(run_dir, "case_summary.csv"))
    pmon_hdr, pmon_rows = read_csv(os.path.join(run_dir, "pmon_summary.csv"))
    if not case_hdr:
        print(f"WARN chart: no case_summary.csv in {run_dir}; nothing to do")
        return 0

    ci = {name: k for k, name in enumerate(case_hdr)}
    pi = {name: k for k, name in enumerate(pmon_hdr)}
    counters = counter_cols(pmon_hdr)

    pmon_by_case = {}
    if pmon_hdr and "case" in pi:
        for r in pmon_rows:
            if len(r) > pi["case"]:
                pmon_by_case[r[pi["case"]]] = r

    groups = {}
    for r in case_rows:
        if len(r) <= max(ci.values()):
            continue
        st, op = r[ci["start_state"]], r[ci["op"]]
        groups.setdefault((st, op), []).append(r)
        # device R-owned (RdOwn) = ownership acquisition, i.e. write intent. Keep
        # it in the R chart (it IS a read) AND mirror a copy into the matching W
        # chart, hint relabelled 'rd_owned' so it sorts after the W hints and never
        # collides with the W-owned corner. (Matches the bar/PDF plotters.)
        if ("op_node" in ci and "dev_hint" in ci
                and r[ci["op_node"]] == "CXL" and op == "R"
                and r[ci["dev_hint"]] == "owned"):
            mr = list(r)
            mr[ci["dev_hint"]] = "rd_owned"
            groups.setdefault((st, "W"), []).append(mr)

    def order_key(r):
        return (
            HOME_ORDER.get(r[ci["home"]], 9),
            NODE_ORDER.get(r[ci["start_node"]], 9),
            NODE_ORDER.get(r[ci["op_node"]], 9),
            DEV_HINT_ORDER.get((r[ci["dev_hint"]] if "dev_hint" in ci else ""), 9),
        )

    # group counter columns by base figure -> {both, s0, s1} column names, so the
    # brief can prefer the per-socket pair and fall back to 'both' when a run has
    # no per-socket split for that figure (e.g. passes A/D in a non-full run).
    fig_groups = {}  # base -> {"both":col, "s0":col, "s1":col}
    fig_order = []
    for c in counters:
        if c.endswith("_s0"):
            base, kind = c[:-3], "s0"
        elif c.endswith("_s1"):
            base, kind = c[:-3], "s1"
        else:
            base, kind = c, "both"
        if base not in fig_groups:
            fig_groups[base] = {"both": None, "s0": None, "s1": None}
            fig_order.append(base)
        fig_groups[base][kind] = c

    out_dir = os.path.join(run_dir, "chart")
    os.makedirs(out_dir, exist_ok=True)
    # regenerate fresh: drop stale brief tables (old .txt briefs + .md briefs)
    for pat in ("chart_*.txt", "chart_*_brief.md"):
        for old in glob.glob(os.path.join(out_dir, pat)):
            try:
                os.remove(old)
            except OSError:
                pass

    csv_header = ["corner", "median_ns", "replay_samples"] + counters
    written = []
    for st in START_STATES:
        for op in OPS:
            corners = groups.get((st, op))
            if not corners:
                continue
            corners = sorted(corners, key=order_key)

            # gather per-corner (case, median_ns, replay_samples,
            #                    [(counter, mean_perop, min_perop, 'mean[min,max]'_str)])
            recs = []
            for r in corners:
                case = r[ci["case"]]
                med = fmt_med(r[ci["median_ns"]]) if "median_ns" in ci else ""
                pr = pmon_by_case.get(case)
                if pr is not None and "replay_samples" in pi:
                    samples = pr[pi["replay_samples"]]
                    cols = [(c, *perop(pr[pi[c]] if c in pi and pi[c] < len(pr) else None, samples))
                            for c in counters]
                else:
                    samples = ""
                    cols = [(c, None, None, "") for c in counters]
                recs.append((display_corner(case), med, samples, cols))

            # full CSV (per-op mean[min,max] per counter)
            csv_path = os.path.join(out_dir, f"chart_{slug(st)}_{op}.csv")
            with open(csv_path, "w", newline="") as fh:
                w = csv.writer(fh)
                w.writerow(csv_header)
                for case, med, samples, cols in recs:
                    w.writerow([case, med, samples] + [s for _, _, _, s in cols])
            written.append(os.path.relpath(csv_path, run_dir))

            # condensed TXT as a 4-column table:
            #   corner | median_ns | s0 PMON | s1 PMON
            # A counter is listed only when its per-op MIN > MIN_KEEP (min ~0 over
            # the reps => noise, dropped); the displayed value is the per-op MEAN
            # only (no [min,max]). The socket column already says s0/s1, so the
            # _s0/_s1 suffix is stripped. A figure with no per-socket split (rare:
            # passes A/D in a non-full run) lands in the s0 column with its base name.
            def cells_for(byname, kind):
                out = []
                for base in fig_order:
                    g = fig_groups[base]
                    col = g[kind]
                    if not col and not (g["s0"] or g["s1"]):
                        col = g["both"]          # both-only figure -> show in s0 column
                        if kind != "s0":
                            continue
                    if not col:
                        continue
                    pair = byname.get(col)       # (mean, min, mmm_str)
                    if pair and pair[1] is not None and pair[1] > MIN_KEEP:
                        out.append(f"{base}({pair[0]:.2f})")
                return " ".join(out)

            table = []
            for case, med, samples, cols in recs:
                byname = {c: (mean, minp, s) for c, mean, minp, s in cols}
                table.append((case, str(med), cells_for(byname, "s0"), cells_for(byname, "s1")))

            md_path = os.path.join(out_dir, f"chart_{slug(st)}_{op}_brief.md")
            with open(md_path, "w") as fh:
                fh.write(f"### `*.*_{slug(st)}.*_{op}` — per-op CHA PMON mean "
                         f"(counters with per-op min > {MIN_KEEP}); "
                         f"median_ns = robust median latency\n\n")
                fh.write("| corner | median_ns | s0_pmon | s1_pmon |\n")
                fh.write("|---|---:|---|---|\n")
                for case, med, s0s, s1s in table:
                    fh.write(f"| {case} | {med} | {s0s} | {s1s} |\n")
            written.append(os.path.relpath(md_path, run_dir))

    if written:
        print(f"chart: {len(written)} tables written to {out_dir}/")
        for p in written:
            print(f"  {p}")
    else:
        print("chart: no groups found; no tables written")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
