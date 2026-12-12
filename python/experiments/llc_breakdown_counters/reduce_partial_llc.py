#!/usr/bin/env python3
"""reduce_partial_llc -- H63: the LLC counters on 63 B partial device writes
beside their 64 B controls -> signed per-op estimates, the pre-registered
comparisons, and the H63 gates.

Design: doc/specs/2026-09-11-llc-breakdown-counters-ds.zh.md s12.
Runner: run_partial_llc.py (it calls cell_gates() live, after every call).

    python3 reduce_partial_llc.py log/llc_breakdown_counters/<run_id>

WHERE THE NUMBERS COME FROM
  raw_pmon.csv, written by `cacheline_state_latency --pmon-dump`: one row per
  PMON WORK/IDLE pair, figure and socket at the pinned CHA, plus the
  socket-summed M2M/iMC figures, with WORK, IDLE and WORK-IDLE as a SIGNED
  count.  A per-rep estimate is the mean over the pairs of (signed net / ops),
  where ops is the window's op count (the 16-line bucket).  A 63 B write is
  one op (s12.3): nothing is scaled by 63/64.  Nothing is clipped at 0 --
  that is why H63 exists.  result.rpt's clipped `calib` columns stay beside it
  as the old measure (`calib_rpt`), and are recomputed from the dump as a
  check that both come from the same windows (G63_CALIB).

THE GATES (per call; a fired gate makes the cell invalid, its numbers stay)
  G63_RC       rc 0 and the rpt says DONE
  G63_READY    the device was READY after the call
  G63_RPT      a write cell's rpt strobe line has the planned mask_id, wstrb,
               write_bytes, op_expected, fenced timing and the hint's code;
               a host canary has no strobe line
  G63_WRITES   the binary's measured-write count per phase is the plan's:
               timed = tests*iters, pmon = pmon_reps*npass*bucket,
               clst = min(iters, 64); a host canary issues none
  G63_PBEATS   port-1 partial W beats moved by exactly that total for lo63,
               by 0 for full64 and for a canary; port 0 did not move
  G63_WITNESS  lo63: the port-1 witness equals the mask afterwards
  G63_BANKS    both strobe banks read full64 before and after the call
  G63_CHA      the pinned CHA, and a full bucket of distinct PAs
  G63_RAW      the dump is complete and self-consistent: every (rep, pass)
               pair, both sockets, the 5 socket figures, ops = bucket, the
               duration-matched idle arm, net = work - idle on every row
  G63_SLOTS    the four llc_req slots are in it
  G63_CALIB    every rpt figure is in the dump, and the dump reproduces the
               rpt's clipped calib to the printed precision
  Run-wide: G-L0 (the runner checks the smoke verdict), the byte gate, the
  banks after the run, and G-L2 on the canaries that ran (DA1/DA2).
  The parent's G1 (TOR inserts/op in [0.9, 1.1]) is REPORTED -- gate_ins, and
  ins_per_op in the summary -- and NOT folded into `quotable`: a partial
  opcode outside it is a result, not a reason to change the divisor (s12.3).

OUTPUTS (under <run>/H63/)
  result_h63.csv   the frozen long schema (ds s8) + the s12.4 columns
  summary_h63.csv  per rep and across reps: mean, sd, sem, 95 % CI, the
                   pair distribution, the old calib, the integer call
  compare_h63.csv  lo63 - full64 per (path, hint), and Path 1 - Path 2
  raw_pmon.csv     every cell's dump, keyed by mask_id / base_corner / rep
  check.json       the verdict the full stage's --pilot check reads
  report_h63.txt

stdlib only.
"""
import argparse
import csv
import importlib.util
import json
import math
import pathlib
import re
import statistics
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


LP = _load(HERE / "llc_passes.py", "llc_passes_h63")
RL = _load(HERE / "reduce_llc.py", "reduce_llc_h63")
R1 = RL.R1
# The mask and opcode vocabulary of the partial-write campaign, imported so
# one table names every mask in the repo.
PWP = _load(REPO / "python/experiments/partial_write_paths/plan.py", "pw_plan_h63")

SCHEMA_VERSION = "h63.1"
H63_ADD = ("schema_version,base_corner,mask_id,wstrb_hex,write_bytes,"
           "op_expected,estimate_method").split(",")
SCHEMA = RL.SCHEMA + H63_ADD
SUMMARY = ("stage,mask_id,label,base_corner,path,hint,op_expected,kind,pass,"
           "figure,sock,instance,rep,n,mean_per_op,sd_per_op,sem_per_op,"
           "ci95_lo,ci95_hi,median_per_op,p10_per_op,p90_per_op,rep_min,"
           "rep_max,work_mean,idle_mean,net_mean,work_ns_mean,idle_ns_mean,"
           "calib_rpt,count_call,valid,gates,ins_per_op,gate_ins").split(",")
COMPARE = ("stage,comparison,a,b,path,hint,mask_id,kind,pass,figure,sock,rep,"
           "n,diff,se,ci95_lo,ci95_hi,rep_min,rep_max,same_sign_all,"
           "status").split(",")

# ds s12.1: the paper's labels for the four write configurations.
LABEL = {("nc", "lo63"): "NC", ("nc_push", "lo63"): "NCP",
         ("nc", "full64"): "NCF", ("nc_push", "full64"): "NCPF"}
CONFIGS = (("nc", "lo63"), ("nc_push", "lo63"), ("nc", "full64"),
           ("nc_push", "full64"))
# TGEN_HINT_WR_NC / TGEN_HINT_WR_NC_PUSH (include/device/traffic_generator.h);
# the rpt prints the hint as this code: "device hints: rd=.. wr=..".
HINT_CODE = {"nc": 0x0, "nc_push": 0x2}
FULL = "0x%016x" % PWP.MASKS["full64"][0]
PBEATS_MOD = 1 << 48            # TGEN_PW_PBEATS_MASK: a 48-bit counter
CALIB_TOL = 0.006               # the rpt prints calib with two decimals
N_XTRA = 5                      # report.c XTRA_NAME
CLST_MAX = 64                   # clst_phase replays min(iters, 64) lines
LLC_FIGS = tuple(s[0] for s in LP.LLC_REQ)
IMC_FIGS = ("imc_cas_rd", "imc_cas_wr")
Z95 = 1.96
# Path 1 (M holder) against Path 2 (I) with the same hint, ds s12.4.
P1_P2 = ((6, 20), (7, 21))

_T975 = (12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262,
         2.228, 2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101,
         2.093, 2.086, 2.080, 2.074, 2.069, 2.064, 2.060, 2.056, 2.052,
         2.048, 2.045, 2.042)


def t975(df):
    """Two-sided 95 % Student t quantile: the table to df 30, then coarse."""
    if df < 1:
        return math.nan
    if df <= 30:
        return _T975[df - 1]
    return 2.021 if df <= 40 else 2.000 if df <= 60 else 1.980 if df <= 120 else Z95


def op_expected(hint, mask_id):
    return PWP.OPCODE[(hint, 1 if mask_id == "full64" else 0)]


def finite(x):
    return isinstance(x, (int, float)) and math.isfinite(x)


# ---- result.rpt ------------------------------------------------------------
STROBE = re.compile(r"device write strobe: mask_id=(\S+) wstrb=(0x[0-9a-fA-F]+) "
                    r"write_bytes=(\d+) op_expected=(\S+) timing_mode=(\S+)")
HINTS = re.compile(r"device hints: rd=(\d+) wr=(\d+);")
WRITES = re.compile(r"device measured writes: timed=(\d+) pmon=(\d+) "
                    r"clst=(\d+) total=(\d+)")
TRIM = re.compile(r"calib cols = (\d+)%-trimmed")


def parse_h63_rpt(path):
    """The parent's parse_rpt, plus the strobe, hint, measured-write and trim
    lines H63 gates on."""
    p = R1.parse_rpt(path)
    try:
        text = pathlib.Path(path).read_text(errors="replace")
    except OSError:
        text = ""
    m = STROBE.search(text)
    p["strobe"] = (dict(mask_id=m.group(1), wstrb=m.group(2).lower(),
                        write_bytes=int(m.group(3)), op_expected=m.group(4),
                        timing_mode=m.group(5)) if m else None)
    m = HINTS.search(text)
    p["wr_hint_code"] = int(m.group(2)) if m else None
    m = WRITES.search(text)
    p["writes"] = (dict(zip(("timed", "pmon", "clst", "total"),
                            map(int, m.groups()))) if m else None)
    m = TRIM.search(text)
    p["trim_pct"] = int(m.group(1)) if m else None
    return p


# ---- raw_pmon.csv ----------------------------------------------------------
def load_dump(path):
    try:
        with open(path, newline="") as f:
            return list(csv.DictReader(f))
    except OSError:
        return []


def dump_stats(rows):
    """Group the dump into series keyed (kind, pass_idx | -1, figure, sock).
    A CHA figure belongs to one pass; a socket (M2M/iMC) figure is sampled in
    every pass window and pooled over all of them."""
    series, pairs, ops, arms, inst, names = {}, set(), set(), set(), set(), {}
    bad = 0
    for r in rows:
        try:
            rep, pidx = int(r["rep"]), int(r["pass_idx"])
            kind, fig, sock = r["kind"], r["figure"], int(r["socket"])
            work = int(r["work"])
            idle = int(r["idle"]) if r["idle"] != "" else None
            net = int(r["net_signed"]) if r["net_signed"] != "" else None
            op = int(r["ops"])
            wns, ins = float(r["work_ns"]), float(r["idle_ns"])
        except (KeyError, ValueError, TypeError):
            bad += 1
            continue
        key = (kind, pidx if kind == "cha" else -1, fig, sock)
        s = series.setdefault(key, dict(
            kind=kind, pass_name=r["pass"] if kind == "cha" else "all",
            slot=r["slot"], event=r["event"], umask=r["umask"], ext=r["ext"],
            instance=r["instance"], v=[]))
        s["v"].append((rep, pidx, work, idle, net, op, wns, ins))
        pairs.add((rep, pidx))
        ops.add(op)
        arms.add(r["idle_arm"])
        inst.add(r["instance"])
        if kind == "cha":
            names.setdefault(fig, set()).add(pidx)
    return dict(series=series, pairs=pairs, ops=ops, arms=arms,
                instances=inst, names=names,
                npass=len({p for _, p in pairs}),
                nrep=len({q for q, _ in pairs}), n=len(rows), bad=bad)


def trim_mean_clipped(nets, pct):
    """report.c trim_stats() over the CLIPPED per-rep nets: the old calib."""
    v = sorted(max(0, x) for x in nets)
    n = len(v)
    if not n:
        return math.nan
    drop = n * pct // 100
    lo, hi = drop, n - 1 - drop
    if hi < lo:
        lo, hi = 0, n - 1
    return sum(v[lo:hi + 1]) / (hi - lo + 1)


def _ports(d):
    """A tgen_pw_probe dict with int port keys (JSON turned them to str)."""
    if not d:
        return None
    out = dict(d)
    for f in ("pw_id", "wstrb", "witness", "pbeats"):
        out[f] = {int(k): v for k, v in (d.get(f) or {}).items()}
    return out


# ---- the per-call gates -----------------------------------------------------
def cell_gates(ent, meta, rpt, ds, v1):
    """-> the gates that fired ([] = valid).  Pure.
    @ent the plan entry (kind, mask_id, hint), @meta the call record (rc,
    dev_ready_after, probe_before/after), @rpt parse_h63_rpt(), @ds
    dump_stats(), @v1 the parent runner's resolved arguments."""
    fired = []

    def g(ok, name):
        if not ok:
            fired.append(name)

    write, mask = ent["kind"] == "write", ent["mask_id"]
    tests, iters = int(v1["tests"]), int(v1["iters"])
    reps, pin = int(v1["pmon_reps"]), int(v1["cha_pin"])
    bucket = rpt["bucket_n"]
    g(meta.get("rc") == 0 and rpt["done"], "G63_RC")
    g(meta.get("dev_ready_after") is not False, "G63_READY")

    st = rpt["strobe"]
    if write:
        wstrb, nbytes = PWP.MASKS[mask]
        g(st is not None and st["mask_id"] == mask
          and int(st["wstrb"], 16) == wstrb and st["write_bytes"] == nbytes
          and st["op_expected"] == op_expected(ent["hint"], mask)
          and st["timing_mode"] == "fenced"
          and rpt["wr_hint_code"] == HINT_CODE[ent["hint"]], "G63_RPT")
    else:
        g(st is None, "G63_RPT")

    w = rpt["writes"]
    if write:
        g(w is not None and w["timed"] == tests * iters
          and w["pmon"] == reps * ds["npass"] * bucket
          and w["clst"] == min(iters, CLST_MAX)
          and w["total"] == w["timed"] + w["pmon"] + w["clst"], "G63_WRITES")
    else:
        g(w is not None and w["total"] == 0, "G63_WRITES")

    b, a = _ports(meta.get("probe_before")), _ports(meta.get("probe_after"))
    d1 = d0 = None
    if b and a and all(p in b["pbeats"] and p in a["pbeats"] for p in (1, 0)):
        d1 = (int(a["pbeats"][1]) - int(b["pbeats"][1])) % PBEATS_MOD
        d0 = (int(a["pbeats"][0]) - int(b["pbeats"][0])) % PBEATS_MOD
    want = w["total"] if (w and write and mask != "full64") else 0
    g(d1 is not None and d1 == want and d0 == 0, "G63_PBEATS")
    if write and mask != "full64":
        g(a is not None and str(a["witness"].get(1, "")).lower()
          == "0x%016x" % PWP.MASKS[mask][0], "G63_WITNESS")
    g(b is not None and a is not None
      and all(x["wstrb"].get(p) == FULL for x in (b, a) for p in (1, 0)),
      "G63_BANKS")

    pas = rpt["bucket_pas"]
    g(rpt["home_cha"] == pin and bucket == int(v1["cha_bucket"])
      and len(pas) == bucket and len(set(pas)) == bucket, "G63_CHA")

    ser = ds["series"]
    cha = [s for k, s in ser.items() if k[0] == "cha"]
    xt = [k for k in ser if k[0] == "xtra"]
    want_pairs = {(r, p) for r in range(reps) for p in range(ds["npass"])}
    g(ds["n"] > 0 and ds["bad"] == 0 and ds["npass"] > 0
      and ds["pairs"] == want_pairs and ds["ops"] == {bucket}
      and ds["arms"] == {"duration_matched"}
      and ds["instances"] == {"C%d" % pin, "sock_sum"}
      and all(len(s["v"]) == reps for s in cha)
      and len(xt) == 2 * N_XTRA
      and all(len(ser[k]["v"]) == reps * ds["npass"] for k in xt)
      and all((k[0], k[1], k[2], 1 - k[3]) in ser for k in ser)
      and all(x[3] is not None and x[4] == x[2] - x[3]
              for s in ser.values() for x in s["v"]), "G63_RAW")

    have = {(k[2], k[3]) for k in ser if k[0] == "cha"}
    g(all((f, s) in have for f in LLC_FIGS for s in (0, 1)), "G63_SLOTS")

    pct, checked, bad = rpt["trim_pct"], 0, 0
    for fig, vals in rpt["figs"].items():
        pidx = ds["names"].get(fig)
        if not pidx:
            bad += 1                    # an rpt figure the dump does not carry
            continue
        if len(pidx) != 1 or pct is None or bucket <= 0:
            continue                    # one name in two passes: not checkable
        p = next(iter(pidx))
        for s in (0, 1):
            sr = ser.get(("cha", p, fig, s))
            if sr is None:
                bad += 1
                continue
            got = trim_mean_clipped([x[4] for x in sr["v"]], pct) / bucket
            checked += 1
            bad += abs(got - vals["s%d" % s][0]) > CALIB_TOL
    g(pct is not None and checked > 0 and bad == 0, "G63_CALIB")
    return fired


def parent_g1(ent, rpt):
    """The parent's G1 on the requester class, as the parent reads it (the
    rpt's calib column): (ins_per_op, 0/1), or (None, "") when absent."""
    cls = "PRQ_NON_IOSF" if ent["kind"] == "write" else "IA"
    v = rpt["figs"].get(R1.CLASSES[cls][1], {}).get("s1")
    if v is None:
        return None, ""
    return v[0], int(R1.INS_LO <= v[0] <= R1.INS_HI)


# ---- estimates ---------------------------------------------------------------
def est(v):
    """@v [(rep, pass, work, idle, net, ops, work_ns, idle_ns)] -> the signed
    per-op mean over the pairs, its spread and 95 % CI."""
    use = [x for x in v if x[4] is not None and x[5] > 0]
    per = [x[4] / x[5] for x in use]
    n = len(per)
    out = dict(n=n, mean=math.nan, sd=math.nan, sem=math.nan, lo=math.nan,
               hi=math.nan, median=math.nan, p10=math.nan, p90=math.nan,
               work=math.nan, idle=math.nan, net=math.nan, wns=math.nan,
               ins=math.nan)
    if not n:
        return out
    out.update(mean=statistics.fmean(per), median=statistics.median(per),
               work=statistics.fmean([x[2] for x in use]),
               idle=statistics.fmean([x[3] for x in use]),
               net=statistics.fmean([x[4] for x in use]),
               wns=statistics.fmean([x[6] for x in use]),
               ins=statistics.fmean([x[7] for x in use]))
    if n > 1:
        sd = statistics.stdev(per)
        t = t975(n - 1)
        out.update(sd=sd, sem=sd / math.sqrt(n))
        out.update(lo=out["mean"] - t * out["sem"], hi=out["mean"] + t * out["sem"])
        q = statistics.quantiles(per, n=10, method="inclusive")
        out.update(p10=q[0], p90=q[-1])
    return out


def count_call(lo, hi, kmax=8):
    """The integer whose +-0.5 band holds the whole CI, else `unresolved`.
    Never rounds a CI that straddles a band edge (s12.3)."""
    if not (finite(lo) and finite(hi)):
        return "unresolved"
    for k in range(kmax + 1):
        if k - 0.5 < lo and hi < k + 0.5:
            return str(k)
    return "unresolved"


def across(vals):
    """Across reps: mean of the rep means with a t CI over the reps."""
    vals = [x for x in vals if finite(x)]
    n = len(vals)
    out = dict(n=n, mean=math.nan, sd=math.nan, sem=math.nan, lo=math.nan,
               hi=math.nan, median=math.nan, mn=math.nan, mx=math.nan)
    if not n:
        return out
    out.update(mean=statistics.fmean(vals), median=statistics.median(vals),
               mn=min(vals), mx=max(vals))
    if n > 1:
        sd = statistics.stdev(vals)
        out.update(sd=sd, sem=sd / math.sqrt(n))
        out.update(lo=out["mean"] - t975(n - 1) * out["sem"],
                   hi=out["mean"] + t975(n - 1) * out["sem"])
    return out


def _r(x, nd=4):
    return round(x, nd) if finite(x) else ""


# ---- the whole run -------------------------------------------------------------
def _json(p):
    try:
        return json.loads(pathlib.Path(p).read_text())
    except (OSError, ValueError):
        return None


def load(h63):
    man = json.loads((h63 / "manifest.json").read_text())
    cells = {int(k): v for k, v in man["cells"].items()}
    out = []
    for ent in man["plan"]:
        d = h63 / ent["dir"]
        meta = _json(d / "cell.json")
        rpt = parse_h63_rpt(d / "result.rpt")
        rows = load_dump(d / "raw_pmon.csv")
        ds = dump_stats(rows)
        gates = cell_gates(ent, meta, rpt, ds, man["v1_args"]) if meta else ["G63_NOT_RUN"]
        out.append(dict(ent=ent, meta=meta, rpt=rpt, rows=rows, ds=ds, gates=gates))
    return man, cells, out


def canary_gate(loaded, old):
    """G-L2 (DA1/DA2) on the host canaries that ran, from the rpt's calib --
    the measure the 2026-09-03 reference run was taken in."""
    rows, present = [], set()
    for L in loaded:
        e, rpt = L["ent"], L["rpt"]
        if e["kind"] != "canary":
            continue
        present.add(e["base_corner"])
        if not rpt["done"]:
            continue
        for f in LP.CANARY_ENC:
            for s in ("s0", "s1"):
                if f in rpt["figs"]:
                    rows.append(dict({k: "" for k in RL.SCHEMA}, corner=e["base_corner"],
                                     figure=f, rep=str(e["rep"]), sock=s.upper(),
                                     net_per_op=rpt["figs"][f][s][0],
                                     pmon_idle=rpt["pmon_idle"]))
    if not present:
        return False, [], set()
    void, table = RL.gate_h(rows, old, corners=sorted(present))
    return void, table, {t[0] for t in table if t[5] != "ok"}


def reduce(run_dir, old_dir=None, write=True):
    run_dir = pathlib.Path(run_dir)
    h63 = run_dir / "H63" if (run_dir / "H63").is_dir() else run_dir
    man, cells, loaded = load(h63)
    stage = man["stage"]
    old = RL.old_canary(old_dir or (REPO / LP.OLD_RUN))
    void, canary_table, bad_corners = canary_gate(loaded, old)

    def replabel(e):
        return "pilot" if stage == "pilot" else str(e["rep"])

    rows, summ, per = [], [], {}
    for L in loaded:
        e, rpt, ds = L["ent"], L["rpt"], L["ds"]
        c = cells[e["cid"]]
        canary = e["kind"] == "canary"
        valid = not L["gates"]
        ins, gins = parent_g1(e, rpt)
        hint, mask = e["hint"], e["mask_id"]
        wstrb_hex = "NA" if canary else "0x%016x" % PWP.MASKS[mask][0]
        wbytes = "NA" if canary else PWP.MASKS[mask][1]
        opx = "host_%s" % c[8] if canary else op_expected(hint, mask)
        label = "canary" if canary else LABEL[(hint, mask)]
        gcan = "n/a" if not canary else ("fail" if e["base_corner"] in bad_corners else "pass")
        quot = int(valid and not void and stage == "full"
                   and (not canary or gcan == "pass"))
        for key in sorted(ds["series"], key=lambda k: (k[0], k[1], k[2], k[3])):
            kind, pidx, fig, sock = key
            s = ds["series"][key]
            E = est(s["v"])
            calib = None
            if kind == "cha" and len(ds["names"].get(fig, ())) == 1:
                calib = rpt["figs"].get(fig, {}).get("s%d" % sock, (None,))[0]
            method = ("signed_pair_mean;pinned_cha" if kind == "cha"
                      else "signed_pair_mean;socket_sum_all_pass_windows")
            rows.append(dict(
                {k: "" for k in SCHEMA}, block="H63",
                corner="%s@%s" % (e["base_corner"], mask), figure=fig, bar=c[2],
                path=c[3], requester="device" if c[7] == "CXL" else c[7],
                opcode=opx, holder="none" if c[6] == "I" else "%s_%s" % (c[5], c[6]),
                home=c[4], rep=replabel(e), slot=s["slot"], event=s["event"],
                umask=s["umask"], xtra=s["ext"], sock="S%d" % sock,
                cha_index=s["instance"], work=_r(E["work"], 3), idle=_r(E["idle"], 3),
                net=_r(E["net"], 3), net_per_op=_r(E["mean"]), ops=rpt["bucket_n"],
                pmon_idle=rpt["pmon_idle"], gate_ins=gins, gate_canary=gcan,
                quotable=quot, schema_version=SCHEMA_VERSION,
                base_corner=e["base_corner"], mask_id=mask, wstrb_hex=wstrb_hex,
                write_bytes=wbytes, op_expected=opx, estimate_method=method,
                **{"pass": s["pass_name"]}))
            summ.append(dict(
                stage=stage, mask_id=mask, label=label, base_corner=e["base_corner"],
                path=c[3], hint=hint, op_expected=opx, kind=kind, figure=fig,
                sock="S%d" % sock, instance=s["instance"], rep=replabel(e), n=E["n"],
                mean_per_op=_r(E["mean"]), sd_per_op=_r(E["sd"]),
                sem_per_op=_r(E["sem"]), ci95_lo=_r(E["lo"]), ci95_hi=_r(E["hi"]),
                median_per_op=_r(E["median"]), p10_per_op=_r(E["p10"]),
                p90_per_op=_r(E["p90"]), rep_min="", rep_max="",
                work_mean=_r(E["work"], 3), idle_mean=_r(E["idle"], 3),
                net_mean=_r(E["net"], 3), work_ns_mean=_r(E["wns"], 1),
                idle_ns_mean=_r(E["ins"], 1),
                calib_rpt="" if calib is None else calib,
                count_call=count_call(E["lo"], E["hi"]), valid=int(valid),
                gates="+".join(L["gates"]), ins_per_op="" if ins is None else ins,
                gate_ins=gins, **{"pass": s["pass_name"]}))
            per[(e["cid"], mask, e["rep"], kind, pidx, fig, sock)] = (E, valid, s["pass_name"])

    # across reps (a formal stage only; a pilot has one rep by construction)
    if stage == "full":
        groups = {}
        for (cid, mask, rep, kind, pidx, fig, sock), (E, valid, pname) in per.items():
            groups.setdefault((cid, mask, kind, pidx, fig, sock), []).append((rep, E, valid, pname))
        byid = {L["ent"]["cid"]: L["ent"] for L in loaded}
        for (cid, mask, kind, pidx, fig, sock), lst in sorted(groups.items()):
            good = [E for _, E, v, _ in lst if v]
            A = across([E["mean"] for E in good])
            calls = {count_call(E["lo"], E["hi"]) for E in good}
            e, c = byid[cid], cells[cid]
            canary = e["kind"] == "canary"
            summ.append(dict(
                {k: "" for k in SUMMARY}, stage=stage, mask_id=mask,
                label="canary" if canary else LABEL[(e["hint"], mask)],
                base_corner=e["base_corner"], path=c[3], hint=e["hint"],
                op_expected="host_%s" % c[8] if canary else op_expected(e["hint"], mask),
                kind=kind, figure=fig, sock="S%d" % sock, rep="all", n=A["n"],
                mean_per_op=_r(A["mean"]), sd_per_op=_r(A["sd"]),
                sem_per_op=_r(A["sem"]), ci95_lo=_r(A["lo"]), ci95_hi=_r(A["hi"]),
                median_per_op=_r(A["median"]), rep_min=_r(A["mn"]),
                rep_max=_r(A["mx"]),
                count_call=(calls.pop() if len(calls) == 1 and len(good) == len(lst)
                            else "unresolved"),
                valid=int(len(good) == len(lst) and bool(good)),
                **{"pass": lst[0][3]}))
    comp = compare(stage, per, loaded, cells)

    check = dict(
        stage=stage, run_id=man.get("run_id"), cells=len(loaded),
        valid=sum(not L["gates"] for L in loaded),
        invalid={L["ent"]["dir"]: L["gates"] for L in loaded if L["gates"]},
        run_void=void, gl0=man.get("gl0"), byte_gate_ok=man.get("byte_gate_ok"),
        banks_full64_after=man.get("banks_full64_after"),
        status=man.get("status"))
    check["pass"] = bool(check["cells"] and check["valid"] == check["cells"]
                         and not void and check["gl0"] == "pass"
                         and check["byte_gate_ok"] is True
                         and check["banks_full64_after"] is True
                         and check["status"] == "complete")
    if write:
        _csv(h63 / "result_h63.csv", SCHEMA, rows)
        _csv(h63 / "summary_h63.csv", SUMMARY, summ)
        _csv(h63 / "compare_h63.csv", COMPARE, comp)
        _write_raw(h63 / "raw_pmon.csv", loaded, replabel)
        (h63 / "check.json").write_text(json.dumps(check, indent=1) + "\n")
        (h63 / "report_h63.txt").write_text(
            _report(man, loaded, void, canary_table, summ, comp, check))
    return dict(rows=len(rows), summary=summ, compare=comp, check=check,
                canary=canary_table)


def _pairdiff(Ea, Eb):
    diff = Ea["mean"] - Eb["mean"]
    se = math.sqrt(Ea["sem"] ** 2 + Eb["sem"] ** 2) if finite(Ea["sem"]) and finite(Eb["sem"]) else math.nan
    return diff, se


def compare(stage, per, loaded, cells):
    """ds s12.4: lo63 - full64 on the same (path, hint, rep, socket, figure),
    and Path 1 - Path 2 on the same (hint, mask, rep, socket, figure).
    Per rep: the normal-approximation CI of a difference of two pair means.
    Across reps: the mean of the per-rep differences, a t CI over reps, and
    whether every rep's CI excludes 0 on the same side."""
    out = []
    ents = {}
    for L in loaded:
        ents.setdefault(L["ent"]["cid"], L["ent"])

    def emit(kind_cmp, a_key, b_key, meta):
        a_cid, a_mask = a_key
        b_cid, b_mask = b_key
        reps = sorted({k[2] for k in per if k[0] == a_cid})
        figs = sorted({(k[3], k[4], k[5], k[6]) for k in per if k[0] == a_cid and k[1] == a_mask})
        for kind, pidx, fig, sock in figs:
            rep_rows = []
            for rep in reps:
                A = per.get((a_cid, a_mask, rep, kind, pidx, fig, sock))
                B = per.get((b_cid, b_mask, rep, kind, pidx, fig, sock))
                if not A or not B:
                    continue
                (Ea, va, pname), (Eb, vb, _) = A, B
                d, se = _pairdiff(Ea, Eb)
                ok = va and vb
                lo, hi = (d - Z95 * se, d + Z95 * se) if finite(se) else (math.nan, math.nan)
                rep_rows.append((d, lo, hi, ok))
                out.append(dict(
                    {k: "" for k in COMPARE}, stage=stage, comparison=kind_cmp,
                    a=ents[a_cid]["base_corner"] + "@" + a_mask,
                    b=ents[b_cid]["base_corner"] + "@" + b_mask, kind=kind,
                    figure=fig, sock="S%d" % sock,
                    rep="pilot" if stage == "pilot" else str(rep),
                    n=min(Ea["n"], Eb["n"]), diff=_r(d), se=_r(se),
                    ci95_lo=_r(lo), ci95_hi=_r(hi),
                    status="ok" if ok else "invalid_side",
                    **dict(meta, **{"pass": pname})))
            good = [r for r in rep_rows if r[3]]
            if stage == "full" and good:
                A = across([r[0] for r in good])
                side = ("pos" if all(r[1] > 0 for r in good) else
                        "neg" if all(r[2] < 0 for r in good) else "no")
                out.append(dict(
                    {k: "" for k in COMPARE}, stage=stage, comparison=kind_cmp,
                    a=ents[a_cid]["base_corner"] + "@" + a_mask,
                    b=ents[b_cid]["base_corner"] + "@" + b_mask, kind=kind,
                    figure=fig, sock="S%d" % sock, rep="all", n=A["n"],
                    diff=_r(A["mean"]), se=_r(A["sem"]), ci95_lo=_r(A["lo"]),
                    ci95_hi=_r(A["hi"]), rep_min=_r(A["mn"]), rep_max=_r(A["mx"]),
                    same_sign_all=side,
                    status="ok" if len(good) == len(rep_rows) else "partial",
                    **dict(meta, **{"pass": pname})))

    for cid, e in sorted(ents.items()):
        if e["kind"] != "write":
            continue
        emit("lo63_minus_full64", (cid, "lo63"), (cid, "full64"),
             dict(path=cells[cid][3], hint=e["hint"], mask_id="lo63-full64"))
    for a, b in P1_P2:
        if a in ents and b in ents:
            for m in ("lo63", "full64"):
                emit("path1_minus_path2", (a, m), (b, m),
                     dict(path="1-2", hint=ents[a]["hint"], mask_id=m))
    return out


def _csv(path, fields, rows):
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(rows)


def _write_raw(path, loaded, replabel):
    head = None
    with open(path, "w", newline="") as f:
        w = None
        for L in loaded:
            if not L["rows"]:
                continue
            if w is None:
                head = ["mask_id", "base_corner", "cell_rep"] + list(L["rows"][0].keys())
                w = csv.DictWriter(f, fieldnames=head)
                w.writeheader()
            e = L["ent"]
            for r in L["rows"]:
                w.writerow(dict(r, mask_id=e["mask_id"], base_corner=e["base_corner"],
                                cell_rep=replabel(e)))
        if w is None:
            f.write("empty\n")


def _fmt(x, nd=2):
    try:
        x = float(x)
    except (TypeError, ValueError):
        return "   -  "
    return ("%*.*f" % (6, nd, x)) if math.isfinite(x) else "  nan "


def _report(man, loaded, void, canary_table, summ, comp, check):
    stage = man["stage"]
    L = ["llc_breakdown_counters H63 -- stage %s, run %s" % (stage, man.get("run_id")), ""]
    L.append("verdict: %s   cells %d, valid %d   G-L0 %s   byte gate %s   "
             "banks full64 after %s   status %s" % (
                 "PASS" if check["pass"] else "NOT PASSED", check["cells"],
                 check["valid"], check["gl0"], check["byte_gate_ok"],
                 check["banks_full64_after"], check["status"]))
    for d, g in sorted(check["invalid"].items()):
        L.append("  INVALID %-40s %s" % (d, "+".join(g)))
    L.append("G-L2 on the canaries that ran: %s" % ("RUN VOID" if void else "pass"))
    for t in canary_table:
        L.append("  %-14s %-13s %s new=%s old=%s %s" % (
            t[0], t[1], t[2], "" if t[3] is None else "%.3f" % t[3],
            "" if t[4] is None else "%.3f" % t[4], t[5]))
    L += ["", "signed net per op: the pinned CHA (llc_*), the socket sum "
          "(imc_*); mean [95% CI] over the PMON pairs of one call;",
          "'all' = across reps (t CI over the rep means); call = the integer "
          "whose +-0.5 band holds the whole CI, else unresolved.", ""]
    want = LLC_FIGS + IMC_FIGS
    idx = {}
    for s in summ:
        idx.setdefault((s["base_corner"], s["mask_id"], s["figure"], s["sock"]), []).append(s)
    corners = []
    for Lc in loaded:
        e = Lc["ent"]
        if e["kind"] == "write" and e["base_corner"] not in [c for c, _ in corners]:
            corners.append((e["base_corner"], e["path"]))
    for path in (1, 2, 3, 4):
        cs = [c for c, p in corners if p == path]
        if not cs:
            continue
        L.append("Path %d" % path)
        for base in cs:
            hint = base.rsplit("-", 1)[-1]
            for mask in ("lo63", "full64"):
                lab = "%-4s %-8s" % (LABEL[(hint, mask)], op_expected(hint, mask))
                for fig in want:
                    for sock in ("S0", "S1"):
                        ss = idx.get((base, mask, fig, sock), [])
                        if not ss:
                            continue
                        reps = [s for s in ss if s["rep"] != "all"]
                        allr = [s for s in ss if s["rep"] == "all"]
                        txt = "  ".join("r%s %s [%s,%s]%s" % (
                            s["rep"], _fmt(s["mean_per_op"]), _fmt(s["ci95_lo"]).strip(),
                            _fmt(s["ci95_hi"]).strip(), "" if s["valid"] else "!")
                            for s in reps)
                        if allr:
                            a = allr[0]
                            txt += "  | all %s [%s,%s] call=%s" % (
                                _fmt(a["mean_per_op"]), _fmt(a["ci95_lo"]).strip(),
                                _fmt(a["ci95_hi"]).strip(), a["count_call"])
                        else:
                            txt += "  | call=%s" % reps[0]["count_call"]
                        L.append("  %s %-20s %s  %s" % (lab, fig, sock, txt))
        L.append("")
    L.append("comparisons (ds s12.4) on the four llc_req slots and iMC CAS; "
             "'all' rows only where the stage has 3 reps")
    for r in comp:
        if r["figure"] not in want:
            continue
        if stage == "full" and r["rep"] != "all":
            continue
        L.append("  %-17s %-26s - %-26s %-20s %s  d=%s [%s,%s] %s%s" % (
            r["comparison"], r["a"], r["b"], r["figure"], r["sock"],
            _fmt(r["diff"]), _fmt(r["ci95_lo"]).strip(), _fmt(r["ci95_hi"]).strip(),
            r["status"], (" same_sign=%s" % r["same_sign_all"]) if r["same_sign_all"] else ""))
    L += ["", "'!' marks a call whose gates fired; its numbers are kept, not quoted.",
          "llc_wr_local and llc_wr_manual_local are two filters of one lookup "
          "class: never add them (s12.4)."]
    return "\n".join(L) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--old-run", default=None)
    a = ap.parse_args(argv)
    s = reduce(a.run_dir, a.old_run)
    print(json.dumps(dict(rows=s["rows"], check=s["check"]), indent=1))
    return 0 if s["check"]["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
