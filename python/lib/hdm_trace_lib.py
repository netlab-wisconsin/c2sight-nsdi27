#!/usr/bin/env python3
"""hdm_trace_lib — shared loader + DATA/OTHER/NOADDR classifier + per-op window
builder for the unified CLST+HDM+TGEN event trace (trace_<corner>.csv).

Address classes (device-offset HDM line space; on this build == CXL PA>>6):
  DATA   : AR/AW whose line is inside the test page [base, base+64)
  OTHER  : AR/AW whose line is outside the test page (candidate separate dir)
  NOADDR : R/B response beats (addr=0x0 on the bus); class via matching id if needed

Trace CSV columns (clst_mon_dump_trace, src/clst_mon.c):
  legacy(8): ts_cycles,ts_ns,source,sub,dir,addr,detail,seq
  new(9)   : ts_cycles,ts_ns,source,sub,dir,addr,detail,seq,id
"""
import csv, glob, os, bisect

LINES_PER_PAGE = 64


def load_trace(path):
    """list of dict rows: ts(int cycles), ns(float), source(str), sub(int),
    dir(int), addr(int), detail(str), phase(str=detail.split()[0]), seq(int),
    id(int|None). Handles both the legacy 8-col and the new 9-col layout."""
    out = []
    with open(path) as f:
        rd = csv.reader(f)
        header = next(rd, None)
        has_id = header is not None and len(header) >= 9 and header[8].strip() == "id"
        for r in rd:
            if len(r) < 8:
                continue
            try:
                ts = int(r[0]); addr = int(r[5], 16)
            except ValueError:
                continue
            detail = r[6]
            rid = None
            if has_id and len(r) >= 9 and r[8].strip().lstrip("-").isdigit():
                rid = int(r[8])
            out.append(dict(
                ts=ts, ns=float(r[1]), source=r[2], sub=int(r[3]), dir=int(r[4]),
                addr=addr, detail=detail,
                phase=detail.split()[0] if detail else "",
                seq=int(r[7]) if r[7].strip().lstrip("-").isdigit() else 0,
                id=rid))
    return out


def page_base(rundir):
    """test page base LINE addr from run.log 'test_line_addr=0x..'."""
    rl = os.path.join(rundir, "run.log")
    if not os.path.isfile(rl):
        return None
    for ln in open(rl, errors="replace"):
        if "test_line_addr=0x" in ln:
            return int(ln.split("test_line_addr=0x")[1].split()[0], 16)
    return None


def find_trace(rundir):
    g = glob.glob(os.path.join(rundir, "trace_*.csv"))
    return g[0] if g else None


def hdm_beats(rows):
    """HDM rows in ts order (carry a phase: AR/R/AW/B)."""
    return sorted([r for r in rows if r["source"] == "HDM"], key=lambda r: r["ts"])


def classify(beat, base):
    """DATA / OTHER / NOADDR for one HDM beat."""
    ph = beat["phase"]
    if ph in ("R", "B"):
        return "NOADDR"
    on = base is not None and base <= beat["addr"] < base + LINES_PER_PAGE
    return "DATA" if on else "OTHER"


def device_op_windows(rows, slack=64):
    """device op windows from TGEN issue->complete (TGEN is serial: each issue is
    closed by the next complete). Returns list of dict:
    idx, t0, t1(=complete+slack), addr(op line), dir(0/1), hint(int|None), detail."""
    tgen = [r for r in rows if r["source"] == "TGEN"]
    issues = sorted([r for r in tgen if r["detail"].startswith("issue")],
                    key=lambda r: r["ts"])
    comps = sorted([r for r in tgen if r["detail"].startswith("complete")],
                   key=lambda r: r["ts"])
    cts = [c["ts"] for c in comps]
    wins = []
    for i, iss in enumerate(issues):
        j = bisect.bisect_left(cts, iss["ts"])
        if j >= len(comps):
            continue
        hint = None
        for tok in iss["detail"].split():
            if tok.startswith("hint=0x"):
                hint = int(tok.split("=")[1], 16)
        wins.append(dict(idx=i, t0=iss["ts"], t1=comps[j]["ts"] + slack,
                         addr=iss["addr"], dir=iss["dir"], hint=hint,
                         detail=iss["detail"]))
    return wins


def host_op_windows(rundir, corner):
    """host op windows from host_win_<corner>.csv (FPGA timer cycles).
    addr is returned as a LINE addr (pa>>6) to match HDM device-offset space."""
    p = os.path.join(rundir, "host_win_%s.csv" % corner)
    if not os.path.isfile(p):
        return []
    wins = []
    with open(p) as f:
        for row in csv.DictReader(f):
            wins.append(dict(idx=int(row["op_idx"]),
                             t0=int(row["t_start_cycles"]),
                             t1=int(row["t_end_cycles"]),
                             addr=int(row["pa"], 16) >> 6))
    return wins


def load_phases(rundir, corner):
    """phase boundaries from phases_<corner>.csv (Phase 2). Returns
    {phase: (t_start, t_end)}; empty dict if the file is absent."""
    p = os.path.join(rundir, "phases_%s.csv" % corner)
    if not os.path.isfile(p):
        return {}
    out = {}
    with open(p) as f:
        for row in csv.DictReader(f):
            out[row["phase"]] = (int(row["t_start_cycles"]), int(row["t_end_cycles"]))
    return out


def beats_in_window(beats, t0, t1):
    """beats with t0 <= ts <= t1 (beats must be ts-sorted, e.g. hdm_beats())."""
    ts = [b["ts"] for b in beats]
    lo = bisect.bisect_left(ts, t0)
    hi = bisect.bisect_right(ts, t1)
    return beats[lo:hi]


def phase_of(ts, phases):
    """which phase a timestamp falls in (or 'unknown')."""
    for name, (a, b) in phases.items():
        if a <= ts <= b:
            return name
    return "unknown"
