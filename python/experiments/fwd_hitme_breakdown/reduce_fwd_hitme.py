#!/usr/bin/env python3
"""reduce_fwd_hitme.py — one run of fwd_hitme_breakdown -> result.csv, report.txt,
analysis/segments.csv.  Design: doc/specs/2026-08-28-fwd-hitme-breakdown-ds.zh.md
(§5 gates, §6 expectations E1-E5, §7 schema).  stdlib only.

Usage: reduce_fwd_hitme.py <run_dir>
"""
import csv, importlib.util, json, os, pathlib, re, statistics, sys

HERE = pathlib.Path(__file__).resolve().parent
CSL_PY = HERE.parent / "cacheline_latency"

def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m

_mbc = _load(CSL_PY / "merge_bucket_chart.py", "merge_bucket_chart")      # CAL, BANNER
_swp = _load(CSL_PY / "cacheline_state_lat_sweep.py", "csl_sweep")        # parse_pmon

# ds §7, frozen.  test_fwd_hitme.py pins this list against its own copy.
RESULT_COLS = ("run_id,rep,order_idx,corner,home,start_node,start_state,op_node,op,dev_hint,"
               "m_construct,seed_cpu_s0,seed_cpu_s1,op_cpu,cha_pin,bucket_n,tests,iters,samples,"
               "median_ns,p25_ns,p75_ns,min_ns,hot_floor_ns,timing_source,mismatches,"
               "bimodal,mode_lo_ns,mode_hi_ns,frac_lo,"
               "hitme_lookup,hitme_hit,dir_lookup_snp,dir_lookup_nosnp,osb_bcst,snoops_sent_all,"
               "req_rd_local,s0_tor_ipq,sf_h,dir_update,imc_reads,imc_writes,"
               "hitme_verdict,gate_bits,rc").split(",")

# gate bit positions, ds §5 (G1 = bit 0 ... G9 = bit 8)
G1, G2, G3, G4, G5, G6, G7, G8, G9 = (1 << i for i in range(9))

CALIB_FIGS = ("hitme_lookup", "hitme_hit", "dir_lookup_snp", "dir_lookup_nosnp", "osb_bcst",
              "snoops_sent_all", "req_rd_local", "sf_h", "dir_update")

# ── parsers ────────────────────────────────────────────────────────────────
def parse_rpt(text):
    d = {}
    m = re.search(r"^case:\s*(\S+)", text, re.M);                 d["corner"] = m.group(1) if m else ""
    m = re.search(r"start=\S+@\S+\(cpu(-?\d+)\) op=\S+@\S+\(cpu(-?\d+)\)", text)
    d["seed_cpu"] = int(m.group(1)) if m else -1; d["op_cpu"] = int(m.group(2)) if m else -1
    m = re.search(r"^tests=(\d+) iters=(\d+)", text, re.M)
    d["tests"] = int(m.group(1)) if m else 0; d["iters"] = int(m.group(2)) if m else 0
    m = re.search(r"^host-M construction: (\w+)", text, re.M);  d["m_construct"] = m.group(1) if m else "dram"
    m = re.search(r"^timed: samples=(\d+) median_ns=([\d.]+) min_ns=(\d+)", text, re.M)
    d["samples"] = int(m.group(1)) if m else 0
    d["median_ns"] = float(m.group(2)) if m else 0.0
    d["min_ns"] = int(m.group(3)) if m else 0
    m = re.search(r"^timed_hot_floor: samples=\d+ median_ns=(\d+)", text, re.M)
    d["hot_floor_ns"] = int(m.group(1)) if m else -1
    d["timing_source"] = "fpga" if re.search(r"op timing=fpga", text) else "tsc"
    return d

def parse_calib(text):
    """Per-op figures on the pinned CHA: the HOME socket's column for every
    figure, plus the S0 column of tor_ipq (the snoop landing on the holder's
    socket at the same index -- the PA->CHA hash is one function on both)."""
    d = {"cha_pin": -1, "home_sock": -1, "bucket_n": 0}
    m = _mbc.BANNER.search(text)
    if m: d["cha_pin"], d["home_sock"] = int(m.group(1)), int(m.group(2))
    m = re.search(r"cha-bucket: N=(\d+)", text)
    if m: d["bucket_n"] = int(m.group(1))
    for ln in text.splitlines():
        m = _mbc.CAL.match(ln)
        if not m: continue
        fig = m.group(1); s0 = float(m.group(3)); s1 = float(m.group(7))
        home = s1 if d["home_sock"] == 1 else s0
        if fig in CALIB_FIGS: d[fig] = home
        if fig == "tor_ipq": d["s0_tor_ipq"] = s0
    return d

def read_reports(rep_dir):
    """The binary writes ONE report file.  main.c opens <out-dir>/result.rpt and
    pmon_report_cha_noise() appends the single-CHA calib table to that same
    FILE*, so the timed block and the calib table are the same text -- there is
    no result_calib.rpt (the plan named one; the code never wrote it).  A
    separate file is still honoured if a future caller splits them."""
    rep_dir = pathlib.Path(rep_dir)
    main = (rep_dir / "result.rpt")
    main = main.read_text(errors="replace") if main.exists() else ""
    side = (rep_dir / "result_calib.rpt")
    return main, (side.read_text(errors="replace") if side.exists() else main)

def parse_markers(text, home_sock):
    """Socket-global M2M figures from the PMON stdout line, per op."""
    pm = _swp.parse_pmon(text); out = {"imc_reads": 0.0, "imc_writes": 0.0}
    n = float(pm.get("replay_samples", "0") or 0)
    if n <= 0: return out
    for k in out:
        v = pm.get(f"{k}_s{home_sock}", "0")
        out[k] = float(v.split("[")[0]) / n
    return out

def parse_latencies(path):
    ns, mism, by_test = [], 0, {}
    with open(path, newline="") as fh:
        for row in csv.DictReader(fh):
            st = row.get("status")
            if st == "valmismatch": mism += 1
            if st in ("ok", "dev", "valmismatch"):
                try: v = float(row["latency_ns"]); t = int(row["test_idx"])
                except (KeyError, ValueError): continue
                ns.append(v); by_test.setdefault(t, []).append(v)
    d = {"ns": ns, "mismatches": mism, "dcoh_drift": 0}
    if by_test:                                   # G8: first half of the tests vs second half
        ts = sorted(by_test); h = len(ts) // 2
        lo = [v for t in ts[:h] for v in by_test[t]]; hi = [v for t in ts[h:] for v in by_test[t]]
        if lo and hi and abs(statistics.median(hi) - statistics.median(lo)) > 10: d["dcoh_drift"] = 1
    return d

# ── statistics ─────────────────────────────────────────────────────────────
def pct(v, q):
    s = sorted(v); return s[min(len(s) - 1, int(q * (len(s) - 1)))]

def bimodal(ns, gap_ns=60, min_frac=0.10):
    """ds G6: two clusters > gap_ns apart, each >= min_frac of the samples.
    Split at the largest gap between consecutive sorted samples inside the
    p5-p95 body (the tails are TSC outliers, not a mode)."""
    out = {"bimodal": 0, "mode_lo_ns": 0.0, "mode_hi_ns": 0.0, "frac_lo": 1.0}
    if len(ns) < 20: return out
    s = sorted(ns); n = len(s); a, b = int(0.05 * n), int(0.95 * n)
    best_gap, best_i = 0.0, -1
    for i in range(a, b):
        g = s[i + 1] - s[i]
        if g > best_gap: best_gap, best_i = g, i
    if best_i < 0 or best_gap <= gap_ns: return out
    lo, hi = s[:best_i + 1], s[best_i + 1:]
    if len(lo) < min_frac * n or len(hi) < min_frac * n: return out
    out.update(bimodal=1, mode_lo_ns=statistics.median(lo), mode_hi_ns=statistics.median(hi),
               frac_lo=len(lo) / n)
    return out

# ── the regime label and the gates (ds §5) ─────────────────────────────────
def verdict(hit, dl_snp, dl_nosnp, lookup):
    if lookup < 0.9: return "ambiguous"
    if hit >= 0.9 and dl_snp + dl_nosnp <= 0.1: return "hit"
    if hit <= 0.1 and dl_snp >= 0.9: return "miss"
    return "ambiguous"

def gate_bits(row):
    g = 0
    if row["timing_source"] == "tsc" and not (0 <= row["hot_floor_ns"] <= 26): g |= G1
    if row["hitme_verdict"] == "ambiguous" and row["m_construct"] in ("dram", "fwd") \
            and row["corner"].startswith("S1.S0_M."): g |= G2
    if row["corner"].startswith("S1.S0_M.") and (row["snoops_sent_all"] < 0.9 or row["osb_bcst"] < 0.5): g |= G3
    if row["mismatches"] != 0: g |= G4
    if row["rc"] != 0 or row["samples"] != row["tests"] * row["iters"]: g |= G5
    # The two "did the op reach the home?" witnesses only mean what they say on
    # the bar corners, so they are scoped there -- MEASURED 2026-08-28, run
    # 20260828_0630.  req_rd_local is a WORK-IDLE net, and when the HOLDER sits
    # on the home socket the construction's own RFO lands on the same home CHA
    # in BOTH arms and cancels: S1.S1_M.S1_R reads 0.30/op, S1.S1_S.CXL_R-shared
    # 0.56, S1.S1_M.CXL_R-shared 0.47, against 1.00-1.02 on every S0-holder
    # corner.  S1.CXL_E.CXL_R-nc reads 0.68 for a different reason and the same
    # conclusion: it is a 120 ns device cache hit, built to measure the
    # device-internal endpoint, and it is not supposed to reach the home at all.
    # Gating those corners on "the home saw a read" disqualified every rep of
    # three twins and emptied analysis/segments.csv -- the twins' own medians
    # are 84/85/86, 310/310/310, 437/437/437 ns, i.e. the measurements the gate
    # was throwing away are the most repeatable in the run.
    if row["corner"].startswith("S1.S0_M.") and (row["req_rd_local"] < 0.9 or row["s0_tor_ipq"] < 0.9): g |= G5
    if row["bimodal"]: g |= G6
    if row["bucket_n"] < row["bucket_wanted"] or row["cha_pin"] < 0: g |= G7
    if row["dcoh_drift"]: g |= G8
    return g

# ── one run ────────────────────────────────────────────────────────────────
def build_rows(run_dir):
    run_dir = pathlib.Path(run_dir)
    man = json.loads((run_dir / "manifest.json").read_text()) if (run_dir / "manifest.json").exists() else {}
    order = man.get("order", {})            # {"r1": ["S1.S0_M.S1_R@dram", ...], ...}
    wanted = int(man.get("cha_bucket", 16)); rows = []
    for cell_dir in sorted((run_dir / "raw").glob("*@*")):
        key = cell_dir.name; corner, mc = key.split("@", 1)
        for rep_dir in sorted(cell_dir.glob("r*")):
            rep = int(rep_dir.name[1:])
            rpt, cal = read_reports(rep_dir)
            mk = (rep_dir / "markers.txt").read_text(errors="replace") if (rep_dir / "markers.txt").exists() else ""
            r = parse_rpt(rpt); c = parse_calib(cal)
            lat = parse_latencies(rep_dir / "latencies.csv") if (rep_dir / "latencies.csv").exists() else {"ns": [], "mismatches": 0, "dcoh_drift": 0}
            ns = lat["ns"]; bm = bimodal(ns)
            rc = int(man.get("rc", {}).get(key, {}).get(f"r{rep}", 0 if "DONE" in rpt else 1))
            row = dict(run_id=run_dir.name, rep=rep,
                       order_idx=order.get(f"r{rep}", []).index(key) if key in order.get(f"r{rep}", []) else -1,
                       corner=corner, home=corner.split(".")[0],
                       start_node=corner.split(".")[1].split("_")[0], start_state=corner.split(".")[1].split("_")[1],
                       op_node=corner.split(".")[2].split("_")[0], op=corner.split(".")[2].split("_")[1].split("-")[0],
                       dev_hint=corner.split("-")[1] if "-" in corner else "-",
                       m_construct=mc, seed_cpu_s0=man.get("cpu_s0", -1), seed_cpu_s1=man.get("cpu_s1", -1),
                       op_cpu=r["op_cpu"], cha_pin=c["cha_pin"], bucket_n=c["bucket_n"], bucket_wanted=wanted,
                       tests=r["tests"], iters=r["iters"], samples=len(ns) or r["samples"],
                       median_ns=statistics.median(ns) if ns else r["median_ns"],
                       p25_ns=pct(ns, 0.25) if ns else 0, p75_ns=pct(ns, 0.75) if ns else 0,
                       min_ns=min(ns) if ns else r["min_ns"], hot_floor_ns=r["hot_floor_ns"],
                       timing_source=r["timing_source"], mismatches=lat["mismatches"], dcoh_drift=lat["dcoh_drift"],
                       **bm)
            for f in CALIB_FIGS: row[f] = c.get(f, 0.0)
            row["s0_tor_ipq"] = c.get("s0_tor_ipq", 0.0)
            row.update(parse_markers(mk, c["home_sock"] if c["home_sock"] >= 0 else 1))
            row["hitme_verdict"] = verdict(row["hitme_hit"], row["dir_lookup_snp"], row["dir_lookup_nosnp"], row["hitme_lookup"])
            row["rc"] = rc
            row["gate_bits"] = gate_bits(row)
            rows.append(row)
    return rows

def write_result_csv(rows, path):
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=RESULT_COLS, extrasaction="ignore"); w.writeheader()
        for r in rows: w.writerow(r)

# ── ds §6 E4: the bar bookkeeping.  Medians keyed by (corner, m_construct). ─
# BAR NAMES USE THE HOLDER->REQUESTER AXIS (user decision 2026-08-28), NOT the
# requester->home axis the rest of the paper uses.  Here "Inter" means the
# HOLDER is on the other socket from the requester, which is the crossing this
# figure is about; the requester and the home are both on S1 in all four bars.
# The rest of the paper (path1, path2_latency_breakdown, and panel (b)
# of this figure's own float) names the SAME two labels off requester->home,
# where InterC is S0.S1_R and InterC/D is S0.CXL_R-shared -- different corners.
# So the label alone does not identify a bar across panels; the corner column
# below and the caption do.  Recorded in ds §11.2 and §12.8.
BARS = [  # (bar name, corner, m_construct, dropped_ns)
    ("InterC GDir",    "S1.S0_M.S1_R",         "dram", 25),
    ("InterC HitMe",   "S1.S0_M.S1_R",         "fwd",  25),
    ("InterC/D GDir",  "S1.S0_M.CXL_R-shared", "dram", 3),
    ("InterC/D HitMe", "S1.S0_M.CXL_R-shared", "fwd",  3),
]
T_LLC, T_UPI, H_DRAM = 22, 64, 67                # canon, ds §11.5
# THE HOLDER'S RESPONSE BUNDLE IS ONE SEGMENT AGAIN (user 2026-09-01), the
# whole canon 38 = event 21 T_edwn, and the 2026-08-31 split into
# "RDir 22 + Snp 16" is RETRACTED -- refuted by a control, not restyled:
#
#   The split read 22 ns of the 38 as a serial remote-CHA SF pass.  But the
#   canon 22 (T_LLC) was never the price of a LOOKUP -- it is the price of a
#   REQUEST-CLASS CHA VISIT (mesh from the core, queue, a TOR entry of its
#   own, the pipeline pass, data service on a hit).  A snoop arriving over
#   UPI opens no transaction at the peer CHA: it rides IPQ (tor_ipq = 1/op at
#   the holder socket, no rrq/ia entry), its transport is already inside
#   T_UPI (calibrated CHA-to-CHA on request corners whose far-end visit is
#   billed separately), and its SF read is one pipeline stage swallowed by
#   the 38.  The control that decided it is the path1 M-holder swap
#   (2026-08-31): on S1.S1_M.S1_R the SF lookup has provably already happened
#   in the requester's own 22, and the remaining leg still measures ~42, not
#   16 -- while this run's holder side is 126 - 22 - 64 = 40.  40 vs 42
#   leaves ~0 exposed ns for the peer-CHA pass; a serial 22 would have put
#   this run's InterC at ~146 against its measured 126.
#   Full write-up: gdir_lat_breakdown/log.md and
#   path1_latency_breakdown/log.md, 2026-09-01 sections.
T_SNP = 38                                       # event 21 T_edwn, ds §11.5
assert T_SNP == 38, "the snoop segment is event 21's canon 38 ns, undivided"

# D8c (understanding/log.md): the two device-write segments the June sweep's
# three write hints need beyond the read bars' buckets.  Both are canon from
# doc/opened_issues/event_latency.md §5 -- neither is fitted here.
T_MEMWR = 50    # event 11-12: one exposed DRAM write, req->ack; the commit a
                # WOWrInvF's ExtCmp reports (event_latency.md: "exposed 50 ns")
T_FILL = 85     # event 19: the device allocate/fill envelope, T_fill; what an
                # owned write (RdOwnNoData) does after GO-E instead of pushing data
# D8i (2026-09-03, user: "put an extra ~50ns GDir update in path3 rdshared
# rdownnodata wowrinvf and itomwr").  GDir Update = the home's memory write
# after the far holder's answer returns: the directory bits and, with an M
# holder, the dirty line they ride on, written before the device is answered.
# The SAME event 11-12 write as T_MEMWR (one exposed DRAM write, req->ack),
# so it is that constant, not a second 50.  Drawn IN the bar, serial, on the
# Path-3 DEVICE bars only: RdShared here, and the three device writes in
# extract_write_data.py.  Not on RdOwn (no memory write at all: the dirty line
# is forwarded and the directory left as it was) and not on the host bars (the
# host read's write-back is posted, the host write makes none).  Evidence:
# doc/opened_issues/path3_holder_writeback.md -- iMC writes per op at the home
# CHA, M holder vs E twin, on three runs; M - E latency +38..+40 on the writes,
# +11..+15 on RdShared, 0 on RdOwn.
T_DIRUPD = T_MEMWR
assert T_DIRUPD == 50, "GDir Update is event 11-12's exposed DRAM write, canon 50"

def segments_from_medians(med):
    d_int = med[("S1.CXL_E.CXL_R-nc", "dram")]
    link = med[("S1.S1_S.CXL_R-nc", "dram")] - d_int - T_LLC
    install = med[("S1.S1_S.CXL_R-shared", "dram")] - med[("S1.S1_S.CXL_R-nc", "dram")]
    out = []
    for name, corner, mc, dropped in BARS:
        host = corner.endswith("S1_R")
        segs = [] if host else [("hmc_rd", d_int, 0), ("link", link, 0)]
        # "tor", not "uncore" (renamed 2026-09-01 with the split retraction
        # above): the 22 is the requester's TOR-transaction visit at the home
        # CHA, and the LOOKUP names (LDir/GDir/HitMe) are drawn by the figure
        # as parallel strips under it, never as lengths.
        segs.append(("tor", T_LLC, 0))
        if mc == "dram": segs.append(("gdir", H_DRAM, 1))          # drawn as a strip, never summed
        segs += [("upi", T_UPI, 0), ("snp", T_SNP, 0)]
        # D8i: the device bar pays the GDir Update after the snoop returns and
        # before the device is answered; the host bar does not (see T_DIRUPD)
        if not host: segs.append(("gdir_upd", T_DIRUPD, 0))
        if not host: segs.append(("hmc_fill", install, 0))
        model = sum(ns for _, ns, par in segs if not par)
        measured = med[(corner, mc)] - dropped
        for b, ns, par in segs:
            out.append(dict(bar=name, corner=corner, m_construct=mc, bucket=b, ns=round(ns), parallel=par,
                            model=round(model), measured=round(measured), residual=round(model - measured),
                            dropped_ns=dropped, measured_full=round(med[(corner, mc)])))
    return out

def cell_medians(rows, admitted_only=True):
    """median over reps of each rep's median; a row with G1/G4/G5 set is not admitted."""
    med = {}
    for r in rows:
        if admitted_only and r["gate_bits"] & (G1 | G4 | G5): continue
        med.setdefault((r["corner"], r["m_construct"]), []).append(r["median_ns"])
    return {k: statistics.median(v) for k, v in med.items()}

def segments(rows):
    med = cell_medians(rows)
    need = {c for _, c, _, _ in BARS} | {"S1.CXL_E.CXL_R-nc", "S1.S1_S.CXL_R-nc", "S1.S1_S.CXL_R-shared"}
    if any((c, "dram") not in med for c in need) or any((c, "fwd") not in med for c in ("S1.S0_M.S1_R", "S1.S0_M.CXL_R-shared")):
        return []
    return segments_from_medians(med)

def expectations(rows):
    med = cell_medians(rows); L = []
    def g(c, m): return med.get((c, m))
    def line(tag, txt): L.append(f"{tag:<4} {txt}")
    if g("S1.S0_M.S1_R", "fwd") is not None and g("S1.S0_M.S1_R", "dram") is not None:
        line("E1", f"host fwd-dram = {g('S1.S0_M.S1_R','fwd') - g('S1.S0_M.S1_R','dram'):+.1f} ns (expected 0 +/- 5)")
    for h in ("shared", "nc"):
        c = f"S1.S0_M.CXL_R-{h}"
        if g(c, "fwd") is not None and g(c, "dram") is not None:
            line("E2", f"device {h} fwd-dram = {g(c,'fwd') - g(c,'dram'):+.1f} ns (expected 0 +/- 10)")
    if g("S1.S0_M.S1_R", "dram") and g("S1.S1_M.S1_R", "dram"):
        hr = g("S1.S0_M.S1_R", "dram") - g("S1.S1_M.S1_R", "dram")
        line("E3", f"host_remote = {hr:+.1f} ns (expected ~64)")
        for h in ("nc", "shared"):
            if g(f"S1.S0_M.CXL_R-{h}", "dram") and g(f"S1.S1_M.CXL_R-{h}", "dram"):
                dr = g(f"S1.S0_M.CXL_R-{h}", "dram") - g(f"S1.S1_M.CXL_R-{h}", "dram")
                line("E3", f"dev_remote_{h} = {dr:+.1f} ns, minus host_remote = {dr - hr:+.1f} (expected +30..+45 on nc)")
    for s in segments(rows):
        if s["bucket"] in ("tor",) and s["parallel"] == 0:
            line("E4", f"{s['bar']:<14} model {s['model']:>4} measured {s['measured']:>4} residual {s['residual']:+d}")
    for r in rows:
        if r["bimodal"]: line("E5", f"{r['corner']}@{r['m_construct']} r{r['rep']}: bimodal lo {r['mode_lo_ns']:.0f} hi {r['mode_hi_ns']:.0f} frac_lo {r['frac_lo']:.2f}")
    verd = sorted({(r["corner"], r["m_construct"], r["hitme_verdict"]) for r in rows if r["corner"].startswith("S1.S0_M.")})
    for c, m, v in verd: line("G2", f"{c}@{m}: {v}")
    # The same rule on the MEDIAN of the reps.  A device cell's counters are RAW
    # (main.c:410 forces eff_raw when the op runs on the device), so one rep can
    # carry an ambient spike that no IDLE arm subtracts; the median is the
    # statistic this reducer already uses for latency.  Reported BESIDE the
    # per-rep labels, never instead of them -- no threshold is relaxed.
    for c, m in sorted({(r["corner"], r["m_construct"]) for r in rows if r["corner"].startswith("S1.S0_M.")}):
        v = [r for r in rows if r["corner"] == c and r["m_construct"] == m]
        f = lambda k: statistics.median([r[k] for r in v])
        line("G2m", f"{c}@{m}: {verdict(f('hitme_hit'), f('dir_lookup_snp'), f('dir_lookup_nosnp'), f('hitme_lookup'))}"
                    f"  [median of {len(v)} reps: hit {f('hitme_hit'):.2f} dl_snp {f('dir_lookup_snp'):.2f}"
                    f" dl_nosnp {f('dir_lookup_nosnp'):.2f} lookup {f('hitme_lookup'):.2f}]")
    bad = [r for r in rows if r["gate_bits"]]
    line("G", f"{len(bad)} of {len(rows)} rows carry a gate bit")
    for r in bad: line("G", f"  {r['corner']}@{r['m_construct']} r{r['rep']} gate_bits={r['gate_bits']:#05x}")
    return "\n".join(L) + "\n"

def reduce(run_dir):
    run_dir = pathlib.Path(run_dir); rows = build_rows(run_dir)
    write_result_csv(rows, run_dir / "result.csv")
    (run_dir / "analysis").mkdir(exist_ok=True)
    segs = segments(rows)
    with open(run_dir / "analysis" / "segments.csv", "w", newline="") as fh:
        cols = ["bar", "corner", "m_construct", "bucket", "ns", "parallel", "model", "measured", "residual", "dropped_ns", "measured_full"]
        w = csv.DictWriter(fh, fieldnames=cols); w.writeheader()
        for s in segs: w.writerow(s)
    rep = expectations(rows); (run_dir / "report.txt").write_text(rep); print(rep)
    print(f"wrote {run_dir/'result.csv'} ({len(rows)} rows), {run_dir/'analysis'/'segments.csv'} ({len(segs)} rows)")

if __name__ == "__main__":
    if len(sys.argv) != 2: sys.exit(__doc__)
    reduce(sys.argv[1])
