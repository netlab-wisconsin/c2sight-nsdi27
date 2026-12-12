#!/usr/bin/env python3
"""reduce_v1.py — turn a breakdown_tor_residency run into result.csv /
summary.csv / report.txt, with every ds §5 gate judged per residency.

Design: doc/specs/2026-09-03-breakdown-tor-residency-ds.zh.md (§5 gates,
§7 the frozen schema).  Results: doc/opened_issues/breakdown_tor_residency/.

    python3 reduce_v1.py log/breakdown_tor_residency/<run_id>

One residency is Little's law over ONE class at ONE CHA:

    R_ns = occupancy / inserts / f_uncore_GHz

read from the `calib_S0` / `calib_S1` columns of result.rpt's single-CHA table,
which are already per-op (the bucket divisor cancels in the ratio anyway).  A
residency that fails a gate is still written out -- it just is not `quotable`,
and only a quotable one may reach a figure.  stdlib only.
"""
import csv, json, os, pathlib, re, statistics, sys

# ── result.rpt parsing (regex shape proven in wowrinvf_breakdown/analyze_v1.py)
CAL = re.compile(r'^\s+(\S+)\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+S\dC-?\d+\s+[\d.]+\s+s[\d.]+\[\d+,\d+\]\s+'
                 r'C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[([\d.]+),([\d.]+)\]?\s+'
                 r'C(-?\d+)\s+([\d.]+)\s+s([\d.]+)\[([\d.]+),([\d.]+)')
BANNER = re.compile(r'calibrated home CHA index \[[^\]]+\]:\s*C(-?\d+)\s+\(home socket S(\d)')
BUCKET = re.compile(r'cha-bucket:\s*N=(\d+)\s+lines')
BUCKPA = re.compile(r'bucket_pa\[(\d+)\]\s*=\s*(0x[0-9a-fA-F]+)')
TIMED = re.compile(r'timed: samples=(\d+) median_ns=([\d.]+) min_ns=(\d+) max_ns=(\d+)')
FLOOR = re.compile(r'timed_hot_floor: samples=\d+ median_ns=([\d.]+)')
RAWEFF = re.compile(r'pmon_raw_effective=(\d)')
RAWREQ = re.compile(r'pmon_raw=(\d)')
IDLEMODE = re.compile(r'pmon_idle=(\w+)')

# ── the residency each bar wants (ds §4.1) ──────────────────────────────────
# class -> (occupancy figure, inserts figure).  The figure names are the ev_t
# names in src/experiments/cacheline_latency/pmon_figs.c -- an interface.
CLASSES = {
    "IA":            ("tor_occ_ia_any",  "tor_ins_ia_any"),   # PASS_Q, host requester
    "PRQ_NON_IOSF":  ("tor_occ_prq",     "tor_ins_prq"),      # PASS_N, device requester
    "RRQ":           ("tor_occ_rrq_any", "tor_ins_rrq_any"),  # PASS_P, the far home
    "IPQ":           ("tor_occ_ipq",     "tor_ins_ipq"),      # PASS_R, the holder's snoop
    "IA_MISS_DRD":   ("tor_occ_drd",     "tor_ins_drd"),      # PASS_J, the G6 twin
}
REJECTS = ("prq0_rej", "prq1_rej", "rxc_ins_prqrej")

# LLC/SF state and mutation-adjacent counters.  These are written to dedicated
# CSVs because result.csv is the published residency interface.  Values are the
# calibrated fixed-CHA, per-op WORK-IDLE means on each socket.
RELATED_COUNTERS = (
    "llc_s", "llc_m", "llc_e", "llc_f",
    "sf_s", "sf_e", "sf_h",
    "dir_update", "dir_update_ha", "dir_update_tor",
    "hitme_upd_shared", "hitme_upd_rdinvown",
    "llc_drd_any", "llc_rfo_any", "llc_wr_local", "llc_wr_manual_local",
    "llc_wr_any", "llc_wr_miss", "llc_wr_m", "llc_wr_es",
    "llc_wr_rnosnp", "llc_wr_rsnp", "llc_flush_any", "llc_crd_any",
    "sf_evict_m", "sf_evict_e", "sf_evict_s", "sf_evict_any",
    "llc_vic_m", "llc_vic_e", "llc_vic_s", "llc_vic_all",
    "wbpush_llc", "wbpush_mem", "tor_ins_ia_wbmtoi", "tor_ins_all_wb",
)
COUNTER_FIELDS = ["corner", "requester", "opcode", "holder", "home", "rep"] + [
    f"{name}_s{sock}" for name in RELATED_COUNTERS for sock in (0, 1)
]
COUNTER_SUMMARY_FIELDS = ["corner", "requester", "opcode", "holder", "home", "reps"] + [
    f"{name}_s{sock}" for name in RELATED_COUNTERS for sock in (0, 1)
]

INS_LO, INS_HI = 0.9, 1.1          # ds §5 G1
HOT_FLOOR_MAX = 25.0               # ds §5 G3 (44 ns = downclocked, ds §10.9)
HOST_LAT_TOL = 0.05                # ds §5 G4
DEV_LAT_TOL_NS = 10.0
G6_TOL = 0.05                      # ds §5 G6: PASS_Q vs PASS_J on the same corner

FIELDS = ["corner", "figure", "bar", "path", "requester", "opcode", "holder", "home", "rep",
          "e2e_median_ns", "e2e_p25_ns", "e2e_p75_ns", "hot_floor_ns", "e2e_ref_ns",
          "cha_index", "bucket_n", "bucket_pa_count_ok",
          "class_req", "socket_req", "occ_req", "ins_req", "R_req_ns",
          "class_home", "socket_home", "occ_home", "ins_home", "R_home_ns",
          "occ_drd", "ins_drd", "R_drd_ns",
          "occ_snp", "ins_snp", "R_snp_ns",
          "prq_rej_total", "uncore_ghz", "pmon_raw",
          "gate_ins_req", "gate_ins_home", "gate_reject", "gate_clock", "gate_hot_floor",
          "gate_latency", "gate_cha", "gate_nested", "gate_consistency", "raw_host",
          "instrument_ok_req", "instrument_ok_home", "quotable_req", "quotable_home"]


def parse_rpt(path):
    """-> dict(figs={name:{'s0':(mean,lo,hi),'s1':...}}, home_cha, home_sock,
    timed, hot_floor, bucket_n, bucket_pas, pmon_raw, done)."""
    out = dict(figs={}, home_cha=None, home_sock=None, timed=None, hot_floor=None,
               bucket_n=0, bucket_pas=[], pmon_raw=None, pmon_raw_eff=None,
               pmon_idle="spin", done=False)
    try:
        text = open(path, errors="replace").read()
    except OSError:
        return out
    for line in text.splitlines():
        if line.strip() == "DONE":
            out["done"] = True; continue
        m = BANNER.search(line)
        if m:
            out["home_cha"], out["home_sock"] = int(m.group(1)), int(m.group(2)); continue
        m = BUCKET.search(line)
        if m: out["bucket_n"] = int(m.group(1)); continue
        m = BUCKPA.search(line)
        if m: out["bucket_pas"].append(int(m.group(2), 16)); continue
        m = TIMED.search(line)
        if m: out["timed"] = (int(m.group(1)), float(m.group(2))); continue
        m = FLOOR.search(line)
        if m: out["hot_floor"] = float(m.group(1)); continue
        m = IDLEMODE.search(line)
        if m: out["pmon_idle"] = m.group(1)
        m = RAWEFF.search(line)
        if m and out["pmon_raw_eff"] is None: out["pmon_raw_eff"] = int(m.group(1))
        m = RAWREQ.search(line)
        if m and out["pmon_raw"] is None: out["pmon_raw"] = int(m.group(1))
        m = CAL.match(line)
        if m:
            out["figs"][m.group(1)] = {
                "s0": (float(m.group(3)), float(m.group(5)), float(m.group(6))),
                "s1": (float(m.group(8)), float(m.group(10)), float(m.group(11)))}
    return out


def parse_latencies(path):
    """-> (median, p25, p75, hot_floor_median, n) from the per-op CSV, or Nones."""
    lat, hot = [], []
    try:
        with open(path, newline="", errors="replace") as fh:
            for r in csv.DictReader(fh):
                # host_arm.c:310 stamps a device READ's rows "dev" and a device
                # WRITE's "ok"; only "valmismatch" is a bad sample. Filtering on
                # "ok" alone silently dropped every device-read row, leaving
                # p25/p75 empty on eight bars while the device writes beside
                # them had them -- the same quantity, two behaviours.
                if r.get("status") not in ("ok", "dev"):
                    continue
                try:
                    lat.append(float(r["latency_ns"]))
                    # A device cell has NO hot floor: the column is a literal
                    # "0", and "0" is a truthy string, so a naive test invented
                    # a 0 ns floor for every device write bar. Gate on the
                    # timing source instead.
                    if r.get("timing_source") != "fpga" and r.get("hot_ns") not in (None, ""):
                        hot.append(float(r["hot_ns"]))
                except (KeyError, ValueError):
                    pass
    except OSError:
        return (None,) * 5
    if not lat:
        return (None,) * 5
    lat.sort()
    def pct(p):
        k = min(len(lat) - 1, max(0, int(round(p * (len(lat) - 1)))))
        return lat[k]
    hotmed = statistics.median(hot) if hot else None
    return statistics.median(lat), pct(0.25), pct(0.75), hotmed, len(lat)


def residency(figs, cls, sock, ghz):
    """Little's law for one class on one socket. -> (occ, ins, R_ns); R is None
    when there is no entry (inserts ~ 0) -- an absent entry is a RESULT, not an
    error, so occ/ins still come back."""
    occ_k, ins_k = CLASSES[cls]
    sk = f"s{sock}"
    o = figs.get(occ_k, {}).get(sk)
    i = figs.get(ins_k, {}).get(sk)
    if o is None or i is None:
        return (None, None, None)
    occ, ins = o[0], i[0]
    if ins <= 1e-9 or ghz <= 0:
        return (occ, ins, None)
    return (occ, ins, occ / ins / ghz)


def uncore_ghz(man):
    """The PINNED uncore ratio -> GHz, from the manifest.  Refuses to guess:
    without a recorded pin every ns here would be uncalibrated (ds §10.7)."""
    pinned = (man.get("uncore_0x620") or {}).get("pinned") or {}
    ratios = set()
    for v in pinned.values():
        try:
            # MSR 0x620: bits [6:0] MAX_RATIO, bits [14:8] MIN_RATIO. Read MAX;
            # clock_ok separately insists the two fields are equal, so the two
            # readings agree by construction on a properly pinned run -- but the
            # frequency the uncore actually runs at is the MAX field.
            ratios.add(int(str(v), 16) & 0x7F)
        except ValueError:
            pass
    if len(ratios) == 1:
        return ratios.pop() / 10.0, True
    return (2.3, False)          # ds §3 nominal; gate_clock will say it is unproven


def clock_ok(man):
    """ds §5 G3, the UNCORE half only: min == max on every pinned cpu, and the
    run put back exactly what it read.  The hot floor is a separate gate --
    a downclocked core voids that rep's `e2e`, never its residency (ds §10.9),
    and folding the two together would throw away the number this experiment
    exists to produce.  A missing `restored` block FAILS: a killed run may have
    left the box pinned, and silence is not evidence that it did not."""
    u = man.get("uncore_0x620") or {}
    pinned, asf, rest = u.get("pinned") or {}, u.get("as_found") or {}, u.get("restored") or {}
    if not pinned or not asf or not rest:
        return False
    for v in pinned.values():
        try:
            x = int(str(v), 16)
        except (TypeError, ValueError):
            return False
        if (x & 0x7F) != ((x >> 8) & 0x7F):     # min != max: not pinned
            return False
    for k, v in asf.items():
        try:
            if int(str(rest.get(k, "")), 16) != int(str(v), 16):
                return False
        except (TypeError, ValueError):
            return False
    return True


# ── the figure's own e2e, for ds §5 G4 ──────────────────────────────────────
# The LIVE audit outputs since the 2026-09-16 plots reorganization: the copies
# under path1/breakdown/data and path2/breakdown/data stopped being rewritten
# on 09-08 and have no RdCurr rows, so G4 found no reference for those bars.
FIG_CSV = {"path1/breakdown": ("doc/writing/plots/breakdown/path13/data/path1_segments.csv",
                               "measured_full_gdir"),
           "path2/breakdown": ("doc/writing/plots/breakdown/path24/data/segments_drawn.csv",
                               "measured_full")}


def figure_e2e(repo):
    """{(figure, bar): measured_full_ns} -- what the bar draws today.

    A missing file is an ERROR, not an empty gate: G4 comparing against nothing
    would pass every bar silently, which is the failure mode a gate exists to
    prevent.  The caller distinguishes "no reference for this bar" (a twin, by
    design) from "no reference table at all" (a broken checkout).
    """
    out = {}
    for fig, (rel, col) in FIG_CSV.items():
        p = pathlib.Path(repo) / rel
        if not p.exists():
            raise FileNotFoundError(
                f"G4 reference missing: {p}. Render the figure first "
                f"(python3 {rel.rsplit('/data/', 1)[0]}/plot_*.py) or pass repo= "
                f"explicitly; a reducer that cannot see the figure must not "
                f"silently mark every bar quotable.")
        with open(p, newline="") as fh:
            for r in csv.DictReader(fh):
                v = r.get(col) or r.get("measured_full")
                if v:
                    try:
                        out[(fig, r["bar"])] = float(v)
                    except ValueError:
                        pass
    return out


def reduce(run_dir, repo=None):
    run_dir = pathlib.Path(run_dir)
    repo = pathlib.Path(repo or pathlib.Path(__file__).resolve().parents[3])
    man = json.loads((run_dir / "manifest.json").read_text())
    ghz, ghz_recorded = uncore_ghz(man)
    clk = clock_ok(man) and ghz_recorded
    cha_pin = man.get("cha_pin", 15)
    bucket_want = man.get("cha_bucket", 16)
    ref = figure_e2e(repo)
    rows = []
    for cell in man["cells"]:
        cid, figure, bar, path, home, sn, ss, on, op, hint, mc, _role = cell
        tail = f"{on}_{op}" + (f"-{hint}" if hint else "")
        corner = f"{home}.{sn}_{ss}.{tail}"
        is_dev = (on == "CXL")
        requester = "device" if is_dev else on
        opcode = {("CXL", "R", "shared"): "RdShared", ("CXL", "R", "owned"): "RdOwn",
                  ("CXL", "R", "nc"): "RdCurr", ("CXL", "W", "owned"): "RdOwnNoData",
                  ("CXL", "W", "nc"): "WOWrInvF", ("CXL", "W", "nc_push"): "ItoMWr",
                  }.get((on, op, hint), op)
        cls_req = "PRQ_NON_IOSF" if is_dev else "IA"
        # DERIVED, not assumed: the device attaches to S1, and a host op runs on
        # the socket its op_node names. Every cell in the matrix is S1 or CXL
        # today, but the driver accepts an S0 requester and a hardcoded 1 would
        # then read the wrong socket's column with no symptom.
        sock_req = 0 if on == "S0" else 1
        far_home = (home != ("S0" if sock_req == 0 else "S1"))
        sock_home = (1 - sock_req) if far_home else None
        want_snp = (path == 3)                         # the holder socket's incoming snoop
        want_drd = (not is_dev and op == "R")          # the ds §5 G6 demand-class twin
        is_twin = (figure == "")
        for rep_dir in sorted((run_dir / "raw" / corner).glob("r*")) if (run_dir / "raw" / corner).exists() else []:
            rep = int(rep_dir.name[1:])
            rpt = parse_rpt(rep_dir / "result.rpt")
            if not rpt["done"]:
                continue
            figs = rpt["figs"]
            med, p25, p75, hotf, _n = parse_latencies(rep_dir / "latencies.csv")
            if med is None and rpt["timed"]:
                med = rpt["timed"][1]
            if hotf is None:
                hotf = rpt["hot_floor"]
            occ_r, ins_r, R_r = residency(figs, cls_req, sock_req, ghz)
            occ_h, ins_h, R_h = residency(figs, "RRQ", sock_home, ghz) if far_home else (None, None, None)
            occ_d, ins_d, R_d = residency(figs, "IA_MISS_DRD", sock_req, ghz) if want_drd else (None, None, None)
            # R_snp is RECORDED on every Path-3 cell, device included (ds §4.1
            # asks for it, §10.3 only forbids QUOTING a device cell's IPQ).
            # quotable_* already withholds it; dropping it here would have
            # thrown the record away too.
            occ_s, ins_s, R_s = residency(figs, "IPQ", 1 - sock_req, ghz) if want_snp \
                else (None, None, None)
            rej = sum((figs.get(k, {}).get(f"s{sock_req}") or (0.0,))[0] for k in REJECTS)
            # THE EFFECTIVE PMON MODE, which is what decides whether a column
            # had its ambient subtracted. `pmon_raw=` in the header is the
            # REQUESTED flag (an interface the sweeper's --resume parses);
            # `pmon_raw_effective=` is new on 2026-09-03. For an older rpt,
            # derive it: main.c forces WORK-only for a device op UNLESS
            # --pmon-idle matched gave it a duration-matched IDLE arm.
            raw_eff = rpt["pmon_raw_eff"]
            if raw_eff is None:
                raw_eff = int(bool(rpt["pmon_raw"]) or (is_dev and rpt["pmon_idle"] != "matched"))

            e2e_ref = ref.get((figure, bar))
            if e2e_ref and med:
                gate_lat = (abs(med - e2e_ref) <= DEV_LAT_TOL_NS) if is_dev \
                    else (abs(med - e2e_ref) / e2e_ref <= HOST_LAT_TOL)
            elif is_twin:
                gate_lat = None          # a twin draws no bar; there is nothing to reproduce
            else:
                gate_lat = False         # a bar with no reference is NOT a passed gate
            pas = rpt["bucket_pas"]
            # G5, honestly named. The binary already selected each bucket line by
            # HAMMERING it and keeping only those whose measured argmax CHA is
            # the pinned one, so the per-line proof is in the selection, not
            # here; what this checks is that the run reported the slice it was
            # asked for, filled the bucket, and printed a distinct PA for every
            # line. The real independent confirmation is G1 in that column.
            g_cha_index = (rpt["home_cha"] == cha_pin)
            g_bucket_full = (rpt["bucket_n"] == bucket_want)
            g_pa_distinct = (len(pas) == rpt["bucket_n"] and len(set(pas)) == len(pas))
            gate_cha = bool(g_cha_index and g_bucket_full and g_pa_distinct)
            g_ins_r = (ins_r is not None and INS_LO <= ins_r <= INS_HI)
            g_ins_h = (ins_h is not None and INS_LO <= ins_h <= INS_HI) if far_home else None
            # G2 must not pass vacuously: a reject pass that is absent from the
            # report is an UNMEASURED reject, not zero rejects.
            g_rej = (all(k in figs for k in REJECTS) and rej == 0.0) if is_dev else None
            g_clk = clk
            # THE HOT FLOOR IS A CORE-CLOCK GATE, SEPARATE FROM THE UNCORE PIN.
            # 44 ns means the core downclocked, which voids that rep's e2e and
            # NOTHING else -- the residency is uncore-timed (ds §10.9, and the
            # experiment README's blind spot 10). It was folded into gate_clock
            # until 2026-09-03, which would have voided exactly the number this
            # run exists to produce.
            g_hot = None if (is_dev or hotf is None) else (hotf <= HOT_FLOOR_MAX)
            if g_hot is False:
                gate_lat = False
            # G7 is UNDETERMINED, not violated, when a half is missing, and on a
            # DEVICE far-home cell the home half is RAW-contaminated (ds §10.3)
            # -- letting a number the ds forbids quoting veto one it allows
            # would be backwards.
            g_nest = ((R_r >= R_h) if (far_home and not raw_eff
                                       and R_r is not None and R_h is not None) else None)
            # G6, the ds §5 consistency gate: the all-iA class (PASS_Q) against
            # the demand-read-miss class (PASS_J) on the same corner, same
            # window. Only meaningful where PASS_J fires at all -- on a Path-1
            # read it does not, which is the whole reason PASS_Q exists.
            g_cons = None
            if R_d is not None and R_r not in (None, 0) and _in_band(ins_d):
                g_cons = abs(R_r - R_d) / R_d <= G6_TOL
            # A RAW host cell has no ambient subtraction, so its iA column is
            # not a clean net (ds §4.2 Phase 1 branch a). Record, never quote.
            raw_host = bool(raw_eff and not is_dev)
            inst_req = bool(g_ins_r and g_clk and gate_cha and not is_twin
                            and not raw_host
                            and (g_rej is not False) and (g_nest is not False)
                            and (g_cons is not False))
            # ds §10.3, but keyed on the MODE rather than on "is a device
            # cell". A device op runs WORK-only by default, so nothing
            # subtracts ambient and its far-home RRQ column is recorded, never
            # quoted -- PRQ_NON_IOSF stays clean because the device is its only
            # source. `--pmon-idle matched` gives that cell a duration-matched
            # IDLE arm, the subtraction has something to subtract, and the RRQ
            # column becomes quotable on its own merits (G1 decides).
            inst_home = bool(far_home and not raw_eff and g_ins_h and g_clk
                             and gate_cha and not is_twin and (g_nest is not False))
            q_req = bool(inst_req and gate_lat is not False)
            q_home = bool(inst_home and gate_lat is not False)
            rows.append(dict(
                corner=corner, figure=figure, bar=bar, path=path, requester=requester,
                opcode=opcode, holder=("none" if ss == "I" else f"{sn}_{ss}"), home=home, rep=rep,
                e2e_median_ns=med, e2e_p25_ns=p25, e2e_p75_ns=p75, hot_floor_ns=hotf,
                e2e_ref_ns=e2e_ref,
                cha_index=rpt["home_cha"], bucket_n=rpt["bucket_n"],
                bucket_pa_count_ok=(g_pa_distinct if pas else ""),
                class_req=cls_req, socket_req=f"S{sock_req}", occ_req=occ_r, ins_req=ins_r,
                R_req_ns=R_r,
                class_home=("RRQ" if far_home else ""), socket_home=("S0" if far_home else ""),
                occ_home=occ_h, ins_home=ins_h, R_home_ns=R_h,
                occ_drd=occ_d, ins_drd=ins_d, R_drd_ns=R_d,
                occ_snp=occ_s, ins_snp=ins_s, R_snp_ns=R_s,
                prq_rej_total=(rej if is_dev else ""), uncore_ghz=ghz,
                pmon_raw=raw_eff, pmon_idle=rpt["pmon_idle"],
                gate_ins_req=g_ins_r, gate_ins_home=g_ins_h, gate_reject=g_rej,
                gate_clock=g_clk, gate_hot_floor=g_hot, gate_latency=gate_lat,
                gate_cha=gate_cha, gate_nested=g_nest, gate_consistency=g_cons,
                raw_host=raw_host,
                instrument_ok_req=inst_req, instrument_ok_home=inst_home,
                quotable_req=q_req, quotable_home=q_home,
                **{f"{name}_s{sock}":
                   ((figs.get(name, {}).get(f"s{sock}") or (None,))[0])
                   for name in RELATED_COUNTERS for sock in (0, 1)}))
    _write(run_dir, rows)
    return rows


def _fmt(v):
    if v is None or v == "": return ""
    if isinstance(v, bool): return "1" if v else "0"
    if isinstance(v, float): return f"{v:.3f}".rstrip("0").rstrip(".")
    return str(v)


def _med(vals):
    vals = [v for v in vals if v is not None]
    return statistics.median(vals) if vals else None


def _in_band(v):
    return v is not None and INS_LO <= v <= INS_HI


def _span(vals):
    vals = [v for v in vals if v is not None]
    return (min(vals), max(vals)) if vals else (None, None)


# ── the summary's gates are judged on THE STATISTIC THAT IS QUOTED ──────────
# A bar's number is the MEDIAN over its reps, so that is what G1 and G4 must
# judge.  ANDing a gate across every rep instead would void a bar because one
# of three host-latency samples drifted 6 % — a fact about the sample, not
# about the bar — while saying nothing about the median actually published.
# The per-rep pass counts stay in `reps_ins_ok` / `reps_lat_ok` and the spread
# in `R_req_lo` / `R_req_hi`, so nothing is hidden by the choice.
SCOLS = ["corner", "figure", "bar", "path", "requester", "opcode", "holder", "home", "reps",
         "e2e_median_ns", "e2e_ref_ns", "e2e_delta_pct",
         "class_req", "socket_req", "R_req_ns", "R_req_lo", "R_req_hi", "ins_req",
         "occ_req", "class_home", "socket_home", "R_home_ns", "ins_home", "occ_home",
         "R_drd_ns", "ins_drd", "R_snp_ns", "ins_snp",
         "gate_ins_req", "gate_ins_home", "gate_reject", "gate_clock", "gate_hot_floor",
         "gate_latency", "gate_cha", "gate_nested", "gate_consistency",
         "pmon_idle", "reps_ins_ok", "reps_lat_ok",
         "instrument_ok_req", "instrument_ok_home", "quotable_req", "quotable_home", "notes"]


def _summarise(rows):
    by = {}
    for r in rows:
        by.setdefault(r["corner"], []).append(r)
    out = []
    for corner, rs in sorted(by.items()):
        f = rs[0]
        is_dev = (f["requester"] == "device")
        far_home = (f["home"] == "S0")
        R_req = _med([r["R_req_ns"] for r in rs])
        lo, hi = _span([r["R_req_ns"] for r in rs])
        ins_r = _med([r["ins_req"] for r in rs])
        ins_h = _med([r["ins_home"] for r in rs])
        R_home = _med([r["R_home_ns"] for r in rs])
        e2e = _med([r["e2e_median_ns"] for r in rs])
        ref = f["e2e_ref_ns"]
        dpct = (100.0 * (e2e - ref) / ref) if (e2e and ref) else None
        g_ins_r = ins_r is not None and INS_LO <= ins_r <= INS_HI
        g_ins_h = (ins_h is not None and INS_LO <= ins_h <= INS_HI) if far_home else None
        g_rej = all(r["gate_reject"] for r in rs if r["gate_reject"] is not None) if is_dev else None
        g_clk = all(r["gate_clock"] for r in rs)
        g_cha = all(r["gate_cha"] for r in rs)
        hots = [r["gate_hot_floor"] for r in rs if r["gate_hot_floor"] is not None]
        g_hot = all(hots) if hots else None
        R_drd = (_med([r["R_drd_ns"] for r in rs]) if _in_band(_med([r["ins_drd"] for r in rs]))
                 else None)
        R_snp = (_med([r["R_snp_ns"] for r in rs]) if _in_band(_med([r["ins_snp"] for r in rs]))
                 else None)
        g_cons = (abs(R_req - R_drd) / R_drd <= G6_TOL
                  if (R_drd not in (None, 0) and R_req is not None) else None)
        is_twin = (f["figure"] == "")
        raw_host = any(r["raw_host"] for r in rs)
        g_nest = ((R_req >= R_home) if (far_home and not any(r["pmon_raw"] for r in rs)
                                        and R_req is not None and R_home is not None) else None)
        # G4, WITH THE SAME TWO VETOES reduce() applies per rep -- recomputing
        # it from `dpct` alone made a bar with NO figure reference, and a bar
        # every rep of which downclocked, summarise as gate_latency = pass.
        # summary.csv is what freeze_tor_residency.py publishes as the ds §5
        # verdict, so a vacuous pass here reaches the figure.
        if dpct is None:
            g_lat = None if is_twin else False
        elif is_dev:
            g_lat = abs(e2e - ref) <= DEV_LAT_TOL_NS
        else:
            g_lat = abs(dpct) <= HOST_LAT_TOL * 100
        if g_hot is False:
            g_lat = False
        # THE INSTRUMENT GATES vs THE FIGURE GATE.  G1/G2/G3/G5/G7 say the
        # residency itself is sound.  G4 says this run reproduces the LATENCY
        # the figure already draws for that bar, which is a different question:
        # the bar's own total comes from another run and another epoch, and the
        # bracket has always been cross-run (every residency on both figures
        # today comes from a run other than its bar's).  So both verdicts are
        # reported: `instrument_ok_*` is the residency's own standing, and
        # `quotable_*` is the ds §5 definition, G4 included.  A bar that is
        # instrument-ok but not quotable gets its bracket AND a flag, and the
        # ds D3 call — re-cut the whole figure on this run — is the user's.
        inst_req = bool(g_ins_r and g_clk and g_cha and not is_twin and not raw_host
                        and (g_rej is not False) and (g_nest is not False)
                        and (g_cons is not False))
        raw_eff = any(r["pmon_raw"] for r in rs)
        inst_home = bool(far_home and not raw_eff and g_ins_h and g_clk and g_cha
                         and not is_twin and (g_nest is not False))
        notes = []
        if not g_ins_r:
            notes.append(f"ins_req {ins_r:.2f} outside [{INS_LO},{INS_HI}]" if ins_r is not None
                         else "no requester entry")
        if is_twin: notes.append("differential twin: e2e only, never a bracket (ds §2)")
        if g_lat is False and dpct is not None:
            notes.append(f"e2e {dpct:+.1f} % vs the figure (G4)")
        elif g_lat is False:
            notes.append("no figure reference for this bar (G4)")
        if g_cons is False: notes.append("PASS_Q vs PASS_J differ > 5 % (G6)")
        if g_hot is False: notes.append("hot floor > 25 ns: that rep downclocked, e2e void, R stands")
        if raw_host: notes.append("RAW host cell: no ambient subtraction, recorded only")
        if g_nest is False: notes.append("NOT nested (G7)")
        if not g_cha: notes.append("CHA/bucket gate failed (G5)")
        if far_home and raw_eff:
            notes.append("home half RAW-contaminated (no IDLE arm), recorded only")
        out.append(dict(
            corner=corner, figure=f["figure"], bar=f["bar"], path=f["path"],
            requester=f["requester"], opcode=f["opcode"], holder=f["holder"], home=f["home"],
            reps=len(rs), e2e_median_ns=e2e, e2e_ref_ns=ref, e2e_delta_pct=dpct,
            class_req=f["class_req"], socket_req=f["socket_req"],
            R_req_ns=R_req, R_req_lo=lo, R_req_hi=hi, ins_req=ins_r,
            occ_req=_med([r["occ_req"] for r in rs]),
            class_home=f["class_home"], socket_home=f["socket_home"],
            R_home_ns=R_home, ins_home=ins_h,
            occ_home=_med([r["occ_home"] for r in rs]),
            # An auxiliary residency is reported ONLY when its own class fired
            # about once per op.  PASS_J (iA demand-read MISS) does not fire at
            # all on a Path-1 read -- that read hits the snoop filter, so it is
            # not a miss -- and dividing the window's ambient occupancy by the
            # 0.0x inserts that leak in yields a number with no referent.  The
            # insert count travels beside each R so the reader can see why.
            R_drd_ns=R_drd, ins_drd=_med([r["ins_drd"] for r in rs]),
            R_snp_ns=R_snp, ins_snp=_med([r["ins_snp"] for r in rs]),
            gate_ins_req=g_ins_r, gate_ins_home=g_ins_h, gate_reject=g_rej, gate_clock=g_clk,
            gate_hot_floor=g_hot, gate_latency=g_lat, gate_cha=g_cha, gate_nested=g_nest,
            gate_consistency=g_cons,
            pmon_idle=f["pmon_idle"],
            reps_ins_ok=sum(1 for r in rs if r["gate_ins_req"]),
            reps_lat_ok=sum(1 for r in rs if r["gate_latency"]),
            instrument_ok_req=inst_req, instrument_ok_home=inst_home,
            quotable_req=bool(inst_req and g_lat is not False),
            quotable_home=bool(inst_home and g_lat is not False),
            notes="; ".join(notes)))
    return out


def _write(run_dir, rows):
    with open(run_dir / "result.csv", "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(FIELDS)
        for r in rows:
            w.writerow([_fmt(r.get(k)) for k in FIELDS])
    srows = _summarise(rows)
    with open(run_dir / "summary.csv", "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(SCOLS)
        for r in srows:
            w.writerow([_fmt(r.get(k)) for k in SCOLS])
    with open(run_dir / "related_counters.csv", "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(COUNTER_FIELDS)
        for r in rows:
            w.writerow([_fmt(r.get(k)) for k in COUNTER_FIELDS])
    counters_by_corner = {}
    for r in rows:
        counters_by_corner.setdefault(r["corner"], []).append(r)
    with open(run_dir / "related_counters_summary.csv", "w", newline="") as fh:
        w = csv.writer(fh); w.writerow(COUNTER_SUMMARY_FIELDS)
        for corner, rs in sorted(counters_by_corner.items()):
            first = rs[0]
            out = {k: first.get(k) for k in
                   ("corner", "requester", "opcode", "holder", "home")}
            out["reps"] = len(rs)
            for name in RELATED_COUNTERS:
                for sock in (0, 1):
                    key = f"{name}_s{sock}"
                    out[key] = _med([r.get(key) for r in rs])
            w.writerow([_fmt(out.get(k)) for k in COUNTER_SUMMARY_FIELDS])
    lines = [f"breakdown_tor_residency — {run_dir}", "",
             f"{'bar':<22}{'path':>5}  {'corner':<26}{'e2e':>7}{'ref':>7}"
             f"{'R_req':>8}{'R_home':>8}{'ins_r':>7}{'ins_h':>7}  quotable"]
    for r in sorted(srows, key=lambda x: (x["path"], x["bar"])):
        mark = ("req" if r["quotable_req"] else ("REQ*" if r["instrument_ok_req"] else "-"))
        if r["quotable_home"]: mark += "/home"
        elif r["instrument_ok_home"]: mark += "/HOME*"
        lines.append(
            f"{r['bar']:<22}{r['path']:>5}  {r['corner']:<26}"
            f"{(r['e2e_median_ns'] or 0):>7.0f}{(r['e2e_ref_ns'] or 0):>7.0f}"
            f"{(r['R_req_ns'] or 0):>8.1f}{(r['R_home_ns'] or 0):>8.1f}"
            f"{(r['ins_req'] or 0):>7.2f}{(r['ins_home'] or 0):>7.2f}  "
            f"{mark:<10}{r['notes']}")
    lines += ["", "  req / home = quotable (every ds s5 gate).  REQ* / HOME* = the instrument",
              "  gates pass but this run's e2e differs from the figure's by more than G4",
              "  allows -- the residency stands, the bar's own total is another run's."]
    (run_dir / "report.txt").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    reduce(sys.argv[1])
