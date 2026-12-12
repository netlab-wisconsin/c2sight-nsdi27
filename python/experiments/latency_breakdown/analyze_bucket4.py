#!/usr/bin/env python3
"""Bucket 4 — Device-internal DCOH. Promote events 18, 19; verdict 15, 16.

Reads <run_dir>/case_summary.csv (device-frame median ns) + clst_summary.csv
(boundary: control>0 = monitor live, h2d for self-held = 0) + pmon_summary.csv
(host-CHA boundary: ~0 on HDM self corners). Computes the FPGA-frame corner
subtractions from bucket4_implementation_plan.md and writes <run_dir>/analysis.md
+ <run_dir>/event_status.csv.

All differences are device-corner − device-corner (same FPGA frame); never mix
with a host-TSC number.
"""
import csv, os, sys

D_INT = 120.0   # ns, device-hit envelope (event 17, nailed)

C = {
    "f1": "HDM.CXL_I.CXL_R-shared",  # first-touch install
    "f0": "HDM.CXL_I.CXL_R-nc",      # first-touch no-install (base)
    "fE": "HDM.CXL_I.CXL_R-owned",   # install in E
    "hS": "HDM.CXL_S.CXL_R-nc",      # self-held S read
    "hE": "HDM.CXL_E.CXL_R-nc",      # self-held E read
    "hM": "HDM.CXL_M.CXL_R-nc",      # self-held M read
    "wE": "HDM.CXL_E.CXL_W-owned",   # self-held HDM write
    "wM": "HDM.CXL_M.CXL_W-owned",   # self-held HDM write
    "d1": "S1.CXL_I.CXL_R-shared",   # DRAM install (= T_fill + T_dir)
    "d0": "S1.CXL_I.CXL_R-nc",       # DRAM no-install
}


def fnum(s):
    if s is None:
        return None
    s = str(s).strip()
    if not s or s in ("-", "nan"):
        return None
    s = s.split("[", 1)[0]
    try:
        return float(s)
    except ValueError:
        return None


def load(run_dir):
    lat, clst, pm = {}, {}, {}
    with open(os.path.join(run_dir, "case_summary.csv"), newline="") as f:
        for r in csv.DictReader(f):
            lat[r["case"]] = dict(med=fnum(r.get("median_ns")), rc=r.get("rc"),
                                  frame=r.get("timing_source"), mism=r.get("mismatches"))
    p = os.path.join(run_dir, "clst_summary.csv")
    if os.path.isfile(p):
        with open(p, newline="") as f:
            for r in csv.DictReader(f):
                clst[r["case"]] = r
    p = os.path.join(run_dir, "pmon_summary.csv")
    if os.path.isfile(p):
        with open(p, newline="") as f:
            for r in csv.DictReader(f):
                pm[r["case"]] = r
    return lat, clst, pm


def Lm(lat, k):
    return (lat.get(C[k]) or {}).get("med")


def sub(lat, a, b):
    x, y = Lm(lat, a), Lm(lat, b)
    return None if None in (x, y) else x - y


def fmt(x, nd=1):
    return "n/a" if x is None else f"{x:.{nd}f}"


def main():
    if len(sys.argv) != 2:
        print("usage: analyze_bucket4.py <run_dir>", file=sys.stderr); sys.exit(2)
    run = sys.argv[1].rstrip("/")
    lat, clst, pm = load(run)
    out = []; w = out.append
    w("# Bucket 4 — Device-internal DCOH: analysis\n")
    w(f"Run: `{run}` · device frame = FPGA PLD clock (see clock_state.txt)\n")

    # ---- corner table ----
    w("## Corners measured (FPGA frame)\n")
    w("| label | corner | median ns | rc | mism | clst h2d | clst control |")
    w("|---|---|---:|---:|---:|---:|---:|")
    for k in ("f1", "f0", "fE", "hS", "hE", "hM", "wE", "wM", "d1", "d0"):
        cn = C[k]; li = lat.get(cn, {}); cl = clst.get(cn, {})
        w(f"| {k} | `{cn}` | {fmt(Lm(lat,k))} | {li.get('rc','-')} | {li.get('mism','-')} | "
          f"{cl.get('h2d','-')} | {cl.get('control','-')} |")
    w("")

    rows = []

    # ---- Event 18: device HDM access ----
    w("## Event 18 — device HDM access\n")
    floor = Lm(lat, "hS")
    commitE = sub(lat, "wE", "hS")
    commitM = sub(lat, "wM", "hS")
    w(f"- self-read floor hS `{C['hS']}` = **{fmt(floor)} ns** (≈ D_int {D_INT}; device-local, no host trip)")
    w(f"- self-write commit wE−hS = **{fmt(commitE)} ns**, wM−hS = **{fmt(commitM)} ns** (HDM write-commit envelope)")
    rows.append(dict(event_id=18, event_name="device HDM access", old_status="In doubt",
                     new_status="Nailed(envelope)", delay_ns=f"read~{fmt(floor)}, commit~{fmt(commitE)}",
                     delay_kind="device-media envelope",
                     evidence=f"hS={fmt(floor)} wE={fmt(Lm(lat,'wE'))} wM={fmt(Lm(lat,'wM'))}",
                     blocking_gap="DCOH-internal split blocked", next_probe="—"))
    w("")

    # ---- Event 19: device allocate/fill (T_fill) ----
    w("## Event 19 — device allocate/fill (T_fill)\n")
    tfill = sub(lat, "f1", "f0")
    tfillE = sub(lat, "fE", "f0")
    dram_inst = sub(lat, "d1", "d0")
    tdir = (dram_inst - tfill) if None not in (dram_inst, tfill) else None
    w(f"- **T_fill = f1−f0 = {fmt(Lm(lat,'f1'))} − {fmt(Lm(lat,'f0'))} = {fmt(tfill)} ns** (HDM home, no T_dir)")
    w(f"- install in E: fE−f0 = {fmt(tfillE)} ns (stability across hint)")
    w(f"- DRAM install d1−d0 = {fmt(dram_inst)} ns = T_fill + T_dir  ⇒  **T_dir = {fmt(tdir)} ns** (host SF track-insert)")
    rows.append(dict(event_id=19, event_name="device allocate/fill", old_status="In doubt",
                     new_status="Nailed(envelope)", delay_ns=fmt(tfill), delay_kind="DCOH install (T_fill)",
                     evidence=f"f1−f0={fmt(tfill)}, fE−f0={fmt(tfillE)}, T_dir(d1−d0−tfill)={fmt(tdir)}",
                     blocking_gap="allocate/fill/grant internal split blocked (no DCOH taps); host-SF placement open",
                     next_probe="Task 5 --install-second-read; host-CHA sf_e on f1 (boundary)"))
    w("")

    # ---- Event 15: device dir lookup (reframed blocked) ----
    w("## Event 15 — device dir lookup (reframed: blocked)\n")
    vals = [Lm(lat, k) for k in ("hS", "hE", "hM") if Lm(lat, k) is not None]
    spread = (max(vals) - min(vals)) if len(vals) == 3 else None
    w(f"- self-held S/E/M (`-nc`) spread = max−min = **{fmt(spread)} ns**.")
    w("- A `-nc` read does NOT consult the device directory and a self-read has no cross-agent "
      "state to resolve, so a small spread means '`-nc` skipped the lookup', not 'free lookup'. "
      "**Verdict: blocked** — quote the D_int envelope; the lookup needs a cross-agent HDM "
      "access (inside H_hdm, black box).")
    rows.append(dict(event_id=15, event_name="device dir lookup", old_status="Not tested",
                     new_status="Blocked(envelope)", delay_ns=f"<= D_int {D_INT}", delay_kind="DCOH internal",
                     evidence=f"self-held S/E/M spread {fmt(spread)} ns; -nc does not probe lookup",
                     blocking_gap="DCOH internal; needs cross-agent access or device taps",
                     next_probe="cross-agent HDM access (composite) / RTL DCOH taps"))
    w("")

    # ---- Event 16: device dir update (reframed) ----
    w("## Event 16 — device dir update (reframed)\n")
    w("- A device self-install fills CACHE TAGS (= event 19 T_fill), it does NOT write the "
      "device directory; only a cross-agent access does. Device-side update is **blocked** "
      "(cross-agent HDM access is a black-box composite inside H_hdm).")
    w(f"- Host-side companion (measurable): T_dir = **{fmt(tdir)} ns** (DRAM diff-of-diffs), "
      "parallel-vs-sequential placement OPEN.")
    rows.append(dict(event_id=16, event_name="device dir update", old_status="Not tested",
                     new_status="Blocked(device)/envelope(host T_dir)", delay_ns=fmt(tdir),
                     delay_kind="host SF track-insert (T_dir)",
                     evidence=f"self-install = cache-tag fill (event 19); host T_dir={fmt(tdir)}",
                     blocking_gap="device DCOH update needs cross-agent access; T_dir placement open",
                     next_probe="host-CHA sf_e/dir_update on f1; cross-agent corner (composite)"))
    w("")

    # ---- boundary check ----
    w("## Boundary check (true device-only?)\n")
    w("Clean proof a self-held read resolved INSIDE the device (no host CXL.mem trip): "
      "(1) CLST control>0 (monitor live) AND test h2d=0 (no host->device snoop); "
      "(2) self-read latency ≈ D_int (120) — a host HDM resolve would be ~360+ ns. "
      "NOTE: host imc_reads here is AMBIENT — it scales with window duration, not the op "
      "(f0/f1 read ~1030 over their longer ~500us windows vs hS ~0 over ~120us); it is NOT a "
      "clean per-op signal without cha-bucket localization, and is not the boundary proof.")
    for k in ("hS", "hE", "hM", "wE", "wM", "f1", "f0"):
        cl = clst.get(C[k], {}); row = pm.get(C[k], {})
        w(f"- {k} `{C[k]}`: median={fmt(Lm(lat,k))}ns  clst h2d={cl.get('h2d','-')} "
          f"control={cl.get('control','-')}  | host imc_reads={fmt(fnum(row.get('imc_reads')),2)} (ambient)")
    w("")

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
