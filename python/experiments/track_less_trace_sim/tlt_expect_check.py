#!/usr/bin/env python3
"""tlt_expect_check.py -- the pre-registered `expect` table against the captured
manifests, cell by cell, with NO silent skips.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md section 11.18.
Results doc:     doc/opened_issues/track_less_trace_sim/README.md section 8.1.

    python3 python/experiments/track_less_trace_sim/tlt_expect_check.py            # all ten
    python3 python/experiments/track_less_trace_sim/tlt_expect_check.py --date 20260908
    python3 python/experiments/track_less_trace_sim/tlt_expect_check.py --workload stream_iter_small

The rule this script exists for: an `expect` key the comparator does not
recognise is a FAILURE, not a skipped cell.  The first comparator of 2026-09-08
silently skipped `syscalls_addr_space` and reported a failing cell as passing
(sheet section 11.18).  `compare()` therefore has one branch per key and puts
anything else into `UNHANDLED`; a non-empty `UNHANDLED` makes the exit status
non-zero even when every handled cell passes.

Exit status: 0 = every cell of every row matches and UNHANDLED is empty;
1 = at least one cell misses (or a manifest is missing); 2 = UNHANDLED is
non-empty.  A miss is REPORTED here, never fixed: `expect` is frozen (see
tlt_workloads.py), and each miss is written up in the results doc by hand.

No hardware, no root, standard library only.
"""
import argparse
import glob
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tlt_workloads import TLT_ROOT, WORKLOADS  # noqa: E402

TRACES = TLT_ROOT + "/traces"

# The address-space syscalls the `syscalls_addr_space` expectation is about
# (sheet section 0.4 SYS_ADDR_SPACE, narrowed to the two section 0.9 names).
SYS_MMAP, SYS_MUNMAP = 9, 11


def compare(expect, manifest):
    """Return (cells, unhandled).

    cells: list of dicts {key, expected, got, pass} -- one per `expect` key
    the comparator knows.  unhandled: the `expect` keys it does not know.  The
    caller must treat a non-empty `unhandled` as a failure.
    """
    cells, unhandled = [], []
    rec = manifest["records"]
    ops = manifest["op_counts"]
    hist = manifest["size_hist"]
    ss = manifest["stats_summary"]
    census = manifest["census"]
    sc = {int(k): int(v) for k, v in census["syscalls_in_roi"].items()}
    gates = manifest["gates"]
    for key, exp in expect.items():
        if key == "records_mem":
            got, ok = rec["mem"], rec["mem"] == exp
        elif key == "op_r":
            got, ok = ops["R"], ops["R"] == exp
        elif key == "op_w":
            got, ok = ops["W"], ops["W"] == exp
        elif key.startswith("size_") and key[5:].isdigit():
            got = hist.get(key[5:], 0)
            ok = got == exp
        elif key == "unique_lines_64b":
            got, ok = ss["unique_lines_64b"], ss["unique_lines_64b"] == exp
        elif key == "footprint_bytes":
            got, ok = ss["footprint_bytes"], ss["footprint_bytes"] == exp
        elif key == "unsupported":
            got = census["unsupported_in_roi"]
            ok = (got > 0) if exp == "gt0" else (got == exp)
        elif key == "covers_max_cache":
            got = gates["G-T4"]["pass"]
            ok = got == exp
        elif key == "syscalls_only":
            got = sorted(sc)
            ok = set(got) <= set(exp)
        elif key == "syscalls_max":
            got = sum(sc.values())
            ok = got <= exp
        elif key == "syscalls_addr_space":
            got = {SYS_MMAP: sc.get(SYS_MMAP, 0), SYS_MUNMAP: sc.get(SYS_MUNMAP, 0)}
            if exp != "ge1":
                unhandled.append(f"{key}={exp!r}")
                continue
            ok = got[SYS_MMAP] >= 1 and got[SYS_MUNMAP] >= 1
        else:
            unhandled.append(key)
            continue
        cells.append(dict(key=key, expected=exp, got=got, **{"pass": bool(ok)}))
    return cells, unhandled


def find_manifest(workload_id, date):
    pat = f"{TRACES}/{workload_id}__{date or '*'}"
    dirs = sorted(glob.glob(pat))
    if not dirs:
        return None
    return dirs[-1] + "/trace_manifest.json"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--date", default=None, help="trace_id date suffix; default = newest per workload")
    ap.add_argument("--workload", action="append", default=None, help="restrict to these workload_ids")
    ap.add_argument("--json", default=None, help="also write the full table here")
    a = ap.parse_args(argv)

    rows = []
    n_cells = n_pass = n_miss = 0
    unhandled_all = []
    missing = []
    for wid, wl in WORKLOADS.items():
        if a.workload and wid not in a.workload:
            continue
        path = find_manifest(wid, a.date)
        if path is None or not os.path.exists(path):
            missing.append(wid)
            continue
        m = json.load(open(path))
        if m.get("expect") != wl["expect"]:
            # The manifest carries `expect` verbatim; a difference means the
            # frozen table was edited after the capture.  Report, do not pick one.
            print(f"WARNING {wid}: manifest expect != tlt_workloads.py expect "
                  f"(table edited after capture?)", file=sys.stderr)
        cells, unhandled = compare(wl["expect"], m)
        unhandled_all += [f"{wid}:{k}" for k in unhandled]
        for c in cells:
            n_cells += 1
            if c["pass"]:
                n_pass += 1
            else:
                n_miss += 1
                print(f"MISS {wid:22s} {c['key']:22s} expected={c['expected']!r} measured={c['got']!r}")
        rows.append(dict(workload_id=wid, manifest=path, cells=cells, unhandled=unhandled))

    for wid in missing:
        print(f"MISSING {wid}: no trace_manifest.json under {TRACES}/{wid}__{a.date or '*'}")
    print(f"rows={len(rows)} cells={n_cells} pass={n_pass} miss={n_miss} "
          f"missing_rows={len(missing)} UNHANDLED={unhandled_all}")
    if a.json:
        json.dump(dict(rows=rows, missing=missing, unhandled=unhandled_all,
                       cells=n_cells, passed=n_pass, missed=n_miss),
                  open(a.json, "w"), indent=1)
    if unhandled_all:
        return 2
    return 1 if (n_miss or missing) else 0


if __name__ == "__main__":
    sys.exit(main())
