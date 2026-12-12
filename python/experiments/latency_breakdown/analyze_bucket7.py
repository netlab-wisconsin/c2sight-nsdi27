#!/usr/bin/env python3
"""analyze_bucket7 — event-14 CXL link-delay analyzer.

Bucket 7 narrowed to event 14 only: measure the CXL.cache link round trip as a
`link + R-Tile` bundle, by cutting each caching device READ at its unified-trace
CLST install beat.

The cut (one 400 MHz clock frame, 2.5 ns/tick):
    REQ = t(CLST install beat) - t(TGEN issue)
    RET = t(TGEN complete)     - t(CLST install beat)
where the install beat is the DCOH state-commit `ip=I->{S,E,M} src=dev` that
lands strictly between the TGEN read issue and its complete. A read that
re-touches an already-resident line is a device self-hit: no state change, no
beat. Those are counted separately (`no_beat`), never folded in as REQ=0.

Bundle arithmetic (per corner, ns):
    bundle = REQ_med - T_dev_iss - host_service
`T_dev_iss` (device front-end, ~15 ns, T3) and `host_service` (home-side service
time, anchored by pure-host corners) are inputs. The promotion gate is that the
bundle agrees across two corners with very different host service (DRAM-source
vs SF-hit); RET must be near-equal on both (device-local return).

Usage:
    # per-corner REQ/RET table for a whole run dir (raw/<corner>/ or <corner>/):
    analyze_bucket7.py <run_dir> [--out <run_dir>/analysis/bucket7_link.csv]

    # bundle cross-validation with measured anchors:
    analyze_bucket7.py <run_dir> --bundle \
        --dram-corner S1.S0_I.CXL_R --dram-host-service 104 \
        --sfhit-corner S1.S1_S.CXL_R --sfhit-host-service 24 \
        --t-dev-iss 15

    # single trace (offline test bed):
    analyze_bucket7.py --trace log/hdm_trace_test/trace_HDM.S0_I.CXL_R.csv

Reuses python/lib/hdm_trace_lib.py (load_trace, device_op_windows).
"""
import argparse
import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "lib"))
from hdm_trace_lib import load_trace, device_op_windows  # noqa: E402

TICK_NS = 2.5            # 400 MHz shared FPGA timer
INSTALL_STATES = ("S", "E", "M")
DEFAULT_T_DEV_ISS = 15.0  # device front-end leg (T3), ns


# ---- primitives ----------------------------------------------------------

def parse_clst(detail):
    """Parse a CLST detail string 'ip=X->Y host=A->B src=Z'.
    Returns (ip_orig, ip_final, host_orig, host_final, src); missing -> None."""
    d = {}
    for tok in detail.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            d[k] = v
    ipo = ipf = ho = hf = None
    if "ip" in d and "->" in d["ip"]:
        ipo, ipf = d["ip"].split("->", 1)
    if "host" in d and "->" in d["host"]:
        ho, hf = d["host"].split("->", 1)
    return ipo, ipf, ho, hf, d.get("src")


def pctl(xs, q):
    """Linear-interpolated percentile q (0..100) of a list; None if empty."""
    if not xs:
        return None
    s = sorted(xs)
    if len(s) == 1:
        return float(s[0])
    pos = (q / 100.0) * (len(s) - 1)
    lo = int(pos)
    frac = pos - lo
    if lo + 1 >= len(s):
        return float(s[-1])
    return float(s[lo] + frac * (s[lo + 1] - s[lo]))


def is_install_beat(row):
    """True iff this CLST row is a device-sourced I->{S,E,M} install."""
    if row["source"] != "CLST":
        return False
    ipo, ipf, _, _, src = parse_clst(row["detail"])
    return src == "dev" and ipo == "I" and ipf in INSTALL_STATES


# ---- per-op chaining -----------------------------------------------------

def chain_device_reads(rows):
    """One dict per device READ op (TGEN issue dir=R -> complete):
        idx, issue_ts, complete_ts (cycles),
        beat_ts (cycles|None), install_class (final state|None), n_beats,
        req_ns (float|None), ret_ns (float|None), hint, addr.
    A read with no install beat (self-hit) has beat_ts/req_ns/ret_ns = None."""
    clst = sorted([r for r in rows if r["source"] == "CLST"], key=lambda r: r["ts"])
    clst_ts = [r["ts"] for r in clst]
    import bisect
    ops = []
    for w in device_op_windows(rows, slack=0):
        if w["dir"] != 0:          # reads only
            continue
        t0, t1 = w["t0"], w["t1"]  # issue ts, complete ts (cycles)
        lo = bisect.bisect_right(clst_ts, t0)
        hi = bisect.bisect_right(clst_ts, t1)
        installs = [clst[k] for k in range(lo, hi) if is_install_beat(clst[k])]
        op = dict(idx=w["idx"], issue_ts=t0, complete_ts=t1,
                  hint=w["hint"], addr=w["addr"], n_beats=len(installs),
                  beat_ts=None, install_class=None, req_ns=None, ret_ns=None)
        if installs:
            b = installs[0]        # first install = the state commit for this op
            op["beat_ts"] = b["ts"]
            op["install_class"] = parse_clst(b["detail"])[1]
            op["req_ns"] = (b["ts"] - t0) * TICK_NS
            op["ret_ns"] = (t1 - b["ts"]) * TICK_NS
        ops.append(op)
    return ops


def corner_report(trace_path):
    """REQ/RET stats for one corner's trace. Returns a dict of medians,
    p25/p75, counts, and the commit-lag proxy (RET, which bounds the beat->
    complete gap)."""
    rows = load_trace(trace_path)
    ops = chain_device_reads(rows)
    reqs = [o["req_ns"] for o in ops if o["req_ns"] is not None]
    rets = [o["ret_ns"] for o in ops if o["ret_ns"] is not None]
    n_total = len(ops)
    n_beat = len(reqs)
    return dict(
        trace=trace_path,
        n_total=n_total, n_beat=n_beat, n_nobeat=n_total - n_beat,
        req_med=pctl(reqs, 50), req_p25=pctl(reqs, 25), req_p75=pctl(reqs, 75),
        req_min=min(reqs) if reqs else None, req_max=max(reqs) if reqs else None,
        ret_med=pctl(rets, 50), ret_p25=pctl(rets, 25), ret_p75=pctl(rets, 75),
        ret_min=min(rets) if rets else None, ret_max=max(rets) if rets else None,
        install_classes="".join(sorted({o["install_class"] for o in ops
                                        if o["install_class"]})),
    )


def bundle(req_med, host_service, t_dev_iss=DEFAULT_T_DEV_ISS):
    """link+R-Tile round-trip bundle = REQ - T_dev_iss - host_service (ns)."""
    if req_med is None:
        return None
    return req_med - t_dev_iss - host_service


def read_timed_median(corner_dir):
    """Parse the timed-phase median_ns (1000+ samples, the robust latency) from
    a corner's result.rpt 'timed: samples=.. median_ns=X ..' line. None if absent."""
    rpt = os.path.join(corner_dir, "result.rpt")
    if not os.path.isfile(rpt):
        return None
    import re
    for ln in open(rpt, errors="replace"):
        if ln.startswith("timed:"):
            m = re.search(r"median_ns=([0-9.]+)", ln)
            if m:
                return float(m.group(1))
    return None


# ---- run-dir discovery ---------------------------------------------------

def find_corner_traces(run_dir):
    """Map corner-name -> trace path for every corner under a run dir.
    Handles raw/<corner>/trace_*.csv, <corner>/trace_*.csv, and flat
    <run>/trace_*.csv.

    The corner key is the CONTAINING DIRECTORY name when the trace lives in a
    per-corner subdir, because case_name() drops the read-hint suffix from the
    trace filename (trace_HDM.S1_E.CXL_R.csv is identical for -shared/-owned/-nc)
    while the directory name keeps it (HDM.S1_E.CXL_R-shared). Only the flat
    layout falls back to the filename."""
    out = {}
    # per-corner subdir layouts first (dir name is the more specific key)
    for pat in (os.path.join(run_dir, "raw", "*", "trace_*.csv"),
                os.path.join(run_dir, "*", "trace_*.csv")):
        for p in sorted(glob.glob(pat)):
            corner = os.path.basename(os.path.dirname(p))
            out.setdefault(corner, p)
    # flat layout: key by filename (no subdir to disambiguate)
    for p in sorted(glob.glob(os.path.join(run_dir, "trace_*.csv"))):
        corner = os.path.basename(p)[len("trace_"):-len(".csv")]
        out.setdefault(corner, p)
    return out


# ---- output --------------------------------------------------------------

_CSV_COLS = ["corner", "n_total", "n_beat", "n_nobeat",
             "req_med", "req_p25", "req_p75", "req_min", "req_max",
             "ret_med", "ret_p25", "ret_p75", "ret_min", "ret_max",
             "install_classes"]


def _fmt(v):
    if v is None:
        return ""
    if isinstance(v, float):
        return f"{v:.1f}"
    return str(v)


def write_csv(path, reports):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(",".join(_CSV_COLS) + "\n")
        for corner, rep in reports.items():
            row = [corner] + [_fmt(rep.get(c)) for c in _CSV_COLS[1:]]
            f.write(",".join(row) + "\n")
    return path


def print_corner_table(reports):
    print(f"{'corner':<28} {'nOP':>4} {'beat':>4} {'REQ_med':>8} "
          f"{'[p25,p75]':>14} {'RET_med':>8} {'[p25,p75]':>14} {'cls':>4}")
    for corner, r in reports.items():
        req_iqr = f"[{_fmt(r['req_p25'])},{_fmt(r['req_p75'])}]"
        ret_iqr = f"[{_fmt(r['ret_p25'])},{_fmt(r['ret_p75'])}]"
        print(f"{corner:<28} {r['n_total']:>4} {r['n_beat']:>4} "
              f"{_fmt(r['req_med']):>8} {req_iqr:>14} "
              f"{_fmt(r['ret_med']):>8} {ret_iqr:>14} {r['install_classes']:>4}")


def print_bundle(reports, a):
    """Two-corner bundle cross-validation summary."""
    print("\n=== event-14 link+R-Tile bundle (two-corner cross-validation) ===")
    print(f"T_dev_iss = {a.t_dev_iss:.1f} ns (T3)")
    rows = []
    for tag, corner, hs in (("DRAM ", a.dram_corner, a.dram_host_service),
                            ("SFhit", a.sfhit_corner, a.sfhit_host_service)):
        if not corner:
            continue
        rep = reports.get(corner)
        if not rep:
            print(f"  {tag}: corner {corner!r} not found in run dir "
                  f"(have: {', '.join(sorted(reports)[:6])}...)")
            continue
        if rep["req_med"] is None:
            print(f"  {tag} {corner}: no install beats (self-hit/no-alloc) — "
                  f"cannot cut REQ; pick a caching-read corner")
            continue
        b = bundle(rep["req_med"], hs, a.t_dev_iss)
        rows.append((tag, corner, rep, hs, b))
        print(f"  {tag} {corner:<24} REQ_med={_fmt(rep['req_med'])}  "
              f"host_service={hs:.1f}  RET_med={_fmt(rep['ret_med'])}  "
              f"=> bundle={_fmt(b)}")
    if len(rows) == 2:
        (_, _, rd, _, bd), (_, _, rs, _, bs) = rows
        d_bundle = abs(bd - bs)
        d_ret = abs(rd["ret_med"] - rs["ret_med"])
        d_req = rd["req_med"] - rs["req_med"]
        d_hs = rows[0][3] - rows[1][3]
        print("\n  ACCEPTANCE:")
        print(f"    RET spread |DRAM-SFhit| = {d_ret:.1f} ns "
              f"({'PASS <=5' if d_ret <= 5 else 'CHECK >5 (device-local return not constant)'})")
        print(f"    REQ delta (DRAM-SFhit)  = {d_req:.1f} ns vs host-service delta "
              f"{d_hs:.1f} ns ({'consistent' if abs(d_req - d_hs) <= 20 else 'CHECK gap'})")
        print(f"    bundle |DRAM-SFhit|     = {d_bundle:.1f} ns "
              f"({'PASS <=10 => bundle promoted' if d_bundle <= 10 else 'CHECK >10 (subtraction input suspect)'})")
        print(f"    bundle (mean of two)    = {(bd + bs) / 2:.1f} ns  "
              f"[compare T_upi 64; gross envelope 155]")


# ---- main ----------------------------------------------------------------

def print_link_isolation(run_dir, a):
    """Device-frame link isolation (host-anchor-free): the CXL.cache read round
    trip = (device read over the link) - (device self-hit, no link), matched on
    read type so all device-internal cost cancels. Timed medians (1000+ samples)."""
    def med(corner):
        return read_timed_median(os.path.join(run_dir, corner))
    print("\n=== event-14 CXL.cache link round trip (device-frame isolation) ===")
    dint = med(a.selfhit_corner)
    sfhit = med(a.sfhit_nc_corner) if a.sfhit_nc_corner else None
    dram = med(a.dram_nc_corner) if a.dram_nc_corner else None
    if dint is None:
        print(f"  self-hit corner {a.selfhit_corner!r}: no timed median found")
        return
    print(f"  D_int (self-hit HIT, NO link)  {a.selfhit_corner:<24} = {_fmt(dint)} ns")
    if sfhit is not None:
        print(f"  SF-hit -nc (miss, link+home)   {a.sfhit_nc_corner:<24} = {_fmt(sfhit)} ns  "
              f"=> UPPER BRACKET link+R-Tile+DCOH-miss+home-forward = {_fmt(sfhit - dint)} ns")
    if dram is not None:
        print(f"  DRAM -nc   (miss, link+home)   {a.dram_nc_corner:<24} = {_fmt(dram)} ns  "
              f"=> bracket link+R-Tile+DCOH-miss+home-DRAM = {_fmt(dram - dint)} ns")
    if sfhit is not None and dram is not None:
        print(f"  CLEAN (miss-vs-miss cancels): DRAM -nc - SF-hit -nc = {_fmt(dram - sfhit)} ns "
              f"= home DRAM-read vs sibling-forward (device-observed)")
    print("  NB: the D_int anchor is a device-cache HIT while SF-hit/DRAM are "
          "MISSES, so the\n      SF-hit-D_int is an UPPER BRACKET (device "
          "miss-handling leaks in), not a clean\n      isolation. Only "
          "DRAM-minus-SF-hit cancels cleanly. DRAM leg is page-noisy.\n      "
          "wire-vs-R-Tile split stays analyzer-blocked.")


def main():
    ap = argparse.ArgumentParser(description="Bucket 7 event-14 link-delay analyzer")
    ap.add_argument("run_dir", nargs="?", help="run dir with raw/<corner>/trace_*.csv")
    ap.add_argument("--trace", help="analyze a single trace_<corner>.csv instead")
    ap.add_argument("--out", help="CSV output path (default <run_dir>/analysis/bucket7_link.csv)")
    ap.add_argument("--bundle", action="store_true", help="run two-corner bundle cross-validation (host-anchor; see analysis)")
    ap.add_argument("--dram-corner", default="")
    ap.add_argument("--dram-host-service", type=float, default=0.0)
    ap.add_argument("--sfhit-corner", default="")
    ap.add_argument("--sfhit-host-service", type=float, default=0.0)
    ap.add_argument("--t-dev-iss", type=float, default=DEFAULT_T_DEV_ISS)
    ap.add_argument("--link", action="store_true", help="device-frame link isolation (host-anchor-free, recommended)")
    ap.add_argument("--selfhit-corner", default="S1.CXL_S.CXL_R-nc")
    ap.add_argument("--sfhit-nc-corner", default="S1.S1_S.CXL_R-nc")
    ap.add_argument("--dram-nc-corner", default="S1.S1_I.CXL_R-nc")
    a = ap.parse_args()

    if a.trace:
        rep = corner_report(a.trace)
        corner = os.path.basename(a.trace)[len("trace_"):-len(".csv")]
        print_corner_table({corner: rep})
        return

    if not a.run_dir:
        ap.error("need a run_dir or --trace")

    traces = find_corner_traces(a.run_dir)
    if not traces:
        ap.error(f"no trace_*.csv under {a.run_dir}")
    reports = {corner: corner_report(p) for corner, p in traces.items()}
    print_corner_table(reports)

    out = a.out or os.path.join(a.run_dir, "analysis", "bucket7_link.csv")
    write_csv(out, reports)
    print(f"\nwrote {out}")

    if a.link:
        print_link_isolation(a.run_dir, a)
    if a.bundle:
        print_bundle(reports, a)


if __name__ == "__main__":
    main()
