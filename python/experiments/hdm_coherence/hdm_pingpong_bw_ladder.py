#!/usr/bin/env python3
"""hdm_pingpong_bw_ladder — drive bin/hdm_pingpong_perf across a stress ladder and find
the bandwidth saturation plateau (see doc/opened_issues/
hdm_pingpong_bandwidth_latency.md §4.5).

Architecture (mirrors coh_matrix.py <-> coh_runner):
  - bin/hdm_pingpong_perf is the single C process that owns ONE stress
    point: it allocates the HDM/DRAM arrays, runs the free-running WORK/IDLE
    windows under CHA PMON for every selected scenario, and writes a CSV with
    one row per (scenario, rep).
  - This script sweeps the ladder (thread pairs x lines-per-pair), runs the
    binary once per point with --reps, parses the per-point CSV, reduces reps
    to a median per (scenario, point), writes one master CSV, and applies the
    saturation criterion: a scenario is saturated at the first pairs value
    after which median net-handoffs/sec improves by < --plateau-pct for
    --plateau-runs consecutive higher points.

The final saturated bandwidth is the plateau, NOT the overloaded tail. A drop
after the plateau (queueing / scheduler contention) is reported, not hidden.

Run under sudo (the binary needs root for MMIO/MSR); this script prepends
`sudo` to each invocation like coh_matrix.py.
"""

import argparse
import csv
import datetime
import os
import pathlib
import shlex
import statistics
import subprocess
import sys

SCENARIOS = ("HDM.xsock", "DRAM.s1home", "DRAM.s0home", "HDM.samesock")


def parse_args():
    ap = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter,
        description=__doc__)
    ap.add_argument("--pairs", default="1,2,4,8,16",
                    help="comma list of thread-pair counts (default 1,2,4,8,16)")
    ap.add_argument("--lines-per-pair", default="4096",
                    help="comma list of lines per pair (default 4096)")
    ap.add_argument("--duration-ms", type=int, default=1000)
    ap.add_argument("--warmup-ms", type=int, default=50)
    ap.add_argument("--reps", type=int, default=5,
                    help="reps per point; median is used (default 5)")
    ap.add_argument("--scenarios", default=",".join(SCENARIOS),
                    help="comma list (default: all four)")
    ap.add_argument("--cpu-a", type=int, default=0)
    ap.add_argument("--cpu-b", type=int, default=32)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--clst", choices=("first", "all", "none"), default="first",
                    help="run the HDM CLST device-visibility capture on the first "
                         "point only / every point / never (default first)")
    ap.add_argument("--plateau-pct", type=float, default=0.05,
                    help="fractional improvement below which a point counts as "
                         "'no gain' (default 0.05 = 5%%)")
    ap.add_argument("--plateau-runs", type=int, default=2,
                    help="consecutive no-gain points to call saturation (default 2)")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    ap.add_argument("--csv", default=None, help="master CSV path (default: under run dir)")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the commands without running them")
    return ap.parse_args()


def int_list(s):
    return [int(x) for x in s.split(",") if x.strip()]


def chown_to_sudo_user(path):
    """Hand logs back to the real user when running under sudo."""
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if not uid or not gid:
        return
    try:
        for root, dirs, files in os.walk(path):
            for name in dirs + files:
                os.chown(os.path.join(root, name), int(uid), int(gid))
        os.chown(path, int(uid), int(gid))
    except OSError:
        pass


def run_point(args, run_dir, pairs, lpp, do_clst):
    """Run one (pairs, lpp) stress point; return the list of CSV row dicts."""
    point_csv = run_dir / f"point_p{pairs}_l{lpp}.csv"
    cmd = [
        "sudo", os.path.join(args.bin_dir, "hdm_pingpong_perf"),
        "--mode", "bw",
        "--pairs", str(pairs),
        "--lines-per-pair", str(lpp),
        "--duration-ms", str(args.duration_ms),
        "--warmup-ms", str(args.warmup_ms),
        "--reps", str(args.reps),
        "--scenarios", args.scenarios,
        "--cpu-a", str(args.cpu_a),
        "--cpu-b", str(args.cpu_b),
        "--bdf", args.bdf,
        "--log-dir", str(run_dir),
        "--csv", str(point_csv),
    ]
    if not do_clst:
        cmd.append("--no-clst")

    print(f"[hdm_pingpong_bw_ladder] pairs={pairs} lpp={lpp}: {' '.join(shlex.quote(c) for c in cmd)}")
    if args.dry_run:
        return []
    try:
        subprocess.run(cmd, check=True)
    except subprocess.CalledProcessError as e:
        print(f"[hdm_pingpong_bw_ladder] WARN: point pairs={pairs} lpp={lpp} failed (rc={e.returncode})")
        return []
    if not point_csv.exists():
        print(f"[hdm_pingpong_bw_ladder] WARN: no CSV produced for pairs={pairs} lpp={lpp}")
        return []
    with open(point_csv, newline="") as f:
        return list(csv.DictReader(f))


def reduce_point(rows, scenario):
    """Median of the per-rep rows of one scenario at one point."""
    srows = [r for r in rows if r.get("scenario") == scenario]
    if not srows:
        return None

    def med(col, cast=float):
        vals = [cast(r[col]) for r in srows if r.get(col) not in (None, "")]
        return statistics.median(vals) if vals else 0

    return {
        "scenario": scenario,
        "pairs": int(srows[0]["pairs"]),
        "lines_per_pair": int(srows[0]["lines_per_pair"]),
        "total_lines": int(srows[0]["total_lines"]),
        "working_set_bytes": int(srows[0]["working_set_bytes"]),
        "reps": len(srows),
        "median_net_snoop_resp_lnd": med("net_snoop_resp_lnd"),
        "median_handoff_rate": med("handoff_rate"),
        "median_coh_bandwidth_GiBs": med("coh_bandwidth_GiBs"),
        "median_store_attempts_total": med("store_attempts_total"),
        "median_net_snoops_sent": med("net_snoops_sent"),
        "home_socket": srows[0].get("home_socket", ""),
        "top_cha": srows[0].get("top_cha", ""),
        "clst_h2d": med("clst_h2d"),
        "clst_positive_control": med("clst_positive_control"),
    }


def find_plateau(series, pct, runs):
    """series: list of (pairs, metric) sorted by pairs. Return (sat_pairs,
    sat_metric, note). Saturation = first point after which the metric improves
    by < pct vs the running max for `runs` consecutive higher points."""
    if not series:
        return None, None, "no data"
    peak = series[0][1]
    nogain = 0
    sat = series[0]
    for i in range(1, len(series)):
        pairs, m = series[i]
        improve = (m - peak) / peak if peak > 0 else 0.0
        if improve < pct:
            nogain += 1
            if nogain == 1:
                sat = series[i - 1]
            if nogain >= runs:
                tail = "; tail drops" if series[-1][1] < peak * (1 - pct) else ""
                return sat[0], sat[1], f"saturated (peak {peak:.3f} GiB/s){tail}"
        else:
            nogain = 0
        if m > peak:
            peak = m
    return series[-1][0], series[-1][1], "still climbing at max pairs — extend ladder"


def main():
    args = parse_args()
    if os.geteuid() != 0:
        print("[hdm_pingpong_bw_ladder] WARN: not root — the binary needs sudo for MMIO/MSR.",
              file=sys.stderr)

    pairs_list = sorted(set(int_list(args.pairs)))
    lines_list = int_list(args.lines_per_pair)
    scen_list = [s for s in args.scenarios.split(",") if s.strip()]

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir = pathlib.Path(args.out_dir) / f"hdm_pingpong_bw_ladder_{stamp}"
    run_dir.mkdir(parents=True, exist_ok=True)
    master_csv = pathlib.Path(args.csv) if args.csv else run_dir / "hdm_pingpong_bw_ladder_master.csv"

    print(f"[hdm_pingpong_bw_ladder] pairs={pairs_list} lines_per_pair={lines_list} "
          f"reps={args.reps} duration_ms={args.duration_ms}")
    print(f"[hdm_pingpong_bw_ladder] run dir: {run_dir}")

    master = []
    first_point = True
    for lpp in lines_list:
        for pairs in pairs_list:
            do_clst = (args.clst == "all") or (args.clst == "first" and first_point)
            rows = run_point(args, run_dir, pairs, lpp, do_clst)
            first_point = False
            for scen in scen_list:
                red = reduce_point(rows, scen)
                if red:
                    master.append(red)

    cols = ["scenario", "pairs", "lines_per_pair", "total_lines", "working_set_bytes",
            "reps", "median_net_snoop_resp_lnd", "median_handoff_rate",
            "median_coh_bandwidth_GiBs", "median_store_attempts_total",
            "median_net_snoops_sent", "home_socket", "top_cha",
            "clst_h2d", "clst_positive_control"]
    if master:
        with open(master_csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
            w.writeheader()
            for r in master:
                w.writerow(r)
        print(f"[hdm_pingpong_bw_ladder] master CSV: {master_csv}")

    # Saturation summary + headline series, per (scenario, lines).
    print("\n===== saturation summary (median net-handoff bandwidth) =====")
    for lpp in lines_list:
        for scen in scen_list:
            series = sorted(
                [(r["pairs"], r["median_coh_bandwidth_GiBs"])
                 for r in master if r["scenario"] == scen and r["lines_per_pair"] == lpp],
                key=lambda t: t[0])
            if not series:
                continue
            sp, sm, note = find_plateau(series, args.plateau_pct, args.plateau_runs)
            curve = "  ".join(f"{p}:{m:.2f}" for p, m in series)
            print(f"[{scen} lpp={lpp}] GiB/s by pairs: {curve}")
            print(f"    -> saturated @ pairs={sp}  ~{sm:.3f} GiB/s  [{note}]")

    chown_to_sudo_user(str(run_dir))
    if args.csv:
        chown_to_sudo_user(str(master_csv))


if __name__ == "__main__":
    main()
