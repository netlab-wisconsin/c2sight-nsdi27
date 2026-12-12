#!/usr/bin/env python3
"""expect_llc -- ds 2026-09-11-llc-breakdown-counters s7, checked row by row.

Reads <run>/summary_llc.csv (reduce_llc.py) and judges every expectation the
ds wrote in s7 before the H/D blocks ran:

  hold     the per-socket median over reps is inside the expectation's band
  outside  it is not -- the ds's "如果反了说明什么" column says how to read it
  missing  no measured median for that (block, corner, figure, socket)

"≈ 1" is [0.5, 1.5] and "≈ 0" is |x| <= 0.1 per op: the smoke's own `alive`
thresholds (llc_counter_smoke POS_LO / NEG_HI), not new numbers.  Rows the ds
marks **假设** (hypothesis) are kind "H" and are counted apart from the
pre-registered kind "E"; rows it marks "记录，不预测" are not in the table.

STRICT: a missing E row is a failure (exit 1), never a skip, and the output
says how many rows were checked.  Each row is judged on the median of ALL its
reps; the quotable count from the reducer is printed beside it, because a
device cell can be outside its band from noise alone (ds s11 DA1).

This transcription was written while the H block was running, after six rep-1
cells had been looked at in a sanity check.  The ds s7 prose, written before
the run, is the authority: every row below is one of its lines, and no socket
the prose does not name is given an expectation.

    python3 expect_llc.py log/llc_breakdown_counters/<run_id>
"""
import argparse
import csv
import pathlib
import sys

ONE = (0.5, 1.5)
ZERO = (-0.1, 0.1)
BAND = {"1": ONE, "0": ZERO}
REQ = ("llc_drd_any", "llc_rfo_any", "llc_wr_local", "llc_wr_manual_local")

HOST_R = ("S1.S1_M.S1_R", "S1.S0_I.S1_R", "S1.S0_M.S1_R", "S0.S0_I.S1_R")
HOST_W = ("S1.S1_M.S1_W", "S1.S0_I.S1_W", "S1.S0_M.S1_W", "S0.S0_I.S1_W")
DEV_OWN_R = ("S1.S1_M.CXL_R-owned", "S1.S0_M.CXL_R-owned",
             "S1.S0_I.CXL_R-owned", "S0.S0_I.CXL_R-owned")
DEV_OWN_W = ("S1.S1_M.CXL_W-owned", "S1.S0_M.CXL_W-owned",
             "S1.S0_I.CXL_W-owned", "S0.S0_I.CXL_W-owned")
DEV_SH = ("S1.S1_M.CXL_R-shared", "S1.S0_M.CXL_R-shared",
          "S1.S0_I.CXL_R-shared", "S0.S0_I.CXL_R-shared",
          "S1.S1_S.CXL_R-shared")                      # + twin 31
DEV_NC = ("S1.S1_M.CXL_W-nc", "S1.S0_M.CXL_W-nc",
          "S1.S0_I.CXL_W-nc", "S0.S0_I.CXL_W-nc")
DEV_NCP_LS = ("S1.S1_M.CXL_W-nc_push", "S1.S0_M.CXL_W-nc_push",
              "S1.S0_I.CXL_W-nc_push")
DEV_NCP_RS = ("S0.S0_I.CXL_W-nc_push",)
TWIN29 = ("S1.CXL_E.CXL_R-nc",)
HDM_HOLD = ("S0_I", "S1_E", "S1_M", "S1_S", "S0_E", "S0_M", "S0_S")
HDM_NCP = tuple("HDM.%s.CXL_W-nc_push" % h for h in HDM_HOLD)
HDM_NC = tuple("HDM.%s.CXL_W-nc" % h for h in HDM_HOLD)
BOTH = ("S0", "S1")

# (kind, block, corners, figures, sockets, want, ds s7 line)
EXPECT = (
    ("E", "H", HOST_R, ("llc_drd_any",), ("S1",), "1", "host read / drd: S1 ≈ 1"),
    ("E", "H", ("S0.S0_I.S1_R",), ("llc_drd_any",), ("S0",), "1",
     "host read / drd: P4 far home S0, decided by smoke W14"),
    ("E", "H", HOST_R, ("llc_rfo_any",), BOTH, "0", "host read / rfo ≈ 0"),
    ("E", "H", HOST_R, ("llc_wr_local", "llc_wr_manual_local"), BOTH, "0",
     "host read / wr_local, wr_manual ≈ 0"),
    ("E", "H", HOST_W, ("llc_rfo_any",), ("S1",), "1", "host write / rfo: S1 ≈ 1"),
    ("E", "H", ("S0.S0_I.S1_W",), ("llc_rfo_any",), ("S0",), "1",
     "host write / rfo: P4 S0 ≈ 1 (smoke W13)"),
    ("E", "H", HOST_W, ("llc_drd_any",), BOTH, "0", "host write / drd ≈ 0"),
    ("E", "H", HOST_W, ("llc_wr_local", "llc_wr_manual_local"), BOTH, "0",
     "host write / wr_local, wr_manual ≈ 0"),
    ("E", "H", DEV_OWN_R, ("llc_rfo_any",), ("S1",), "1", "device RdOwn / rfo: S1 ≈ 1"),
    ("E", "H", DEV_OWN_R, ("llc_wr_local", "llc_wr_manual_local"), BOTH, "0",
     "device RdOwn / wr_local, wr_manual ≈ 0"),
    ("E", "H", DEV_OWN_R, ("llc_drd_any",), BOTH, "0", "device RdOwn / drd ≈ 0"),
    ("H", "H", DEV_OWN_W, ("llc_rfo_any",), ("S1",), "1",
     "device RdOwnNoData / rfo: 假设 S1 ≈ 1"),
    ("H", "H", DEV_SH, ("llc_drd_any",), ("S1",), "1",
     "device RdShared (+ twin 31) / drd: 假设 S1 ≈ 1"),
    ("E", "H", DEV_NC, REQ, BOTH, "0", "device WOWrInvF / all four ≈ 0"),
    ("E", "H", DEV_NCP_LS, ("llc_wr_local", "llc_wr_manual_local"), ("S1",), "1",
     "device ItoMWr, LS home / wr_local, wr_manual: S1 ≈ 1"),
    ("H", "H", DEV_NCP_RS, ("llc_wr_manual_local",), ("S1",), "0",
     "device ItoMWr, RS home / wr_manual: 假设 S1 ≈ 0 (local home only)"),
    ("E", "H", TWIN29, REQ, BOTH, "0", "twin 29 HMC Lkup / all four ≈ 0"),
    ("E", "D", HDM_NCP, ("llc_wr_local",), ("S1",), "1", "HDM NCP / wr_local: S1 ≈ 1"),
    ("E", "D", HDM_NC, REQ, ("S1",), "0", "HDM NC W / all four ≈ 0"),
)


def rows():
    """The expectation table expanded to one row per (corner, figure, socket)."""
    out = []
    for kind, block, corners, figs, socks, want, ref in EXPECT:
        for c in corners:
            for f in figs:
                for s in socks:
                    out.append((kind, block, c, f, s, want, ref))
    return out


def check(summary_rows):
    """-> list of dict(kind, block, corner, figure, sock, want, median,
    quotable, n, verdict, ref)."""
    by = {}
    for r in summary_rows:
        by[(r["block"], r["corner"], r["figure"], r["sock"])] = r
    out = []
    for kind, block, c, f, s, want, ref in rows():
        m = by.get((block, c, f, s))
        if m is None:
            out.append(dict(kind=kind, block=block, corner=c, figure=f, sock=s,
                            want=want, median="", quotable="", n="",
                            verdict="missing", ref=ref))
            continue
        v = float(m["net_per_op_median"])
        lo, hi = BAND[want]
        out.append(dict(kind=kind, block=block, corner=c, figure=f, sock=s,
                        want=want, median=v, quotable=m["quotable_n"],
                        n=m["n"], verdict="hold" if lo <= v <= hi else "outside",
                        ref=ref))
    return out


FIELDS = ("kind,block,corner,figure,sock,want,median,quotable,n,verdict,"
          "ref").split(",")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    a = ap.parse_args(argv)
    run = pathlib.Path(a.run_dir)
    summ = list(csv.DictReader(open(run / "summary_llc.csv", newline="")))
    res = check(summ)
    out = run / "expect_check.csv"
    try:
        with open(out, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=FIELDS)
            w.writeheader()
            w.writerows(res)
    except PermissionError:
        out = None                          # a root-owned run dir: print only
    count = {}
    for r in res:
        count[(r["kind"], r["verdict"])] = count.get((r["kind"], r["verdict"]), 0) + 1
    print("expectation rows checked: %d (E %d, H %d)%s" % (
        len(res), sum(r["kind"] == "E" for r in res),
        sum(r["kind"] == "H" for r in res),
        "" if out is None else " -> %s" % out))
    for k in sorted(count):
        print("  %s %-8s %d" % (k[0], k[1], count[k]))
    for r in res:
        if r["verdict"] != "hold":
            print("  %s %s %-24s %-20s %s want≈%s got %s q=%s/%s  (%s)" % (
                r["verdict"].upper(), r["block"], r["corner"], r["figure"],
                r["sock"], r["want"],
                "" if r["median"] == "" else "%.3f" % r["median"],
                r["quotable"], r["n"], r["ref"]))
    return 1 if any(r["kind"] == "E" and r["verdict"] == "missing"
                    for r in res) else 0


if __name__ == "__main__":
    sys.exit(main())
