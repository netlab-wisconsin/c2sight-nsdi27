#!/usr/bin/env python3
"""E2 (work order 2026-09-02): reduce the four Path 4 decomposition passes.

Path 4 = S1 cores reading S0 DRAM.  Four runs, one CHA group each, same
targets/reps.  Produces one row per (target) with every segment of the
nested-window account, plus the directory witness that was folded in from
the cancelled E1.

Segments, outermost first:
  vc_perhop   victim core's own offcore window (issue -> data), ns per hop
  ing_res     REQUESTER CHA ingress residency (RxC.IRQ), before TOR alloc
  drd_res     REQUESTER CHA TOR residency, demand-read-miss class
  rrq_res     HOME CHA TOR residency, RRQ class (the remote request's entry)
  rpq_res_ns  HOME iMC read-pending-queue residency
Witnesses (per pressure op, 64 B):
  cas_rd_op / cas_wr_op / dir_lk_op / dir_up_op
"""
import csv, os, statistics as st, sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../.."))
STAMP = sys.argv[1] if len(sys.argv) > 1 else "20260902_e2b"
# Path 4 = "s0mem" (S1 cores, S0 memory); Path 2 = "s1mem" (both on S1).
# The same reduction serves both -- only the run prefix changes.
PREFIX = sys.argv[2] if len(sys.argv) > 2 else "s0mem"
GROUPS = ["occ", "tor_drd", "ingress", "torq_remote"]
RUNS = {g: f"log/host_bw_lat/decomp_{PREFIX}_{STAMP}_{g}" for g in GROUPS}
OUT = f"log/host_bw_lat/decomp_{PREFIX}_{STAMP}_analysis"

U = 2.3       # uncore GHz, MSR 0x620 = 0x1717 (pinned by the probe)
DCLK = 2.4    # iMC DCLK GHz, DDR5-4800 assumption (uncalibrated -- see README)
LINE = 64.0

def f(r, k):
    v = r.get(k)
    try:
        return float(v) if v not in (None, "") else None
    except ValueError:
        return None

acc, ncell, nbad = {}, 0, 0
for grp, d in RUNS.items():
    path = os.path.join(REPO, d, "result.csv")
    for r in csv.DictReader(open(path, newline="")):
        ncell += 1
        if r["valid"] != "1":
            nbad += 1
            continue
        tgt = float(r["target_bw_gib_s"])
        e = acc.setdefault(tgt, {})
        hops = f(r, "victim_hops_per_sample") * f(r, "victim_samples")
        ops = f(r, "pressure_completed_bytes") / LINE      # pressure ops only
        e.setdefault("ach_gib_s", []).append(f(r, "achieved_bw_gib_s"))
        e.setdefault("p50", []).append(f(r, "lat_p50_ns"))
        if f(r, "lat_mean_ns") is not None:      # None-safe, see wr reducer
            e.setdefault("mean", []).append(f(r, "lat_mean_ns"))
        e.setdefault("delta", []).append(f(r, "delta_p50_ns"))
        khz, vi, vo = f(r, "vcore_khz"), f(r, "vcore_offc_ins"), f(r, "vcore_offc_occ")
        if khz and vi and vo:
            e.setdefault("vc_res", []).append(vo / vi / (khz * 1e3) * 1e9)
            e.setdefault("vc_perhop", []).append(vo / hops / (khz * 1e3) * 1e9)
            e.setdefault("vc_inshop", []).append(vi / hops)
        # requester-side (socket 1) pair
        ti, to = f(r, "tor_inserts"), f(r, "tor_occupancy")
        key = {"occ": "ia_res", "tor_drd": "drd_res", "ingress": "ing_res",
               "torq_remote": "rrq_res_s1"}[grp]
        if ti and to:
            e.setdefault(key, []).append(to / ti / U)
        if grp == "ingress" and ti:
            e.setdefault("rej_per_ins", []).append(f(r, "cha_ev2") / ti)
        # home-side (socket 0) pair -- schema 6
        tih, toh = f(r, "tor_inserts_home"), f(r, "tor_occupancy_home")
        if grp == "torq_remote" and tih and toh:
            e.setdefault("rrq_res", []).append(toh / tih / U)
            if ops > 1e5:
                e.setdefault("rrq_ins_op", []).append(tih / ops)
                e.setdefault("ipq_ins_op", []).append(f(r, "cha_ev2_home") / ops)
                e.setdefault("wbq_ins_op", []).append(f(r, "cha_ev3_home") / ops)
        ri, ro = f(r, "rpq_inserts"), f(r, "rpq_occupancy")
        if ri and ro and ri > 1e6:
            e.setdefault("rpq_res_cyc", []).append(ro / ri)
        # witnesses: per pressure op
        if ops > 1e5:
            for col, name in (("imc_cas_rd", "cas_rd_op"), ("imc_cas_wr", "cas_wr_op"),
                              ("m2m_dir_lookup", "dir_lk_op"), ("m2m_dir_update", "dir_up_op"),
                              ("m2m_imc_rd", "m2m_rd_op"), ("m2m_imc_wr", "m2m_wr_op")):
                v = f(r, col)
                if v is not None:
                    e.setdefault(name, []).append(v / ops)

def m(e, k):
    v = e.get(k)
    return st.median(v) if v else None

COLS = ["target", "ach_gib_s", "p50", "delta", "vc_res", "vc_perhop", "vc_inshop",
        "ia_res", "drd_res", "ing_res", "rej_per_ins", "rrq_res", "rrq_res_s1",
        "rrq_ins_op", "ipq_ins_op", "wbq_ins_op",
        "rpq_res_cyc", "rpq_res_ns",
        "cas_rd_op", "cas_wr_op", "dir_lk_op", "dir_up_op", "m2m_rd_op", "m2m_wr_op",
        # appended 2026-09-04 (author): the probe's MEAN latency (lat_mean_ns,
        # medianed over reps like p50); the queue-bar knees tick reads it.
        "mean"]
os.makedirs(os.path.join(REPO, OUT), exist_ok=True)
w = csv.writer(open(os.path.join(REPO, OUT, "decomp_summary.csv"), "w", newline=""))
w.writerow(COLS)
print(f"cells={ncell} invalid={nbad}")
hdr = f"{'tgt':>6}{'ach':>7}{'p50':>8}{'delta':>8}{'vc/hop':>8}{'ins/hop':>8}" \
      f"{'TOR.IA':>8}{'TORdrd':>8}{'ingr':>7}{'rej/in':>7}{'RRQ.s0':>8}" \
      f"{'rrq/op':>7}{'rpq_ns':>7}{'casR/op':>8}{'casW/op':>8}{'dirLK':>7}{'dirUP':>7}"
print(hdr)
for tgt in sorted(acc, key=lambda t: t if t >= 0 else 1e9):
    e = acc[tgt]
    d = {c: m(e, c) for c in COLS}
    d["target"] = tgt
    rc = m(e, "rpq_res_cyc")
    d["rpq_res_ns"] = rc / DCLK if rc else None
    w.writerow(["" if d[c] is None else (f"{d[c]:.4f}" if isinstance(d[c], float) else d[c])
                for c in COLS])
    def s(k, fmt="{:>7.1f}", wd=7):
        v = d.get(k)
        return (" " * (wd - 1) + "-") if v is None else fmt.format(v)
    print(f"{tgt:>6.0f}{s('ach_gib_s')}{s('p50','{:>8.1f}',8)}{s('delta','{:>8.1f}',8)}"
          f"{s('vc_perhop','{:>8.1f}',8)}{s('vc_inshop','{:>8.2f}',8)}"
          f"{s('ia_res','{:>8.1f}',8)}{s('drd_res','{:>8.1f}',8)}{s('ing_res')}"
          f"{s('rej_per_ins','{:>7.2f}')}{s('rrq_res','{:>8.1f}',8)}"
          f"{s('rrq_ins_op','{:>7.2f}')}{s('rpq_res_ns')}"
          f"{s('cas_rd_op','{:>8.3f}',8)}{s('cas_wr_op','{:>8.3f}',8)}"
          f"{s('dir_lk_op','{:>7.3f}')}{s('dir_up_op','{:>7.3f}')}")
print(f"\nwrote {OUT}/decomp_summary.csv")
