#!/usr/bin/env python3
"""run_matrix.py -- the ds section 4.1 matrix as N independent bin/tl_sim runs.

Design: doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md sections 4.1 (the
matrix), 4.2 (windows), 5.3 (gates), 7.1 (artifacts).
Results: doc/opened_issues/track_less_trace_sim/README.md section 5.

One cell = one tl_sim invocation on one captured trace.  Cells are independent,
so they run in parallel; each keeps its own ds 7.1 directory (manifest.json,
result.csv, gates.json, raw/).  The runner adds, at the run level:

    manifest.json   argv, git sha, profile / flow-table / trace shas, the grid,
                    one record per cell (rc, wall seconds, peak RSS, gates)
    cells.csv       the same per-cell record, flat
    matrix.csv      every cell's result.csv concatenated (ds 7.3 long form,
                    schema unchanged, one extra column `trace_id` first)
    summary.csv     one row per cell with the headline metrics, for a first look
    gates.csv       cell x gate 1..11 (true / false / null)

Nothing here touches hardware or needs root.  The exit status is the number of
cells that did not complete cleanly (non-zero rc, or a gate that reads false).

    python3 run_matrix.py --dry-run                     # print the grid, run nothing
    python3 run_matrix.py --pilot                       # the two small traces, a 2x2 grid
    python3 run_matrix.py --traces stream_copy_small__20260908 gapbs_pr_g16__20260908 \\
        --workers 16 --run-id matrix_20260909
    python3 run_matrix.py --resume log/track_less_trace_sim/matrix_20260909   # finish an interrupted run

stdlib only.
"""
import argparse
import csv
import datetime
import hashlib
import json
import os
import pathlib
import platform
import random
import shutil
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
TRACES_DEFAULT = REPO / "log/track_less_trace_sim/traces"
PROFILES = REPO / "src/experiments/track_less_trace_sim/profiles"

# ds section 4.1, first round.  Rates in Maccess/s; 400 is the single-issue 400 MHz point.
GRID = {
    "policies": ["nc", "c", "mix"],
    "homes": ["LS", "RS"],
    "caches": [65536, 262144, 1048576, 4194304, 16777216],
    "rates_m": [100, 200, 400, 800, 1600, 2400, 4800, 9600],
}
PILOT = {
    "traces": ["synth_scan2_1k__20260908", "stream_copy_small__20260908"],
    "policies": ["nc", "c", "mix"], "homes": ["LS", "RS"],
    "caches": [65536, 16777216], "rates_m": [400, 4800],
}
# the trace gates a trace must pass to be enumerated (trace plan s0.6; G-T3 is
# advisory and G-T4 informational)
TRACE_GATES_REQUIRED = ("G-T1", "G-T2", "G-T5", "G-T6")

SUMMARY_METRICS = [
    # (column, metric, txn_class, unit)   all at socket=all, window=issue_drain
    ("issued", "issued_accesses.count", "", "count"),
    ("completed", "completed_accesses.count", "", "count"),
    ("lat_mean_ns", "access_latency.mean", "all", "ns"),
    ("lat_p95_ns", "access_latency.p95", "all", "ns"),
    ("ready_hit", "ready_hit.count", "", "count"),
    ("fill", "fill.count", "", "count"),
    ("clean_evict", "clean_evict.count", "", "count"),
    ("dirty_evict", "dirty_evict.count", "", "count"),
    ("back_inval", "back_invalidation.count", "", "count"),
    ("sf_lookup", "sf_lookup.count", "", "count"),
    ("sf_insert", "sf_insert.count", "", "count"),
    ("sf_remove", "sf_remove.count", "", "count"),
    ("sf_live_mean", "sf_live.mean", "", "entries"),
    ("sf_live_end", "sf_live.end", "", "entries"),
    ("dir_lookup", "dir_lookup.count", "", "count"),
    ("dir_update", "dir_update.count", "", "count"),
    ("imc_read", "imc_read.count", "", "count"),
    ("imc_write", "imc_write.count", "", "count"),
    ("tor_alloc_prq", "tor_alloc.count", "PRQ", "count"),
    ("tor_alloc_rrq", "tor_alloc.count", "RRQ", "count"),
    ("tor_alloc_ipq", "tor_alloc.count", "IPQ", "count"),
    ("tor_res_prq_ns", "tor_residency.mean", "PRQ", "ns"),
    ("tor_res_rrq_ns", "tor_residency.mean", "RRQ", "ns"),
    ("tor_res_ipq_ns", "tor_residency.mean", "IPQ", "ns"),
    ("tor_live_prq", "tor_live.mean", "PRQ", "entries"),
    ("tor_live_rrq", "tor_live.mean", "RRQ", "entries"),
    ("tor_live_ipq", "tor_live.mean", "IPQ", "entries"),
]


def sha256(path):
    try:
        return hashlib.sha256(open(path, "rb").read()).hexdigest()
    except OSError:
        return None


def git_sha():
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True,
                              text=True).stdout.strip() or None
    except OSError:
        return None


# ------------------------------------------------------------------ traces --
def trace_record(tdir):
    """What the runner needs to know about one trace directory, from its manifest."""
    tdir = pathlib.Path(tdir)
    man = tdir / "trace_manifest.json"
    rec = {"trace_id": tdir.name, "dir": str(tdir), "manifest_sha256": sha256(man),
           "trace_sha256": sha256(tdir / "trace.tlt.zst"), "records_mem": None,
           "footprint_bytes": None, "gates": {}, "eligible": False, "why": ""}
    if not man.exists():
        rec["why"] = "no trace_manifest.json"
        return rec
    m = json.load(open(man))
    rec["records_mem"] = (m.get("records") or {}).get("mem")
    rec["footprint_bytes"] = m.get("footprint_bytes") or (m.get("stats") or {}).get("footprint_bytes")
    gates = m.get("gates") or {}
    rec["gates"] = {k: (v.get("pass") if isinstance(v, dict) else v) for k, v in gates.items()}
    bad = [g for g in TRACE_GATES_REQUIRED if rec["gates"].get(g) is not True]
    rec["eligible"] = not bad
    rec["why"] = "" if not bad else "trace gate(s) not passed: " + " ".join(bad)
    return rec


def find_traces(root, names):
    root = pathlib.Path(root)
    if names:
        out = []
        for n in names:
            p = pathlib.Path(n)
            out.append(p if p.is_dir() else root / n)
        return out
    return sorted(p for p in root.iterdir() if p.is_dir() and (p / "trace.tlt.zst").exists())


# ------------------------------------------------------------------- cells --
def cell_id(trace_id, policy, cache, rate_m, home):
    return f"{trace_id}/{policy}_{cache}B_{rate_m}M_{home}"


def enumerate_cells(traces, grid):
    cells = []
    for t in traces:
        for policy in grid["policies"]:
            for home in grid["homes"]:
                for cache in grid["caches"]:
                    for rate_m in grid["rates_m"]:
                        cells.append(dict(cell=cell_id(t["trace_id"], policy, cache, rate_m, home),
                                          trace_id=t["trace_id"], trace_dir=t["dir"],
                                          policy=policy, home=home, cache_bytes=cache,
                                          rate_m=rate_m, records_mem=t["records_mem"]))
    return cells


def cell_cmd(a, c, out_dir):
    return [a.bin, "--profile", str(a.profile), "--trace", c["trace_dir"],
            "--policy", c["policy"], "--home", c["home"],
            "--cache-bytes", str(c["cache_bytes"]), "--rate", str(c["rate_m"] * 1_000_000),
            "--run-id", c["cell"].replace("/", "__"), "--out-dir", str(out_dir)]


def cell_done(out_dir):
    """A cell is complete when its manifest says the self-check passed and no
    gate reads false (gates 1/8/9/11 may be null; ds 5.3)."""
    out_dir = pathlib.Path(out_dir)
    man, gates = out_dir / "manifest.json", out_dir / "raw/gates.json"
    if not man.exists() or not gates.exists():
        return False, None
    try:
        m = json.load(open(man))
        g = json.load(open(gates))
    except (OSError, ValueError):
        return False, None
    gate_map = {int(x["gate"]): x.get("pass") for x in g}
    ok = bool(m.get("selfcheck_pass")) and not any(v is False for v in gate_map.values())
    return ok, gate_map


def run_cell(a, c, run_dir):
    out_dir = run_dir / "cells" / c["cell"]
    rec = dict(c)
    rec.update(out_dir=str(out_dir), rc=None, seconds=None, peak_rss_kb=None,
               status="pending", gates={}, skipped=False)
    done, gate_map = cell_done(out_dir)
    if a.resume and done:
        rec.update(status="complete", rc=0, gates=gate_map, skipped=True)
        return rec
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)
    cmd = cell_cmd(a, c, out_dir)
    t0 = time.monotonic()
    log = open(out_dir / "runner.log", "w")
    log.write(" ".join(cmd) + "\n")
    log.flush()
    p = subprocess.Popen(cmd, cwd=REPO, stdout=log, stderr=subprocess.STDOUT)
    timed_out = False
    try:
        _pid, status, ru = wait4_with_timeout(p, a.timeout_s)
    except TimeoutError:
        p.kill()
        _pid, status, ru = os.wait4(p.pid, 0)
        timed_out = True
    log.close()
    rec["seconds"] = round(time.monotonic() - t0, 3)
    rec["peak_rss_kb"] = ru.ru_maxrss
    rec["rc"] = os.WEXITSTATUS(status) if os.WIFEXITED(status) else -os.WTERMSIG(status)
    done, gate_map = cell_done(out_dir)
    rec["gates"] = gate_map or {}
    if timed_out:
        rec["status"] = "timeout"
    elif rec["rc"] == 3:
        rec["status"] = "incomplete_cap"       # tl_sim: an operation cap fired (ds 5.1)
    elif rec["rc"] != 0:
        rec["status"] = "error"
    elif not done:
        rec["status"] = "gate_false"
    else:
        rec["status"] = "complete"
    return rec


def wait4_with_timeout(p, timeout_s):
    """os.wait4 (for ru_maxrss) with a timeout; raises TimeoutError."""
    deadline = time.monotonic() + timeout_s if timeout_s else None
    while True:
        pid, status, ru = os.wait4(p.pid, os.WNOHANG)
        if pid == p.pid:
            return pid, status, ru
        if deadline and time.monotonic() > deadline:
            raise TimeoutError
        time.sleep(0.2)


# ---------------------------------------------------------------- outputs --
def read_summary(out_dir, trace_id, c):
    """The headline row of one cell from its result.csv (socket=all, issue_drain)."""
    row = dict(trace_id=trace_id, cell=c["cell"], policy=c["policy"], home=c["home"],
               cache_bytes=c["cache_bytes"], rate_m=c["rate_m"])
    want = {(m, cls, unit): col for col, m, cls, unit in SUMMARY_METRICS}
    for col, _m, _c, _u in SUMMARY_METRICS:
        row[col] = ""
    path = pathlib.Path(out_dir) / "result.csv"
    if not path.exists():
        return row
    # engine-wide counts (issued, latency ...) sit at socket `na`; host
    # structure counts at `all`.  An empty cell means the run emitted no such
    # row (tl_stats writes host rows only for structures that were touched).
    for r in csv.DictReader(open(path, newline="")):
        if r["window"] != "issue_drain" or r["socket"] not in ("all", "na") or r["instance"] != "":
            continue
        col = want.get((r["metric"], r["txn_class"], r["unit"]))
        if col and (row[col] == "" or r["socket"] == "all"):
            row[col] = r["value"]
    return row


def append_matrix(matrix_path, out_dir, trace_id, first):
    path = pathlib.Path(out_dir) / "result.csv"
    if not path.exists():
        return 0
    n = 0
    with open(path, newline="") as f, open(matrix_path, "a", newline="") as out:
        rd = csv.reader(f)
        header = next(rd)
        w = csv.writer(out)
        if first:
            w.writerow(["trace_id"] + header)
        for r in rd:
            w.writerow([trace_id] + r)
            n += 1
    return n


# ------------------------------------------------------------------- main --
def parse_args(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--traces", nargs="*", default=None,
                    help="trace ids (under --traces-root) or directories; default: every eligible trace under the root")
    ap.add_argument("--traces-root", default=str(TRACES_DEFAULT))
    ap.add_argument("--policies", default=",".join(GRID["policies"]))
    ap.add_argument("--homes", default=",".join(GRID["homes"]))
    ap.add_argument("--caches", default=",".join(str(x) for x in GRID["caches"]), help="bytes, comma-separated")
    ap.add_argument("--rates", default=",".join(str(x) for x in GRID["rates_m"]), help="Maccess/s, comma-separated")
    ap.add_argument("--pilot", action="store_true", help="the two small traces on a 2x2 grid (ds 4.1: locate the informative rate range first)")
    ap.add_argument("--profile", default=str(PROFILES / "v1_ideal"))
    ap.add_argument("--bin", default=str(REPO / "bin/tl_sim"))
    ap.add_argument("--out-dir", default=str(REPO / "log/track_less_trace_sim"))
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--resume", default=None, metavar="RUN_DIR", help="continue an existing run: complete cells are kept")
    ap.add_argument("--workers", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    ap.add_argument("--timeout-s", type=float, default=0, help="per cell; 0 = none")
    ap.add_argument("--max-cells", type=int, default=0, help="stop after N cells (0 = all); for a quick look")
    ap.add_argument("--shuffle", type=int, default=None, metavar="SEED", help="randomise the run order (inputs unchanged)")
    ap.add_argument("--dry-run", action="store_true", help="print the grid and every command; run nothing")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args(argv)
    if a.pilot:
        a.traces = a.traces or PILOT["traces"]
        a.policies, a.homes = ",".join(PILOT["policies"]), ",".join(PILOT["homes"])
        a.caches, a.rates = ",".join(map(str, PILOT["caches"])), ",".join(map(str, PILOT["rates_m"]))
    a.grid = {"policies": a.policies.split(","), "homes": a.homes.split(","),
              "caches": [int(x) for x in a.caches.split(",")], "rates_m": [int(x) for x in a.rates.split(",")]}
    a.profile = pathlib.Path(a.profile)
    return a


def main(argv=None):
    a = parse_args(argv)
    os.chdir(REPO)
    if a.resume:
        run_dir = pathlib.Path(a.resume)
        run_id = run_dir.name
    else:
        run_id = a.run_id or ("matrix_" + datetime.datetime.now().strftime("%Y%m%d_%H%M"))
        run_dir = pathlib.Path(a.out_dir) / run_id
    traces_all = [trace_record(t) for t in find_traces(a.traces_root, a.traces)]
    traces = [t for t in traces_all if t["eligible"]]
    cells = enumerate_cells(traces, a.grid)
    # longest first, so the wide tail of small cells fills the workers at the end
    cells.sort(key=lambda c: -(c["records_mem"] or 0))
    if a.shuffle is not None:
        random.Random(a.shuffle).shuffle(cells)
    if a.max_cells:
        cells = cells[:a.max_cells]

    say = (lambda *x: None) if a.quiet else print
    say(f"run {run_id}: {len(traces)} trace(s), {len(cells)} cell(s), {a.workers} worker(s), profile {a.profile.name}")
    for t in traces_all:
        say(f"  trace {t['trace_id']:<36} mem={t['records_mem']}  {'ok' if t['eligible'] else 'SKIP: ' + t['why']}")
    if a.dry_run:
        for c in cells:
            say("  " + " ".join(cell_cmd(a, c, run_dir / "cells" / c["cell"])))
        return 0
    if not cells:
        print("run_matrix: no eligible cell", file=sys.stderr)
        return 1
    if not os.access(a.bin, os.X_OK):
        print(f"run_matrix: {a.bin} is not executable -- `make tl_sim` first", file=sys.stderr)
        return 1

    run_dir.mkdir(parents=True, exist_ok=True)
    start = datetime.datetime.now()
    manifest = {
        "schema_version": 1, "run_id": run_id, "argv": sys.argv[1:] if argv is None else argv,
        "git_sha": git_sha(), "hostname": platform.node(), "python": platform.python_version(),
        "design_spec": "doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md",
        "profile": str(a.profile),
        "profile_build_sha256": sha256(a.profile / "BUILD.txt"),
        "profile_kv_sha256": sha256(a.profile / "host_profile.kv"),
        "profile_modules_sha256": sha256(a.profile / "modules.csv"),
        "tl_sim_sha256": sha256(a.bin),
        "grid": a.grid, "traces": traces_all, "workers": a.workers, "timeout_s": a.timeout_s,
        "resume": bool(a.resume), "start": start.isoformat(), "cells": [],
        "dangerous_actions": "none: offline model runs only (ds section 9)",
    }
    lock = threading.Lock()
    records = []
    with ThreadPoolExecutor(max_workers=a.workers) as ex:
        futs = {ex.submit(run_cell, a, c, run_dir): c for c in cells}
        for i, fut in enumerate(as_completed(futs), 1):
            rec = fut.result()
            with lock:
                records.append(rec)
            say(f"  [{i}/{len(cells)}] {rec['status']:<14} {rec['cell']:<60} "
                f"{'' if rec['seconds'] is None else f'{rec['seconds']:7.1f} s'} "
                f"{'' if rec['peak_rss_kb'] is None else f'{rec['peak_rss_kb'] // 1024:5d} MB'}")

    records.sort(key=lambda r: r["cell"])
    matrix_path = run_dir / "matrix.csv"
    if matrix_path.exists():
        matrix_path.unlink()
    first = True
    n_rows = 0
    summary = []
    for rec in records:
        if rec["status"] == "complete":
            n = append_matrix(matrix_path, rec["out_dir"], rec["trace_id"], first)
            first = first and n == 0
            n_rows += n
            summary.append(read_summary(rec["out_dir"], rec["trace_id"], rec))
    with open(run_dir / "summary.csv", "w", newline="") as f:
        cols = ["trace_id", "cell", "policy", "home", "cache_bytes", "rate_m"] + [c for c, *_ in SUMMARY_METRICS]
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        for r in summary:
            w.writerow(r)
    with open(run_dir / "cells.csv", "w", newline="") as f:
        cols = ["cell", "trace_id", "policy", "home", "cache_bytes", "rate_m", "records_mem",
                "status", "rc", "seconds", "peak_rss_kb", "skipped", "out_dir"]
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        for r in records:
            w.writerow({k: r.get(k) for k in cols})
    with open(run_dir / "gates.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["cell"] + [f"gate{i}" for i in range(1, 12)])
        for r in records:
            g = r.get("gates") or {}
            w.writerow([r["cell"]] + [{True: "true", False: "false"}.get(g.get(i), "null") for i in range(1, 12)])

    # the flow table every cell ran: the first complete cell's raw/flows.json
    for rec in records:
        p = pathlib.Path(rec["out_dir"]) / "raw/flows.json"
        if p.exists():
            manifest["flows_json_sha256"] = sha256(p)
            break
    bad = [r for r in records if r["status"] != "complete"]
    end = datetime.datetime.now()
    manifest.update(cells=records, end=end.isoformat(), seconds=round((end - start).total_seconds(), 1),
                    n_cells=len(records), n_complete=len(records) - len(bad), n_not_complete=len(bad),
                    matrix_rows=n_rows)
    json.dump(manifest, open(run_dir / "manifest.json", "w"), indent=1)
    say(f"\n[done] {run_dir}: {len(records) - len(bad)}/{len(records)} cells complete, "
        f"{n_rows} matrix rows, {manifest['seconds']} s")
    for r in bad:
        say(f"  NOT complete: {r['cell']}  status={r['status']} rc={r['rc']}")
    return len(bad)


if __name__ == "__main__":
    sys.exit(main())
