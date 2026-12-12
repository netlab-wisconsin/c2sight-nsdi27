#!/usr/bin/env python3
"""reduce_llc -- llc_breakdown_counters: the H block (a breakdown_tor_residency
run) and the D block (an hdm_host_bias_breakdown_refresh run) ->
result_llc.csv (frozen, long), summary_llc.csv, report.txt.

Design: doc/specs/2026-09-11-llc-breakdown-counters-ds.zh.md
  s5.2 gates G-L0..G-L5 (G-L2 as amended, DA1/DA2), s8 the frozen schema.
Tables: llc_passes.py.

WHERE THE NUMBERS COME FROM
  H  result.rpt's single-CHA table, the `calib_S0` / `calib_S1` columns: the
     pinned CHA's WORK-IDLE per op, trimmed mean over the PMON reps, parsed
     by breakdown_tor_residency/reduce_v1.parse_rpt (imported, not copied).
     The rpt does not print raw single-CHA WORK / IDLE counts, so `work`,
     `idle`, `net` stay EMPTY on H rows -- "not recorded", never 0.
  D  the HDM refresh's own summary.csv: its count rows are already one
     signed WORK-null estimate per (cell, pass, socket, CHA, event) over five
     blocks, with a CI and its own `quotable`.  Nothing is re-derived here.

THE GATES
  G-L1  llc_wr_any = miss + m + es within 0.05/op, when those slots exist.
  G-L2  (DA1, DA2) the 8 host corners' PASS_E/F witnesses within 0.1/op of
        the 2026-09-03 run, and sf_e in [0.9, 1.1] on the M-holder's socket.
        Any failure voids the whole run.  Device corners are recorded only.
  G-L3  llc_vic_all <= 0.05/op per cell, when that slot exists.
  G-L4  a device H cell's LLC rows are quotable only under pmon_idle=matched.
  G-L5  an HDM row is quotable only on the LS (S1) socket.
  and the parent's G1 (TOR inserts/op in [0.9, 1.1]) through gate_ins.

stdlib only.
"""
import argparse
import csv
import importlib.util
import json
import pathlib
import statistics
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


LP = _load(HERE / "llc_passes.py", "llc_passes")
R1 = _load(REPO / "python/experiments/breakdown_tor_residency/reduce_v1.py",
           "reduce_v1_for_llc")
parse_rpt = R1.parse_rpt

SCHEMA = ("block,corner,figure,bar,path,requester,opcode,holder,home,rep,"
          "pass,slot,event,umask,xtra,sock,cha_index,"
          "work,idle,net,net_per_op,ops,pmon_idle,"
          "gate_ins,gate_sum_rule,gate_canary,gate_no_evict,quotable").split(",")
SUMMARY = ("block,corner,bar,figure,sock,n,net_per_op_median,net_per_op_min,"
           "net_per_op_max,quotable_n").split(",")


def _row(**kw):
    r = {k: "" for k in SCHEMA}
    r.update(kw)
    return r


# ---- H ---------------------------------------------------------------------------
def old_canary(old_dir):
    """(corner, figure, sock) -> median over the old run's reps."""
    acc = {}
    for rpt in sorted(pathlib.Path(old_dir).glob("raw/*/r*/result.rpt")):
        p = parse_rpt(rpt)
        for f in LP.CANARY_ENC:
            if f in p["figs"]:
                for s in ("s0", "s1"):
                    acc.setdefault((rpt.parent.parent.name, f, s), []).append(
                        p["figs"][f][s][0])
    return {k: statistics.median(v) for k, v in acc.items()}


def reduce_h(hdir):
    hdir = pathlib.Path(hdir)
    meta = {}
    if (hdir / "result.csv").exists():
        for r in csv.DictReader(open(hdir / "result.csv", newline="")):
            meta[(r["corner"], str(r["rep"]))] = r
    table = LP.h_slots()
    rows, missing = [], []
    for rpt in sorted(hdir.glob("raw/*/r*/result.rpt")):
        corner, rep = rpt.parent.parent.name, rpt.parent.name.lstrip("r")
        p = parse_rpt(rpt)
        m = meta.get((corner, rep), {})
        for fig, (pname, i, ev, um, x) in table.items():
            if fig not in p["figs"]:
                missing.append("%s r%s %s" % (corner, rep, fig))
                continue
            for s in ("s0", "s1"):
                rows.append(_row(
                    block="H", corner=corner, figure=fig, bar=m.get("bar", ""),
                    path=m.get("path", ""), requester=m.get("requester", ""),
                    opcode=m.get("opcode", ""), holder=m.get("holder", ""),
                    home=m.get("home", ""), rep=rep, **{"pass": pname},
                    slot=i, event="0x%02x" % ev, umask="0x%02x" % um,
                    xtra="0x%x" % x, sock=s.upper(), cha_index=p["home_cha"],
                    net_per_op=p["figs"][fig][s][0], ops=p["bucket_n"],
                    pmon_idle=p["pmon_idle"] if p["done"] else "not_done",
                    gate_ins=m.get("gate_ins_req", "")))
    return rows, missing


def gate_h(rows, old, corners=None):
    """Fill gate_sum_rule / gate_canary / gate_no_evict / quotable in place.
    Returns (run_void, canary table).  @corners: the host corners G-L2 judges;
    None = all eight (DA1).  H63's pilot runs two of them and passes those."""
    by = {}
    for r in rows:
        by[(r["corner"], r["rep"], r["sock"], r["figure"])] = r
    cells = sorted({(r["corner"], r["rep"], r["sock"]) for r in rows})
    have = {r["figure"] for r in rows}
    # G-L1
    if all(s in have for s in LP.G1_SLOTS):
        for c in cells:
            vs = [by.get(c + (s,)) for s in LP.G1_SLOTS]
            if any(v is None for v in vs):
                continue
            a, mi, mm, es = (v["net_per_op"] for v in vs)
            st = "pass" if abs(a - (mi + mm + es)) <= LP.SUM_TOL else "fail"
            for v in vs:
                v["gate_sum_rule"] = st
    # G-L3
    if "llc_vic_all" in have:
        for c in cells:
            v = by.get(c + ("llc_vic_all",))
            if v is None:
                continue
            st = "pass" if v["net_per_op"] <= LP.NO_EVICT_MAX else "fail"
            for r in rows:
                if (r["corner"], r["rep"], r["sock"]) == c and \
                        r["figure"] not in LP.CANARY_ENC:
                    r["gate_no_evict"] = st
    # G-L2 (DA1, DA2)
    table, void = [], False
    for corner in (LP.HOST_CORNERS if corners is None else corners):
        ok = True
        for f in LP.CANARY_ENC:
            for s in ("s0", "s1"):
                new = [r["net_per_op"] for r in rows if r["corner"] == corner
                       and r["figure"] == f and r["sock"] == s.upper()]
                if not new or (corner, f, s) not in old:
                    ok = False
                    table.append((corner, f, s, None, old.get((corner, f, s)),
                                  "missing"))
                    continue
                n = statistics.median(new)
                good = abs(n - old[(corner, f, s)]) <= LP.CANARY_TOL
                ok = ok and good
                table.append((corner, f, s, n, old[(corner, f, s)],
                              "ok" if good else "FAIL"))
        hs = LP.SFE_HOLDER.get(corner)
        if hs:
            new = [r["net_per_op"] for r in rows if r["corner"] == corner
                   and r["figure"] == "sf_e" and r["sock"] == hs.upper()]
            n = statistics.median(new) if new else None
            good = n is not None and LP.SFE_LO <= n <= LP.SFE_HI
            ok = ok and good
            table.append((corner, "sf_e(holder)", hs, n, None,
                          "ok" if good else "FAIL"))
        for r in rows:
            if r["corner"] == corner:
                r["gate_canary"] = "pass" if ok else "fail"
        void = void or not ok
    for r in rows:
        if not r["gate_canary"]:
            r["gate_canary"] = "n/a"
        device = ".CXL_" in r["corner"]
        q = (not void and str(r["gate_ins"]) == "1"
             and r["gate_sum_rule"] != "fail" and r["gate_no_evict"] != "fail"
             and r["pmon_idle"] != "not_done"
             and (not device or r["pmon_idle"] == "matched"))      # G-L4
        r["quotable"] = int(q)
    return void, table


# ---- D ---------------------------------------------------------------------------
def reduce_d(ddir):
    ddir = pathlib.Path(ddir)
    table = LP.d_slots()
    names = {p for p, _ in LP.D_PASSES}
    hhb = _load(REPO / "python/experiments/hdm_host_bias_breakdown_refresh/"
                "reduce.py", "hhb_reduce_for_llc")
    bars = {case: bar for bar, case in hhb.PLOTTED}
    rows = []
    for phase in ("phaseB", "phaseC"):
        sp = ddir / phase / "summary.csv"
        if not sp.exists():
            continue
        mx = {}
        if (ddir / phase / "matrix.csv").exists():
            for r in csv.DictReader(open(ddir / phase / "matrix.csv", newline="")):
                mx[r["cell_id"]] = r
        for r in csv.DictReader(open(sp, newline="")):
            cls = r.get("class", r.get("class_", ""))
            if cls not in names or not r["metric"].startswith("cha."):
                continue
            slot = r["metric"].split(".", 1)[1]
            if slot not in table or not str(r["cha"]).lstrip("-").isdigit():
                continue
            pname, i, ev, um, x = table[slot]
            m = mx.get(r["cell_id"], {})
            quot = (str(r.get("quotable")) == "1" and r["socket"] == "S1")
            rows.append(_row(
                block="D", corner=r["case"], figure=slot,
                bar=bars.get(r["case"], ""), path="HDM",
                requester="CXL", opcode=m.get("op", r.get("op", "")),
                holder="%s_%s" % (m.get("holder_socket", ""),
                                  m.get("holder_state", "")),
                home=m.get("home", "HDM"), rep=phase, **{"pass": pname},
                slot=i, event="0x%02x" % ev, umask="0x%02x" % um,
                xtra="0x%x" % x, sock=r["socket"], cha_index=r["cha"],
                net_per_op=float(r["estimate"]), ops=r.get("n_completed", ""),
                pmon_idle="matched_null", gate_ins="",
                gate_canary="n/a", quotable=int(quot)))
    return rows


# ---- outputs -----------------------------------------------------------------------
def _summary(rows):
    acc = {}
    for r in rows:
        k = (r["block"], r["corner"], r["bar"], r["figure"], r["sock"])
        acc.setdefault(k, []).append(r)
    out = []
    for k, rs in sorted(acc.items()):
        v = [r["net_per_op"] for r in rs]
        out.append(dict(zip(SUMMARY, list(k) + [
            len(v), round(statistics.median(v), 4), round(min(v), 4),
            round(max(v), 4), sum(int(r["quotable"]) for r in rs)])))
    return out


def reduce(run_dir, old_dir=None, write=True):
    run_dir = pathlib.Path(run_dir)
    old_dir = pathlib.Path(old_dir or (REPO / LP.OLD_RUN))
    rows, missing, void, canary = [], [], False, []
    if (run_dir / "H").exists():
        h, missing = reduce_h(run_dir / "H")
        void, canary = gate_h(h, old_canary(old_dir))
        rows += h
    if (run_dir / "D").exists():
        rows += reduce_d(run_dir / "D")
    summ = _summary(rows)
    if write:
        with open(run_dir / "result_llc.csv", "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=SCHEMA)
            w.writeheader()
            w.writerows(rows)
        with open(run_dir / "summary_llc.csv", "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=SUMMARY)
            w.writeheader()
            w.writerows(summ)
        (run_dir / "report.txt").write_text(_report(rows, missing, void,
                                                    canary, summ))
    return dict(rows=len(rows), missing=missing, run_void=void,
                canary=canary, summary=summ)


def _report(rows, missing, void, canary, summ):
    L = ["llc_breakdown_counters -- report", ""]
    L.append("rows: %d (H %d, D %d); quotable: %d" % (
        len(rows), sum(r["block"] == "H" for r in rows),
        sum(r["block"] == "D" for r in rows),
        sum(int(r["quotable"]) for r in rows)))
    L.append("G-L2 (DA1/DA2): %s" % ("RUN VOID" if void else "pass"))
    for c in canary:
        L.append("  %-14s %-13s %s new=%s old=%s %s" % (
            c[0], c[1], c[2], "" if c[3] is None else "%.3f" % c[3],
            "" if c[4] is None else "%.3f" % c[4], c[5]))
    if missing:
        L.append("MISSING figures (the pass did not run): %d, first: %s" %
                 (len(missing), missing[0]))
    L += ["", "median net/op per (block, corner, figure, socket) -- "
          "quotable reps in the last column", ""]
    for s in summ:
        L.append("  %s %-24s %-10s %-20s %s %8s [%s, %s] q=%s/%s" % (
            s["block"], s["corner"], s["bar"][:10], s["figure"], s["sock"],
            s["net_per_op_median"], s["net_per_op_min"], s["net_per_op_max"],
            s["quotable_n"], s["n"]))
    return "\n".join(L) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--old-run", default=None)
    a = ap.parse_args(argv)
    s = reduce(a.run_dir, a.old_run)
    print(json.dumps({k: s[k] for k in ("rows", "run_void")}, indent=1))
    print("missing figures: %d" % len(s["missing"]))
    return 1 if s["run_void"] else 0


if __name__ == "__main__":
    sys.exit(main())
