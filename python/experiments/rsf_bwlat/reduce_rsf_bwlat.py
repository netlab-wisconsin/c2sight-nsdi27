#!/usr/bin/env python3
"""
File: python/experiments/rsf_bwlat/reduce_rsf_bwlat.py
Author: Peichen Guo

The rsf_bwlat campaign's reducer.
Design spec (methodology authority, frozen schema in section 7.3):
    doc/specs/2026-09-05-rsf-bwlat-ds.zh.md

WHAT IT JOINS.  One run directory per (pressure_kind, probe_kind, cha_rel,
mem_kind, counter group); the rung is the pressure thread count N and the join
key is (pressure, probe, arm, mem_kind, N).  Every group contributes the two or
three columns only it can measure, and every figure is the MEDIAN over that
rung's repetitions.  The reader of a summary row must know WHICH line it is,
so the five key columns come first.

WHICH SOCKET IS WHICH.  The probe's `x_*` per-CHA block is the REQUESTER socket
(socket 1 for the LS read probe, socket 0 for the RS write probe) and `xh_*` is
the HOME socket (socket 1 for HDM, always).  `tor_inserts` / `tor_occupancy`
are socket-1 sums (the probe's historical spelling), `*_home` the home socket's,
and schema 11's `sock0_s*` / `sock1_s*` are the two sockets' sums of the
group's four slots -- the requester socket's IPQ lives there.

NO PANDAS, NO NUMPY (tests/unit/README.md).

Usage:
    reduce_rsf_bwlat.py --stamp 20260905_120000 --phase p0|p1|p2
"""

import argparse
import array
import csv
import glob
import json
import os
import re
import statistics as st
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))

PRESS_OF_DIR = {"rd": "rd_ls", "wb": "wr_rs", "st": "st_rs"}
GROUPS = ["occ", "torq_remote", "torq_wbq", "rs_ipq", "ingress", "tor_drd",
          "tor_cxl_ia"]

U = 2.3          # uncore GHz, MSR 0x620 = 0x17 -- counter ticks -> ns
LINE = 64.0
STALL_MULT = 3.0

# The frozen summary schema (ds section 7.3), then the appended columns.
COLS = ["pressure_kind", "probe_kind", "cha_rel", "mem_kind", "threads",
        "ach_total_gib_s", "ach_press_gib_s", "probe_gib_s",
        "mean", "p25", "p50", "p75", "p95", "stall_frac", "frame_ns",
        "t_rfo_mean", "t_rfo_p25", "t_rfo_p75", "t_wb_mean", "t_wb_p25", "t_wb_p75",
        "class_res", "class_ins_op", "witness_shared", "x_res", "x_ins_frac",
        "rrq_res", "wbq_res", "rrq_ins_op", "wbq_ins_op", "xr_ia_res",
        "ipq_per_op", "rs_ipq_res_ns", "snoops_sent_op", "dir_lk_op",
        "press_l3_miss_op", "press_miss_drd_op", "home_rrq_ins_op", "home_wbq_ins_op",
        "cas_rd_op", "cas_wr_op", "cxl_acc_frac",
        "ncells", "nvalid", "nreval",
        # --- appended: the construction this line used
        "probe_cha", "probe_cha_home", "cha_y", "pool_windows", "pool_m",
        "ing_res", "rej_per_ins", "x_ing_res"]

GAP_COLS = ["pressure_kind", "probe_kind", "threads",
            "mean_same_hdm", "mean_diff_hdm", "gap_hdm",
            "mean_same_dram", "mean_diff_dram", "gap_dram",
            "gap_hdm_minus_dram"]


def f(r, k):
    v = r.get(k)
    try:
        return float(v) if v not in (None, "") else None
    except (TypeError, ValueError):
        return None


def med(v):
    return st.median(v) if v else None


def div(a, b):
    if a is None or b in (None, 0, 0.0):
        return None
    return a / b


def read_rows(path):
    p = os.path.join(path, "result.csv")
    if not os.path.exists(p):
        return []
    with open(p, newline="") as fh:
        return list(csv.DictReader(fh))


def read_manifest(path):
    p = os.path.join(path, "manifest.json")
    if not os.path.exists(p):
        return {}
    try:
        with open(p) as fh:
            return json.load(fh)
    except (ValueError, OSError):
        return {}


# ------------------------------------------------------------------ histogram
def load_hist(run, cell_tag, pass_name="co_run"):
    p = os.path.join(run, "raw_datadir", f"{cell_tag}.{pass_name}.hist.u32")
    if not os.path.exists(p):
        return None, 0
    a = array.array("I")
    try:
        with open(p, "rb") as fh:
            raw = fh.read()
        a.frombytes(raw[:len(raw) - (len(raw) % a.itemsize)])
    except (OSError, ValueError):
        return None, 0
    if sys.byteorder != "little":
        a.byteswap()
    if len(a) < 2:
        return None, 0
    return a[:-1], a[-1]


def hist_stall(counts, over, thr_ns):
    if counts is None:
        return None
    total = sum(counts) + over
    if total == 0:
        return None
    lo = int(thr_ns)
    slow = over + (sum(counts[lo:]) if lo < len(counts) else 0)
    return slow / total


_HIST_INDEX_CACHE = {}


def hist_index(run):
    if run in _HIST_INDEX_CACHE:
        return _HIST_INDEX_CACHE[run]
    out = {}
    p = os.path.join(run, "raw_datadir", "index.txt")
    if os.path.exists(p):
        pat = re.compile(r"name=(c\d+\.n(\d+)\.rep(\d+))\.co_run\.hist\b")
        try:
            with open(p) as fh:
                for line in fh:
                    m = pat.search(line)
                    if m:
                        out[(int(m.group(2)), int(m.group(3)))] = m.group(1)
        except OSError:
            pass
    _HIST_INDEX_CACHE[run] = out
    return out


# ------------------------------------------------------------------ helpers
def scale(r):
    po = f(r, "po_press_lines")
    pb = f(r, "pressure_completed_bytes")
    if not po or pb is None:
        return 0.0
    return (pb / LINE) / po


def xdiff(r, pfx, occ_slot, ins_slot):
    """CHA X's residency in TICKS: (occ_co - occ_po*s) / (ins_co - ins_po*s)."""
    co_o, po_o = r.get(f"{pfx}_{occ_slot}_co"), r.get(f"{pfx}_{occ_slot}_po")
    co_i, po_i = r.get(f"{pfx}_{ins_slot}_co"), r.get(f"{pfx}_{ins_slot}_po")
    if "" in (co_o, po_o, co_i, po_i) or None in (co_o, po_o, co_i, po_i):
        return None
    try:
        co_o, po_o, co_i, po_i = (float(co_o), float(po_o),
                                  float(co_i), float(po_i))
    except ValueError:
        return None
    s = scale(r)
    d_o = co_o - po_o * s
    d_i = co_i - po_i * s
    if d_i <= 0:
        return None
    return d_o / d_i


def xdiff_ins(r):
    co_i, po_i = r.get("x_s1_co"), r.get("x_s1_po")
    if co_i in (None, "") or po_i in (None, ""):
        return None
    try:
        return float(co_i) - float(po_i) * scale(r)
    except ValueError:
        return None


_FAILED = ("_fail;", "cov=", "recovery_open", "overlap=", "no_level_witness",
           "park_timeout", "probe_stop_timeout", "no_percha",
           "pacing_error", "over_delivery", "g_press active=",
           "no_solo_cas_witness", "no_victim_witness")


_REVAL_COV = 0.03
# class groups whose G-op gate only means something when the class is the
# probe's own opcode (ds section 5.2 rev 3)
_CLASS_OF_GROUP = {"tor_drd": "rd_ls", "tor_clflush": "wr_rs"}


def bins_tail_cov(run_dir, n, rep):
    """The pressure's per-bin bandwidth without bin 0 (the window's opening
    edge books the bytes completed across it), from the raw cell log."""
    for p in glob.glob(os.path.join(run_dir, "raw", f"cell.*.n{n}.rep{rep}.log")):
        with open(p) as fh:
            m = re.search(r"bins_gib_s: ([\d. ]+)", fh.read())
        if not m:
            continue
        b = [float(x) for x in m.group(1).split()]
        if len(b) > 2:
            t = b[1:]
            mu = sum(t) / len(t)
            if mu <= 0:
                return None
            return (sum((x - mu) ** 2 for x in t) / len(t)) ** 0.5 / mu
    return None


def usable(r, run_dir=None, group=None):
    """valid == 1, plus three DOCUMENTED re-judgements (each leaves its tag in
    r["_reval"]): reduce_selfload_ladder.py's retired solo-CAS write witness;
    ds section 5.2 rev 3's two -- a cell whose only complaint is the
    steadiness cov, when bins 1..N-1 of its raw bandwidth series are steady
    (bin 0 is the window's accounting transient), and a `g_op_fail` from a
    class group that counts the PRESSURE's opcode, not the probe's (the
    cross lines' `tor_drd` runs with the RS write probe)."""
    r["_reval"] = None
    if r.get("valid") == "1":
        return True
    n = r.get("notes") or ""
    hits = [m for m in _FAILED if m in n]
    if "probe_shallow cas_wr" in n and not hits:
        r["_reval"] = "solo_cas_wr"
        return True
    if hits == ["overlap="]:
        # ds rev 4: under the resident-store pressure one probe op takes tens
        # of microseconds, so the probe's warm-up touches eat a few percent
        # of the pressure window before its first timed sample; the samples
        # inside the window are unaffected.  Accept 0.90 <= overlap < 0.98
        # only in that regime (p50 >= 10 us).
        m = re.search(r"overlap=([\d.]+)", n)
        try:
            ov = float(m.group(1)); p50 = float(r.get("lat_p50_ns") or 0)
        except (AttributeError, ValueError):
            return False
        if ov >= 0.90 and p50 >= 10000.0:
            r["_reval"] = "overlap_slow_probe"
            return True
        return False
    if hits == ["cov="] and run_dir:
        c = bins_tail_cov(run_dir, r.get("press_threads_active"), r.get("rep"))
        if c is not None and c <= _REVAL_COV:
            r["_reval"] = "cov_firstbin"
            return True
    if hits == ["_fail;"] and re.findall(r"(\w+_fail);", n) == ["g_op_fail"] \
            and group in _CLASS_OF_GROUP:
        if _CLASS_OF_GROUP[group] != r.get("probe_kind"):
            r["_reval"] = "g_op_class_na"
            return True
        if r.get("pressure_kind") != r.get("probe_kind"):
            # the class is the probe's, the pressure is another opcode: the
            # probe divided by (pressure + probe) lines; re-divide by the
            # probe's lines alone -- class_ins_op * ach_total / probe_gib_s
            m = re.search(r"class_ins_op=([\d.]+)", n)
            try:
                f_probe = (float(m.group(1)) * float(r["achieved_total_gib_s"])
                           / float(r["probe_gib_s"]))
            except (AttributeError, KeyError, ValueError, ZeroDivisionError):
                return False
            if f_probe >= 0.9:
                r["_reval"] = "g_op_cross_divisor"
                return True
    return False


def line_key(r):
    """(pressure_kind, probe_kind, cha_rel, mem_kind) of one row, or None for
    a row that is not an rsf_bwlat row (schema < 11, or a different mode)."""
    pd = r.get("pressure_dir")
    pk = r.get("probe_kind")
    if r.get("ladder_mode") != "threads" or pd not in PRESS_OF_DIR:
        return None
    if pk not in ("rd_ls", "wr_rs", "st_rs"):
        return None
    return (PRESS_OF_DIR[pd], pk, r.get("cha_rel"), r.get("mem_kind"))


def run_dirs(root, stamp, phase):
    """Every run directory of this stamp and phase, with its group name."""
    tag = {"p0": "_p0_", "p1": "_", "p2": "_"}[phase]
    out = []
    for d in sorted(glob.glob(os.path.join(root, "log", "rsf_bwlat", f"*_{stamp}{tag}*"))):
        base = os.path.basename(d)
        if not os.path.isdir(d) or base.endswith("_runner") or base.endswith("_analysis"):
            continue
        if phase != "p0" and "_p0_" in base:
            continue
        group = base.split(f"_{stamp}{tag}", 1)[1]
        if group not in GROUPS:
            continue
        out.append((d, group))
    return out


def sock_slot(r, sock, slot):
    return f(r, f"sock{sock}_s{slot}")


# ------------------------------------------------------------------ the join
def collect(root, stamp, phase):
    """{(pressure, probe, arm, mem, N): {col: [values over reps and groups]}}"""
    acc = {}
    meta = {}
    for d, g in run_dirs(root, stamp, phase):
        rows = read_rows(d)
        if not rows:
            continue
        man = read_manifest(d)
        for r in rows:
            lk = line_key(r)
            if lk is None:
                continue
            n = f(r, "press_threads_active")
            if n is None:
                continue
            key = lk + (int(n),)
            e = acc.setdefault(key, {})
            m = meta.setdefault(lk, {})
            for mk in ("probe_cha", "probe_cha_home", "cha_y", "pool_windows",
                       "pool_m"):
                m.setdefault(mk, man.get(mk))
            if g == "occ":
                e.setdefault("ncells", []).append(1)
            if not usable(r, d, g):
                continue
            if g == "occ":
                e.setdefault("nvalid", []).append(1)
            if r.get("_reval"):
                e.setdefault("nreval", []).append(r["_reval"])

            pressure, probe, arm, mem = lk
            # --- the axes, from every group (they must agree; median them) --
            for key_, col in (("ach_total_gib_s", "achieved_total_gib_s"),
                              ("ach_press_gib_s", "achieved_bw_gib_s"),
                              ("probe_gib_s", "probe_gib_s"),
                              ("p25", "lat_p25_ns"), ("p50", "lat_p50_ns"),
                              ("p75", "lat_p75_ns"), ("p95", "lat_p95_ns"),
                              ("mean", "lat_mean_ns"),
                              ("frame_ns", "probe_frame_ns"),
                              ("t_rfo_mean", "t_rfo_mean_ns"),
                              ("t_rfo_p25", "t_rfo_p25_ns"),
                              ("t_rfo_p75", "t_rfo_p75_ns"),
                              ("t_wb_mean", "t_wb_mean_ns"),
                              ("t_wb_p25", "t_wb_p25_ns"),
                              ("t_wb_p75", "t_wb_p75_ns")):
                v = f(r, col)
                if v is not None:
                    e.setdefault(key_, []).append(v)

            pb = f(r, "pressure_completed_bytes")
            pl = f(r, "probe_lines")
            press_lines = (pb / LINE) if pb is not None else 0.0
            seed_lines = f(r, "press_seed_lines") or 0.0
            ops = press_lines + (pl or 0.0)

            # socket-1 sums (the probe's historical tor_* columns) and the home's
            ti, to = f(r, "tor_inserts"), f(r, "tor_occupancy")
            tih, toh = f(r, "tor_inserts_home"), f(r, "tor_occupancy_home")

            if g == "occ":
                rep = int(f(r, "rep") or 0)
                stem = hist_index(d).get((int(n), rep))
                if stem:
                    e.setdefault("hist_files", []).append((d, stem))
                # the RS write probe's own requester-side IA window (X' on
                # socket 0 is the `x_*` block when the probe is on socket 0)
                if probe == "wr_rs":
                    xr = xdiff(r, "x", "s0", "s1")
                    if xr is not None:
                        e.setdefault("xr_ia_res", []).append(xr / U)
                for key_, col in (("cas_rd_op", "imc_cas_rd"),
                                  ("cas_wr_op", "imc_cas_wr"),
                                  ("dir_lk_op", "m2m_dir_lookup")):
                    v = div(f(r, col), ops)
                    if v is not None:
                        e.setdefault(key_, []).append(v)
                # press_l3_miss_op: --press-set levels, slot 3 = L3_MISS, over
                # the pressure's own delivered lines (co_run window)
                if r.get("press_set") == "levels" and pressure == "rd_ls":
                    v = div(f(r, "press_c3"), press_lines)
                    if v is not None:
                        e.setdefault("press_l3_miss_op", []).append(v)
            elif g == "ingress":
                res = div(div(to, ti), U)
                if res is not None:
                    e.setdefault("ing_res", []).append(res)
                rej = div(f(r, "cha_ev2"), ti)
                if rej is not None:
                    e.setdefault("rej_per_ins", []).append(rej)
                xr = xdiff(r, "x", "s0", "s1")
                if xr is not None:
                    e.setdefault("x_ing_res", []).append(xr / U)
            elif g == "tor_drd":
                # the READ pressure's HDM reach witness: IA_MISS_DRD inserts on
                # socket 1 per delivered line (pressure + an LS read probe)
                if pressure == "rd_ls":
                    lines_tot = press_lines + ((pl or 0.0) if probe == "rd_ls" else 0.0)
                    v = div(ti, lines_tot)
                    if v is not None:
                        e.setdefault("press_miss_drd_op", []).append(v)
                # the LS read probe's class: IA_MISS_DRD on socket 1 (= home)
                if probe == "rd_ls":
                    res = div(div(to, ti), U)
                    if res is not None:
                        e.setdefault("class_res", []).append(res)
                    v = div(ti, ops)
                    if v is not None:
                        e.setdefault("class_ins_op", []).append(v)
                    xr = xdiff(r, "x", "s0", "s1")
                    if xr is not None:
                        e.setdefault("x_res", []).append(xr / U)
                    xi = xdiff_ins(r)
                    v = div(xi, f(r, "hist_samples"))
                    if v is not None:
                        e.setdefault("x_ins_frac", []).append(v)
            elif g == "torq_remote":
                rr = div(div(toh, tih), U)
                if rr is not None:
                    e.setdefault("rrq_res", []).append(rr)
                v = div(tih, ops)
                if v is not None:
                    e.setdefault("rrq_ins_op", []).append(v)
                # the RS write probe's class IS the home RRQ window
                if probe == "wr_rs":
                    if rr is not None:
                        e.setdefault("class_res", []).append(rr)
                    if v is not None:
                        e.setdefault("class_ins_op", []).append(v)
                    xh = xdiff(r, "xh", "s0", "s1")
                    if xh is not None:
                        e.setdefault("x_res", []).append(xh / U)
                # reach-wr witnesses (home sums): slot 1 RRQ ins, slot 3 WBQ ins
                if pressure in ("wr_rs", "st_rs"):
                    pw = (pl or 0.0) if probe == "wr_rs" else 0.0
                    v = div(tih, seed_lines + pw)
                    if v is not None:
                        e.setdefault("home_rrq_ins_op", []).append(v)
                    v = div(f(r, "cha_ev3_home"), press_lines + pw)
                    if v is not None:
                        e.setdefault("home_wbq_ins_op", []).append(v)
                # G-ipq: the requester socket's IPQ inserts = socket 0 slot 2
                v = div(sock_slot(r, 0, 2), press_lines)
                if v is not None:
                    e.setdefault("ipq_per_op", []).append(v)
            elif g == "torq_wbq":
                wb = div(div(toh, tih), U)
                if wb is not None:
                    e.setdefault("wbq_res", []).append(wb)
                v = div(tih, ops)
                if v is not None:
                    e.setdefault("wbq_ins_op", []).append(v)
                if pressure in ("wr_rs", "st_rs"):
                    pw = (pl or 0.0) if probe == "wr_rs" else 0.0
                    v = div(f(r, "cha_ev2_home"), seed_lines + pw)
                    if v is not None:
                        e.setdefault("home_rrq_ins_op", []).append(v)
                    v = div(tih, press_lines + pw)
                    if v is not None:
                        e.setdefault("home_wbq_ins_op", []).append(v)
                v = div(sock_slot(r, 0, 3), press_lines)
                if v is not None:
                    e.setdefault("ipq_per_op", []).append(v)
            elif g == "rs_ipq":
                v = div(sock_slot(r, 0, 1), press_lines)
                if v is not None:
                    e.setdefault("ipq_per_op", []).append(v)
                v = div(div(sock_slot(r, 0, 0), sock_slot(r, 0, 1)), U)
                if v is not None:
                    e.setdefault("rs_ipq_res_ns", []).append(v)
                v = div(sock_slot(r, 1, 3), ops)
                if v is not None:
                    e.setdefault("snoops_sent_op", []).append(v)
            elif g == "tor_cxl_ia":
                # slot 2 / slot 1 on the HOME socket (1): the A/B ratio
                v = div(sock_slot(r, 1, 2), sock_slot(r, 1, 1))
                if v is not None:
                    e.setdefault("cxl_acc_frac", []).append(v)
    return acc, meta


# ------------------------------------------------------------------ output
def reduce_all(root, stamp, phase, out_dir):
    acc, meta = collect(root, stamp, phase)
    rows = []
    lines = sorted({k[:4] for k in acc})
    for lk in lines:
        pressure, probe, arm, mem = lk
        rungs = sorted(n for k, n in ((k[:4], k[4]) for k in acc) if k == lk)
        base = med(acc.get(lk + (0,), {}).get("p50", []))
        thr = base * STALL_MULT if base else None
        for n in rungs:
            e = acc[lk + (n,)]
            sf = None
            if thr:
                fr = []
                for d, tag in e.get("hist_files", []):
                    c, ov = load_hist(d, tag)
                    v = hist_stall(c, ov, thr)
                    if v is not None:
                        fr.append(v)
                sf = med(fr)
            row = {"pressure_kind": pressure, "probe_kind": probe, "cha_rel": arm,
                   "mem_kind": mem, "threads": n, "stall_frac": sf,
                   "witness_shared": 1 if pressure == probe else 0,
                   "ncells": len(e.get("ncells", [])),
                   "nvalid": len(e.get("nvalid", [])),
                   "nreval": len(e.get("nreval", []))}
            for k in COLS:
                if k in row:
                    continue
                if k in ("probe_cha", "probe_cha_home", "cha_y", "pool_windows",
                         "pool_m"):
                    row[k] = meta.get(lk, {}).get(k)
                else:
                    row[k] = med(e.get(k, []))
            rows.append(row)
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "rsf_bwlat_summary.csv")
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({k: fmt(r.get(k)) for k in COLS})
    gpath = os.path.join(out_dir, "rsf_bwlat_gaps.csv")
    gaps = gap_table(rows)
    with open(gpath, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=GAP_COLS)
        w.writeheader()
        for r in gaps:
            w.writerow({k: fmt(r.get(k)) for k in GAP_COLS})
    return rows, gaps, path


def gap_table(rows):
    """same - diff per (pressure, probe, N), for HDM and the DRAM twin, and
    their difference (ds section 1 Q4).  Missing sides stay empty."""
    idx = {}
    for r in rows:
        idx[(r["pressure_kind"], r["probe_kind"], r["cha_rel"], r["mem_kind"],
             r["threads"])] = r.get("mean")
    keys = sorted({(r["pressure_kind"], r["probe_kind"], r["threads"]) for r in rows})
    out = []
    for pressure, probe, n in keys:
        def m(arm, mem):
            return idx.get((pressure, probe, arm, mem, n))
        sh, dh = m("same", "hdm"), m("diff", "hdm")
        sd, dd = m("same", "dram"), m("diff", "dram")
        gh = (sh - dh) if (sh is not None and dh is not None) else None
        gd = (sd - dd) if (sd is not None and dd is not None) else None
        out.append({"pressure_kind": pressure, "probe_kind": probe, "threads": n,
                    "mean_same_hdm": sh, "mean_diff_hdm": dh, "gap_hdm": gh,
                    "mean_same_dram": sd, "mean_diff_dram": dd, "gap_dram": gd,
                    "gap_hdm_minus_dram": (gh - gd) if (gh is not None and gd is not None) else None})
    return out


def fmt(v):
    if v is None:
        return ""
    if isinstance(v, float):
        return "%.4f" % v
    return v


def print_table(rows):
    hdr = ("press probe arm    mem   N   total   press    mean     p25     p50"
           "     p75  stall  class  x_frac  ipq   reach valid")
    print(hdr)
    print("-" * len(hdr))
    for r in rows:
        def g(k, w=7, p=1):
            v = r.get(k)
            return (("%*.*f" % (w, p, v)) if isinstance(v, float)
                    else " " * (w - 1) + "-")
        reach = r.get("press_miss_drd_op")
        if reach is None:
            reach = r.get("press_l3_miss_op")
        if reach is None:
            reach = r.get("home_rrq_ins_op")
        print("%-5s %-5s %-6s %-4s %2d %s %s %s %s %s %s %s %s %s %s %s %d/%d" % (
            r["pressure_kind"], r["probe_kind"], r["cha_rel"], r["mem_kind"],
            r["threads"], g("ach_total_gib_s"), g("ach_press_gib_s"),
            g("mean"), g("p25"), g("p50"), g("p75"),
            "%6.4f" % r["stall_frac"] if isinstance(r["stall_frac"], float) else "     -",
            g("class_res", 6, 0),
            "%7.3f" % r["x_ins_frac"] if isinstance(r["x_ins_frac"], float) else "      -",
            "%5.2f" % r["ipq_per_op"] if isinstance(r["ipq_per_op"], float) else "    -",
            "%5.3f" % reach if isinstance(reach, float) else "    -",
            r["nvalid"], r["ncells"]))


def phase0_report(rows):
    """ds section 4.3: the gate table the operator reads before phase 1."""
    print("\n=== phase 0 gates (ds section 4.3) ===")
    for r in rows:
        bits = [f"{r['pressure_kind']}/{r['probe_kind']}/{r['cha_rel']}/"
                f"{r['mem_kind']} N={r['threads']}",
                f"total={fmt(r['ach_total_gib_s']) or '-'} GiB/s",
                f"mean={fmt(r['mean']) or '-'} ns"]
        if r.get("press_miss_drd_op") is not None:
            bits.append(f"G-reach-rd(TOR)={fmt(r['press_miss_drd_op'])}")
        if r.get("press_l3_miss_op") is not None:
            bits.append(f"l3miss/line={fmt(r['press_l3_miss_op'])}(recorded)")
        if r.get("home_rrq_ins_op") is not None:
            bits.append(f"G-reach-wr rrq={fmt(r['home_rrq_ins_op'])} "
                        f"wbq={fmt(r['home_wbq_ins_op']) or '-'}")
        if r.get("ipq_per_op") is not None:
            bits.append(f"ipq/op={fmt(r['ipq_per_op'])}(recorded)")
        if r.get("cas_rd_op") is not None and r["mem_kind"] == "hdm":
            leak = (r["cas_rd_op"] or 0) + (r.get("cas_wr_op") or 0)
            bits.append(f"leak_raw={leak:.3f}(recorded)")
        if r.get("t_rfo_mean") is not None:
            bits.append(f"t_rfo={fmt(r['t_rfo_mean'])} t_wb={fmt(r['t_wb_mean'])}")
        if r.get("cxl_acc_frac") is not None:
            bits.append(f"cxl_acc_frac={fmt(r['cxl_acc_frac'])}")
        bits.append(f"X={r.get('probe_cha_home')} X'={r.get('probe_cha')} "
                    f"Y={r.get('cha_y')} m={r.get('pool_m')} "
                    f"valid={r['nvalid']}/{r['ncells']}")
        print("  " + "  ".join(bits))
    # the one-CHA ceiling against the spread control (ds section 4.3 item 5)
    top = {}
    for r in rows:
        if r["threads"] == 31 and r["mem_kind"] == "hdm" and r["ach_total_gib_s"]:
            top.setdefault(r["pressure_kind"], {})[r["cha_rel"]] = r["ach_total_gib_s"]
    for pressure, arms in sorted(top.items()):
        if "spread" in arms and "same" in arms:
            print(f"  one-CHA ceiling / spread ceiling ({pressure}): "
                  f"{arms['same'] / arms['spread']:.3f}"
                  f"  (same {arms['same']:.2f}, spread {arms['spread']:.2f} GiB/s)")
    # G-fence-wr's cross-kernel half: t_rfo against the LS read floor
    rd0 = [r["mean"] for r in rows if r["probe_kind"] == "rd_ls"
           and r["threads"] == 0 and r["mem_kind"] == "hdm" and r["mean"]]
    wr0 = [r["t_rfo_mean"] for r in rows if r["probe_kind"] == "wr_rs"
           and r["threads"] == 0 and r["mem_kind"] == "hdm" and r["t_rfo_mean"]]
    if rd0 and wr0:
        print(f"  G-fence-wr (cross): t_rfo parked {med(wr0):.1f} ns vs LS read "
              f"parked {med(rd0):.1f} ns -> "
              f"{'PASS' if med(wr0) >= med(rd0) else 'FAIL'}")


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[4])
    p.add_argument("--stamp", required=True)
    p.add_argument("--phase", required=True, choices=["p0", "p1", "p2"])
    p.add_argument("--root", default=REPO)
    p.add_argument("--out", default="")
    a = p.parse_args(argv)
    root = os.path.abspath(a.root)
    out = a.out or os.path.join(root, "log", "rsf_bwlat",
                                f"rsf_bwlat_{a.stamp}_{a.phase}_analysis")
    rows, gaps, path = reduce_all(root, a.stamp, a.phase, out)
    if not rows:
        print("REFUSED: no rsf_bwlat rows found -- nothing to reduce",
              file=sys.stderr)
        return 1
    print_table(rows)
    if a.phase == "p0":
        phase0_report(rows)
    print(f"\nwrote {path} ({len(rows)} rows) and rsf_bwlat_gaps.csv ({len(gaps)} rows)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
