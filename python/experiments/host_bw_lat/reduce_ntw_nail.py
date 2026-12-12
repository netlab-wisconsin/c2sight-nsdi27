#!/usr/bin/env python3
"""Reduce one ntw_nail campaign to per-op numbers and the ds's verdict bits.

Design spec (frozen summary schema in section 7): doc/specs/2026-09-05-ntw-nail-ds.zh.md
Results doc: doc/opened_issues/ntw_breakdown.md (section 9)

One row per cell.  Every `*_op` column is a raw counter delta over the co_run
window divided by `victim_samples`; `po_*_op` is the press_only window's CHA X
count over the same divisor -- an AMBIENT reference on a `none` cell and the
PEER'S OWN signature on a peer cell -- and is never subtracted (ds section 10
item 2).  Residencies are occupancy / inserts / 2.3 GHz (the pinned uncore).

    python3 reduce_ntw_nail.py --stamp <stamp>      # -> log/host_bw_lat/ntw_nail_<stamp>_analysis/
    python3 reduce_ntw_nail.py --selftest
"""
from __future__ import annotations

import argparse
import csv
import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
LOGDIR = os.path.join(REPO, "log", "host_bw_lat")
GHZ = 2.3

# ds section 7, in ITS order.  APPEND ONLY.
SCHEMA = ("arm,kernel,group,peer,cell_dir,rc,valid,samples,p25,p50,p75,p95,mean,"
          "solo_p50,delta_p50,class_res_ns,class_ins_op,"
          "x_s0_op,x_s1_op,x_s2_op,x_s3_op,xh_s0_op,xh_s1_op,xh_s2_op,xh_s3_op,"
          "po_s0_op,po_s1_op,po_s2_op,po_s3_op,"
          "sock0_s0_op,sock0_s1_op,sock0_s2_op,sock0_s3_op,"
          "sock1_s0_op,sock1_s1_op,sock1_s2_op,sock1_s3_op,"
          "sock0_ipq_res_ns,sock1_ipq_res_ns,home_res_ns,home_ins_op,"
          "m2m_dir_lookup_op,m2m_dir_update_op,m2m_imc_rd_op,m2m_imc_wr_op,"
          "upi_r0_op,upi_r1_op,upi_h0_op,upi_h1_op,"
          "peer_cpu,peer_mode,peer_depth,peer_lines_co,peer_lines_po,peer_ratio_co,"
          "verdict,notes").split(",")

FROZEN_P50 = {("s1mem", "nt"): 145.5, ("s1mem", "rd"): 91.5, ("s1mem", "wb"): 93.5,
              ("s0mem", "nt"): 299.5, ("s0mem", "rd"): 154.5, ("s0mem", "wb"): 241.5}
CLASS_GROUPS = {"tor_drd", "tor_wcilf", "tor_clflush"}


def f(r, k, default=float("nan")):
    try:
        return float(r[k])
    except (KeyError, ValueError, TypeError):
        return default


def per_op(r, k, n):
    v = f(r, k)
    return v / n if v == v and n > 0 else float("nan")


def reduce_row(r, arm, mem, kernel, group, peer, cell_dir, rc):
    """One result.csv row (the N = 0 rung) -> one summary dict (ds s7)."""
    n = f(r, "victim_samples", 0.0)
    out = dict(arm=arm, kernel=kernel, group=group, peer=peer, cell_dir=cell_dir,
               rc=rc, valid=r.get("valid", ""), samples=int(n),
               p25=f(r, "lat_p25_ns"), p50=f(r, "lat_p50_ns"), p75=f(r, "lat_p75_ns"),
               p95=f(r, "lat_p95_ns"), mean=f(r, "lat_mean_ns"),
               solo_p50=f(r, "solo_before_p50_ns"), delta_p50=f(r, "delta_p50_ns"))
    ins = f(r, "tor_inserts", 0.0)
    occ = f(r, "tor_occupancy", 0.0)
    out["class_res_ns"] = occ / ins / GHZ if (group in CLASS_GROUPS and ins > 0) else float("nan")
    out["class_ins_op"] = ins / n if (group in CLASS_GROUPS and n > 0) else float("nan")
    for i in range(4):
        out[f"x_s{i}_op"] = per_op(r, f"x_s{i}_co", n)
        out[f"xh_s{i}_op"] = per_op(r, f"xh_s{i}_co", n)
        out[f"po_s{i}_op"] = per_op(r, f"x_s{i}_po", n)
        out[f"sock0_s{i}_op"] = per_op(r, f"sock0_s{i}", n)
        out[f"sock1_s{i}_op"] = per_op(r, f"sock1_s{i}", n)
    # rs_ipq: slot 0 = IPQ occupancy, slot 1 = IPQ inserts, per socket
    for s in ("sock0", "sock1"):
        o, i = f(r, f"{s}_s0", 0.0), f(r, f"{s}_s1", 0.0)
        out[f"{s}_ipq_res_ns"] = (o / i / GHZ) if (group == "rs_ipq" and i > 0) else float("nan")
    # the home CHA's queue pair (torq_remote = RRQ, torq_wbq = WBQ, class = its class)
    hi, ho = f(r, "tor_inserts_home", 0.0), f(r, "tor_occupancy_home", 0.0)
    home_groups = {"torq_remote", "torq_wbq"} | CLASS_GROUPS
    out["home_res_ns"] = ho / hi / GHZ if (group in home_groups and hi > 0) else float("nan")
    out["home_ins_op"] = hi / n if n > 0 else float("nan")
    for k in ("m2m_dir_lookup", "m2m_dir_update", "m2m_imc_rd", "m2m_imc_wr"):
        out[k + "_op"] = per_op(r, k, n)
    for k in ("upi_r0", "upi_r1", "upi_h0", "upi_h1"):
        out[k + "_op"] = per_op(r, k, n) if r.get("upi_set", "none") not in ("", "none") else float("nan")
    out["peer_cpu"] = r.get("peer_cpu", "")
    out["peer_mode"] = r.get("peer_mode", "none")
    out["peer_depth"] = r.get("peer_depth", "")
    out["peer_lines_co"] = int(f(r, "peer_lines_co", 0.0))
    out["peer_lines_po"] = int(f(r, "peer_lines_po", 0.0))
    out["peer_ratio_co"] = out["peer_lines_co"] / n if n > 0 else float("nan")
    out["verdict"] = ";".join(verdict(out, mem))
    out["notes"] = r.get("notes", "")[:200]
    return out


def verdict(o, mem):
    """The ds section 5 bits, as strings.  Informational, never a refusal."""
    v = []
    frozen = FROZEN_P50.get((mem, o["kernel"]))
    if frozen is not None and o["solo_p50"] == o["solo_p50"] and abs(o["solo_p50"] - frozen) > 2.0:
        v.append(f"solo_drift({o['solo_p50'] - frozen:+.1f})")
    if o["peer_mode"] in ("hold", "stale"):
        v.append("peer_cover" if o["peer_ratio_co"] >= 1.5 else "peer_cover_FAIL")
        ipq = o["sock0_ipq_res_ns"]
        if ipq == ipq:            # only the rs_ipq cells carry it
            if o["peer_mode"] == "hold":
                v.append("peer_hold_ok" if ipq >= 10.0 else "peer_hold_FAIL")
            else:
                v.append("peer_stale_ok" if ipq <= 5.0 else "peer_stale_FAIL")
    return v


def load_cell(d):
    """The N = 0 rung's rows of one cell directory's result.csv ([] if none)."""
    p = os.path.join(d, "result.csv")
    if not os.path.exists(p):
        return []
    return [r for r in csv.DictReader(open(p, newline=""))
            if f(r, "achieved_bw_gib_s", 1.0) == 0.0]


def runner_rcs(stamp):
    """{cell basename: rc} from the runner's cells.csv, {} if it is not there."""
    p = os.path.join(LOGDIR, f"ntw_nail_{stamp}_runner", "cells.csv")
    if not os.path.exists(p):
        return {}
    return {os.path.basename(r["dir"]): int(r["rc"]) for r in csv.DictReader(open(p))}


def parse_tag(tag):
    """'A_s1mem_nt_tor_wcilf_hold[_upi_flits]' -> (arm, mem, kernel, group, peer)."""
    parts = tag.split("_")
    arm, mem, kernel = parts[0], parts[1], parts[2]
    rest = parts[3:]
    if rest[-2:] == ["upi", "flits"]:
        rest = rest[:-2]
    if len(rest[-1]) > 1 and rest[-1][0] == "m" and rest[-1][1:].isdigit():
        rest = rest[:-1]                     # the L2-fit arms' `_m13` suffix
    peer = rest[-1]
    group = "_".join(rest[:-1])
    return arm, mem, kernel, group, peer


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--stamp")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest()
    if not a.stamp:
        ap.error("--stamp")
    root = os.path.join(LOGDIR, f"ntw_nail_{a.stamp}")
    cells = sorted(d for d in glob.glob(os.path.join(root, "*")) if os.path.isdir(d))
    out_dir = os.path.join(LOGDIR, f"ntw_nail_{a.stamp}_analysis")
    os.makedirs(out_dir, exist_ok=True)
    summary = []
    rcs = runner_rcs(a.stamp)
    for d in cells:
        arm, mem, kernel, group, peer = parse_tag(os.path.basename(d))
        rows = load_cell(d)
        rc = rcs.get(os.path.basename(d), 0)
        if not rows:
            summary.append(dict(arm=arm, kernel=kernel, group=group, peer=peer,
                                cell_dir=os.path.relpath(d, REPO), rc=-1))
            continue
        summary.append(reduce_row(rows[0], arm, mem, kernel, group, peer,
                                  os.path.relpath(d, REPO), rc))
    p = os.path.join(out_dir, "ntw_nail_summary.csv")
    with open(p, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=SCHEMA, extrasaction="ignore")
        w.writeheader()
        for s in summary:
            w.writerow({k: ("" if isinstance(s.get(k), float) and s[k] != s[k] else s.get(k, ""))
                        for k in SCHEMA})
    print(f"wrote {p} ({len(summary)} cells)")
    # the ds section 6 view: one line per cell, the numbers the predictions name
    print(f"{'cell':44s} {'p50':>6s} {'solo':>6s} {'dlt':>6s} {'clsR':>6s} {'homeR':>6s} "
          f"{'x_s0':>6s} {'x_s1':>6s} {'x_s2':>6s} {'x_s3':>6s} {'s0ipqR':>6s} {'ratio':>5s} verdict")
    for s in summary:
        if s.get("rc") == -1:
            print(f"{os.path.basename(s['cell_dir']):44s} (no result.csv)"); continue
        g = lambda k: ("" if s[k] != s[k] else f"{s[k]:6.1f}")
        ratio = s["peer_ratio_co"]
        ratio_s = "" if ratio != ratio else f"{ratio:5.2f}"
        print(f"{os.path.basename(s['cell_dir']):44s} {g('p50')} {g('solo_p50')} {g('delta_p50')} "
              f"{g('class_res_ns')} {g('home_res_ns')} {g('x_s0_op'):>6s} {g('x_s1_op'):>6s} "
              f"{g('x_s2_op'):>6s} {g('x_s3_op'):>6s} {g('sock0_ipq_res_ns')} "
              f"{ratio_s:>5s} {s['verdict']}")
    return 0


def selftest():
    def check(cond, msg):
        if not cond:
            print("SELFTEST FAIL:", msg); sys.exit(1)
    # a synthetic N = 0 row, the columns this reducer reads
    r = {"victim_samples": "1000000", "lat_p25_ns": "143.5", "lat_p50_ns": "146.5",
         "lat_p75_ns": "148.5", "lat_p95_ns": "152", "lat_mean_ns": "165",
         "solo_before_p50_ns": "145.5", "delta_p50_ns": "1.0", "valid": "1",
         "tor_inserts": "1000000", "tor_occupancy": str(125.0 * GHZ * 1000000),
         "tor_inserts_home": "1000000", "tor_occupancy_home": str(12.7 * GHZ * 1000000),
         "sock0_s0": str(1.8 * GHZ * 1036000), "sock0_s1": "1036000", "sock0_s2": "4590000",
         "sock0_s3": "196000", "sock1_s0": "0", "sock1_s1": "196000", "sock1_s2": "1210000",
         "sock1_s3": "1036000", "x_s0_co": "0", "x_s1_co": "1036000", "x_s2_co": "10", "x_s3_co": "20",
         "x_s0_po": "0", "x_s1_po": "25000", "x_s2_po": "0", "x_s3_po": "0",
         "xh_s0_co": "0", "xh_s1_co": "0", "xh_s2_co": "0", "xh_s3_co": "0",
         "m2m_dir_lookup": "34500", "m2m_dir_update": "6500", "m2m_imc_rd": "30000",
         "m2m_imc_wr": "1030000", "upi_set": "none", "peer_cpu": "4", "peer_mode": "hold",
         "peer_depth": "4", "peer_lines_co": "2000000", "peer_lines_po": "2100000", "notes": "n=0"}
    o = reduce_row(r, "A", "s1mem", "nt", "tor_wcilf", "hold", "d", 0)
    check(abs(o["class_res_ns"] - 125.0) < 1e-6, "class residency")
    check(abs(o["home_res_ns"] - 12.7) < 1e-6, "home residency")
    check(abs(o["m2m_dir_lookup_op"] - 0.0345) < 1e-9, "per-op division")
    check(abs(o["peer_ratio_co"] - 2.0) < 1e-9, "peer ratio")
    check("peer_cover" in o["verdict"] and "solo_drift" not in o["verdict"], "verdict bits")
    o2 = reduce_row(r, "A", "s1mem", "nt", "rs_ipq", "hold", "d", 0)
    check(abs(o2["sock0_ipq_res_ns"] - 1.8) < 1e-6, "ipq residency")
    check("peer_hold_FAIL" in o2["verdict"], "hold verdict on a 1.8 ns entry")
    r2 = dict(r, peer_mode="stale")
    o3 = reduce_row(r2, "A", "s1mem", "nt", "rs_ipq", "stale", "d", 0)
    check("peer_stale_ok" in o3["verdict"], "stale verdict")
    r3 = dict(r, solo_before_p50_ns="149.0", peer_mode="none")
    o4 = reduce_row(r3, "A", "s1mem", "nt", "snoop", "none", "d", 0)
    check("solo_drift(+3.5)" in o4["verdict"] and "peer" not in o4["verdict"], "drift verdict")
    check(parse_tag("A_s1mem_nt_tor_wcilf_hold") == ("A", "s1mem", "nt", "tor_wcilf", "hold"), "tag")
    check(parse_tag("C_s0mem_rd_occ_none_upi_flits") == ("C", "s0mem", "rd", "occ", "none"), "tag upi")
    check(parse_tag("B_s0mem_wb_torq_remote_hold") == ("B", "s0mem", "wb", "torq_remote", "hold"), "tag torq")
    check(parse_tag("D_s1mem_nt_rs_ipq_hold_m13") == ("D", "s1mem", "nt", "rs_ipq", "hold"), "tag m13")
    check(len(SCHEMA) == len(set(SCHEMA)), "schema unique")
    print("selftest OK: per-op division, residencies, verdict bits, tag parsing")
    return 0


if __name__ == "__main__":
    sys.exit(main())
