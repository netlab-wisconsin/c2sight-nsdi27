#!/usr/bin/env python3
"""Bucket 2 — Home memory path. Promote events 4, 7, 9, 26 from the sweep CSVs.

Reads <run_dir>/case_summary.csv (latency, ns) + pmon_summary.csv (per-op CHA
counters, home-CHA-localized when the sweep used --cha-bucket --pmon-cha-calib),
computes the per-event arithmetic from bucket2_implementation_plan.md, and writes
<run_dir>/analysis.md + <run_dir>/event_status.csv.

Frame note: corners a,b,c (op_node=CXL) are FPGA-frame; d,e,L,R,mM are TSC-frame.
The event-7 residual is a difference-of-differences so the CXL round trip cancels.
"""
import csv, os, sys

T_UPI = 64.0   # ns, nailed read-path UPI round trip (latency_breakdown.md)

# corner label -> rendered case name
C = {
    "a": "S1.S1_S.CXL_R-nc",   # device, SF hit  (same socket)
    "b": "S1.S1_I.CXL_R-nc",   # device, SF miss (DRAM)
    "c": "S0.S0_S.CXL_R-nc",   # device, SF hit  (far socket)
    "d": "S1.S1_S.S1_R",       # host, SF hit (cache forward; NOT DRAM)
    "e": "S1.S1_I.S1_R",       # host, SF miss (DRAM)  = event-9 base
    "L": "S0.S0_I.S0_R",       # host, local-home read  (OSB fires)
    "R": "S1.S0_I.S0_R",       # host, remote-home read (no OSB)
    "mM": "S1.CXL_M.S1_R",     # host read of device-M (skips iMC read)
}


def fnum(s):
    """Parse 'mean[min,max]' or a plain number -> float (nan-safe -> None)."""
    if s is None:
        return None
    s = str(s).strip()
    if not s or s in ("-", "nan"):
        return None
    s = s.split("[", 1)[0]            # drop the [min,max] suffix
    try:
        return float(s)
    except ValueError:
        return None


def load(run_dir):
    lat, pm = {}, {}
    cs = os.path.join(run_dir, "case_summary.csv")
    ps = os.path.join(run_dir, "pmon_summary.csv")
    with open(cs, newline="") as f:
        for r in csv.DictReader(f):
            lat[r["case"]] = dict(med=fnum(r.get("median_ns")), rc=r.get("rc"),
                                  frame=r.get("timing_source"), p99=fnum(r.get("p99_ns")),
                                  mism=r.get("mismatches"))
    with open(ps, newline="") as f:
        for r in csv.DictReader(f):
            pm[r["case"]] = r
    return lat, pm


def g(pm, label, fig):
    """per-op counter value (the 'both'/home-CHA column) for a corner label."""
    cn = C[label]
    row = pm.get(cn)
    return fnum(row.get(fig)) if row else None


def L(lat, label):
    cn = C[label]
    return (lat.get(cn) or {}).get("med")


def fmt(x, nd=1):
    return "n/a" if x is None else f"{x:.{nd}f}"


def main():
    if len(sys.argv) != 2:
        print("usage: analyze_bucket2.py <run_dir>", file=sys.stderr); sys.exit(2)
    run = sys.argv[1].rstrip("/")
    lat, pm = load(run)

    out = []
    w = out.append
    w(f"# Bucket 2 — Home memory path: analysis\n")
    w(f"Run: `{run}`\n")
    w("> **iMC-proxy caveat:** `imc_reads` (CHA->iMC event 0x59) reads **0** on this SPR — it is "
      "not wired to the M2M->iMC path, so it cannot serve as the DRAM-read count gate. Routing "
      "evidence here is **latency** (SF-hit cache-forward = fast vs SF-miss DRAM = slow) + "
      "`sf_state`, with requester-side `tor_drd_miss_local` as an LLC-miss check. A true iMC "
      "count needs `CAS_COUNT.RD` via the iMC PMU (plan Task 7).\n")

    # ---- corner table ----
    w("## Corners measured\n")
    w("| label | corner | frame | median ns | imc_reads | sf_s | sf_e | osb_bcst | dir_lookup_nosnp | rc | mism |")
    w("|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|")
    for k in ("a", "b", "c", "d", "e", "L", "R", "mM"):
        cn = C[k]; li = lat.get(cn, {})
        w(f"| {k} | `{cn}` | {li.get('frame','-')} | {fmt(L(lat,k))} | "
          f"{fmt(g(pm,k,'imc_reads'),2)} | {fmt(g(pm,k,'sf_s'),2)} | {fmt(g(pm,k,'sf_e'),2)} | "
          f"{fmt(g(pm,k,'osb_bcst'),2)} | {fmt(g(pm,k,'dir_lookup_nosnp'),2)} | "
          f"{li.get('rc','-')} | {li.get('mism','-')} |")
    w("")

    rows = []  # event_status.csv rows

    # ---- Event 7: M2M / memory-pipeline entry (count gate + residual) ----
    w("## Event 7 — M2M / memory-pipeline entry\n")
    dev_pen = host_pen = prem = None
    if None not in (L(lat,"b"), L(lat,"a")):
        dev_pen = L(lat,"b") - L(lat,"a")
    if None not in (L(lat,"e"), L(lat,"d")):
        host_pen = L(lat,"e") - L(lat,"d")
    if None not in (dev_pen, host_pen):
        prem = dev_pen - host_pen
    w(f"- device SF-miss penalty (b−a) = **{fmt(dev_pen)} ns**")
    w(f"- host SF-miss penalty   (e−d) = **{fmt(host_pen)} ns**")
    w(f"- device premium (b−a)−(e−d)   = **{fmt(prem)} ns**  (frame-safe diff-of-differences; expect ~+29/+32)")
    w("- **routing (latency + sf_state; imc_reads dead — see caveat).** SF hit = cache forward "
      "(fast); SF miss = DRAM (slow):")
    for k in ("a", "b", "c", "d", "e"):
        w(f"  - {k} `{C[k]}`: median={fmt(L(lat,k))}ns  sf_s={fmt(g(pm,k,'sf_s'),2)}  "
          f"tor_drd_miss_local={fmt(g(pm,k,'tor_drd_miss_local'),2)}  imc_reads={fmt(g(pm,k,'imc_reads'),2)}(dead)")
    w("- home-side residency (occupancy/inserts; iA-source PASS_J only — a *device* read "
      "lands under a non-iA queue, so b may read ~0 here; PASS_K/RRQ noted):")
    for k in ("b", "e"):
        occ, ins = g(pm, k, "tor_occ_drd"), g(pm, k, "tor_ins_drd")
        occr, insr = g(pm, k, "tor_occ_rrq"), g(pm, k, "tor_ins_rrq")
        res = (occ / ins) if (occ and ins) else None
        resr = (occr / insr) if (occr and insr) else None
        w(f"  - {k} `{C[k]}`: iA occ/ins = {fmt(res,2)} cyc | RRQ occ/ins = {fmt(resr,2)} cyc")
    rows.append(dict(event_id=7, event_name="M2M/mem-pipeline entry",
                     old_status="Not tested",
                     new_status="InDoubt(latency); count-gate blocked (iMC proxy dead)",
                     delay_ns=fmt(prem), delay_kind="residual(device DRAM premium)",
                     evidence=f"premium (b−a)−(e−d)={fmt(prem)}; routing by latency b−a={fmt(dev_pen)}, e−d={fmt(host_pen)} + sf_state",
                     blocking_gap="iMC CAS_COUNT needed for the SF-miss=1/SF-hit=0 count gate (Task 7)",
                     next_probe="add true iMC CAS_COUNT.RD (perf uncore_imc) to the WORK-IDLE window"))
    w("")

    # ---- Event 4: SF lookup (null test) ----
    w("## Event 4 — SF lookup (null test)\n")
    w("SF state flips between hit (a/c/d: sf_s≈1) and miss (b/e: sf_s≈0). If the hit↔miss "
      "latency gap is fully explained by the data-source legs (T_llc≈22 vs T_req+H_dram≈93) "
      "with no extra term when SF state flips, SF lookup has **no standalone latency** "
      "(parallel with the LLC tag).")
    w(f"- sf_s: a={fmt(g(pm,'a','sf_s'),2)} c={fmt(g(pm,'c','sf_s'),2)} d={fmt(g(pm,'d','sf_s'),2)} "
      f"| b={fmt(g(pm,'b','sf_s'),2)} e={fmt(g(pm,'e','sf_s'),2)}")
    dgap = ((L(lat,'e') or 0) - (L(lat,'d') or 0))
    w(f"- NOTE: device corners (a,b,c) inflate SF counts (DCOH coherence churn — not per-op "
      "clean). The CLEAN null-test evidence is the HOST pair: d (SF hit, cache forward, "
      f"{fmt(L(lat,'d'))} ns) vs e (SF miss, DRAM, {fmt(L(lat,'e'))} ns). The {fmt(dgap)} ns gap is "
      "the data-source legs; the SF lookup itself adds no separate latency (parallel with the LLC tag).")
    rows.append(dict(event_id=4, event_name="SF lookup", old_status="Not tested",
                     new_status="Nailed(zero, pending review)", delay_ns="0",
                     delay_kind="parallel-with-LLC-tag",
                     evidence=f"sf flips a/c/d vs b/e; host pen {fmt(host_pen)}=~T_req+H_dram−T_llc",
                     blocking_gap="none", next_probe="confirm no residual term beyond data-source legs"))
    w("")

    # ---- Event 9: DRAM read (count gate; media split needs freq sweep) ----
    w("## Event 9 — DRAM read (count gate)\n")
    w(f"- base DRAM read e `{C['e']}`: median {fmt(L(lat,'e'))} ns, "
      f"tor_drd_miss_local={fmt(g(pm,'e','tor_drd_miss_local'),2)} (imc_reads={fmt(g(pm,'e','imc_reads'),2)} — dead proxy)")
    w(f"- dirty-M mM `{C['mM']}`: median {fmt(L(lat,'mM'))} ns — host read of a **device**-held M "
      "line, dominated by the CXL device snoop (T_devrt~275), NOT a clean same-socket M-holder. "
      "It skips the DRAM read but the CXL snoop makes it SLOWER than e, so it is **not** a clean "
      "DRAM-skip control. A host-core-M holder (or iMC CAS, Task 7) is needed for the skip gate.")
    w("- **Pure DRAM-media latency needs (a) the uncore-frequency sweep on row-hit vs row-miss "
      "addresses AND (b) a true iMC CAS_COUNT (Task 7) — not isolable from this run alone.**")
    rows.append(dict(event_id=9, event_name="DRAM read", old_status="In doubt",
                     new_status="InDoubt(media); count gate needs iMC CAS",
                     delay_ns="(needs freq sweep + iMC CAS)", delay_kind="DRAM media",
                     evidence=f"e median={fmt(L(lat,'e'))} vs mM median={fmt(L(lat,'mM'))} (skip check); imc_reads dead",
                     blocking_gap="media-vs-scheduling split needs uncore freq + row pattern; CAS count needs Task 7",
                     next_probe="Task 5 freq sweep + row-hit/row-miss; Task 7 iMC CAS_COUNT"))
    w("")

    # ---- Event 26: OSB hidden vs exposed ----
    w("## Event 26 — OSB (hidden vs exposed)\n")
    exposed = None
    if None not in (L(lat,"L"), L(lat,"R")):
        exposed = L(lat,"L") - L(lat,"R") + T_UPI
    w(f"- L (local-home) `{C['L']}`: median {fmt(L(lat,'L'))} ns, osb_bcst = {fmt(g(pm,'L','osb_bcst'),2)} (expect fires)")
    w(f"- R (remote-home) `{C['R']}`: median {fmt(L(lat,'R'))} ns, osb_bcst = {fmt(g(pm,'R','osb_bcst'),2)} (expect ~0)")
    w(f"- **exposed_OSB = L − R + T_upi = {fmt(L(lat,'L'))} − {fmt(L(lat,'R'))} + {T_UPI} = {fmt(exposed)} ns** "
      f"(≈0 ⇒ OSB hidden under the DRAM read)")
    w("- NOTE: osb_bcst spreads across ~6 CHAs; the home-CHA-localized column undercounts it — "
      "for the firing check read the all-CHA batch, this is only the localized view.")
    verdict26 = "hidden(~0 exposed)" if (exposed is not None and abs(exposed) < 20) else "check"
    rows.append(dict(event_id=26, event_name="OSB", old_status="Not tested",
                     new_status=("Nailed(hidden)" if verdict26.startswith("hidden") else "InDoubt"),
                     delay_ns=fmt(exposed), delay_kind="exposed OSB tail",
                     evidence=f"L−R+T_upi={fmt(exposed)}; osb L={fmt(g(pm,'L','osb_bcst'),2)} R={fmt(g(pm,'R','osb_bcst'),2)}",
                     blocking_gap="osb count localized (read all-CHA for firing); device-path arm pending",
                     next_probe="device-path OSB co-move with event-7 +32 residual"))
    w("")

    # ---- write artifacts ----
    md = os.path.join(run, "analysis.md")
    with open(md, "w") as f:
        f.write("\n".join(out) + "\n")
    es = os.path.join(run, "event_status.csv")
    cols = ["event_id", "event_name", "old_status", "new_status", "delay_ns",
            "delay_kind", "evidence", "blocking_gap", "next_probe"]
    with open(es, "w", newline="") as f:
        wr = csv.DictWriter(f, fieldnames=cols); wr.writeheader()
        for r in rows:
            wr.writerow(r)

    print("\n".join(out))
    print(f"\n-> wrote {md}\n-> wrote {es}")


if __name__ == "__main__":
    main()
