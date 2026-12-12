"""Reducers for the partial-write remeasurement (schema v2).

Methodology: doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md §5.
Pure: each function reads what an actor wrote plus the cell it was asked to
run, and returns ONE schema-v2 row with the gates that fired. No hardware.
Pinned by tests/unit/test_partial_write_paths.py.

THE RULE EVERY REDUCER HERE FOLLOWS: a number in a row is a number an actor
MEASURED. The 09-10 reducer wrote the planned sample count into
issued/completed and `rep_setup_s` into `drain_s`; both are gone. What the
actor did not measure is NA, and a count that disagrees with the plan is a
gate, not a correction.

PER PORT, NEVER SUMMED. A two-port row is checked port by port -- AW = W = B,
PBEATS equal to that port's writes (partial) or zero (full64), witness equal
to the mask -- because a row where one port fell back to full line and the
other carried the rest passes every aggregate check.
"""
import csv
import math
import re
import statistics
import sys
from pathlib import Path

# No numpy: the campaign runs under `sudo python3`, the system interpreter.

try:
    from . import plan as P
except ImportError:
    import plan as P

REPO = Path(__file__).resolve().parents[3]
NAN = float("nan")
PBEATS_MOD = 1 << 48


def number(d, key, default=NAN):
    try:
        return float(d[key])
    except (KeyError, ValueError, TypeError):
        return default


def finite(x):
    return isinstance(x, (int, float)) and math.isfinite(x)


def notes_dict(row):
    return dict(kv.split("=", 1)
                for kv in (row or {}).get("notes", "").split(";") if "=" in kv)


def blank_row(c):
    r = {k: "" for k in P.FIELDS}
    for k in P.FIELDS:
        if k in c:
            r[k] = c[k]
    return r


def finish(r):
    return {k: ("NA" if isinstance(v, float) and not math.isfinite(v) else v)
            for k, v in r.items()}


class Gates:
    def __init__(self):
        self.fired = []

    def __call__(self, ok, name):
        if not ok:
            self.fired.append(name)

    def mask(self):
        return "+".join(self.fired)


# ---------------------------------------------------------------- probe text
def parse_probe(text):
    """`bin/tgen_pw_probe` output -> the two banks, the IDs and the tag."""
    out = dict(timestamp="NA", pw_id={}, wstrb={}, witness={}, pbeats={},
               ok="SUPPORTED" in (text or ""))
    for line in (text or "").splitlines():
        m = re.match(r"\s*RTL TIMESTAMP\s*:\s*(0x[0-9a-fA-F]+)", line)
        if m:
            out["timestamp"] = m.group(1)
        m = re.match(r"\s*TGEN_PW_ID p([01])\s*:\s*(0x[0-9a-fA-F]+)", line)
        if m:
            out["pw_id"][int(m.group(1))] = m.group(2)
        m = re.match(r"\s*port ([01])\s*:\s*wstrb=(0x[0-9a-fA-F]+).*?"
                     r"witness=(0x[0-9a-fA-F]+)\s+pbeats=(\d+)", line)
        if m:
            p = int(m.group(1))
            out["wstrb"][p] = m.group(2).lower()
            out["witness"][p] = m.group(3).lower()
            out["pbeats"][p] = int(m.group(4))
    return out


# ---------------------------------------------------------------- bandwidth
def link_util(perf_text, active, hdm, gate):
    """TX/RX flit utilisation of a STREAM cell from the CXL CM box, with the
    device_op_saturation gates. The process-level count is an upper bound on
    anything but a stream, so repeat cells never reach this."""
    sys.path.insert(0, str(REPO / "python/experiments/device_bw_ceiling"))
    import run_device_bw_ceiling as D
    vals = D.parse_perf(perf_text)
    pwall = D.perf_wall_s(perf_text)
    v = {k: vals.get(ev) for k, ev in D.CXLCM_EVENTS}
    ok = all(x is not None and math.isfinite(x) for x in v.values())
    pct = [float(f[4]) for line in perf_text.splitlines()
           if len(f := line.split(";")) >= 5 and f[2] in vals]
    gate(ok and len(pct) == len(D.CXLCM_EVENTS) and min(pct, default=0) >= 99.9,
         "G_PERF")
    tx = rx = NAN
    if ok:
        gate(pwall > 0 and 1.7e9 <= v["cm_clockticks"] / pwall <= 2.2e9,
             "G_CLK")
        gate(v["txc_valid"] > 0 and abs(v["txc_valid"] - v["txc_prot"]
                                        - v["txc_ctrl"]) <= .01 * v["txc_valid"],
             "G_FLIT_ID")
        if active > 0:
            tx = v["txc_valid"] / active / D.F_LINK
            rx = v["rxc_valid"] / active / D.F_LINK
        if not hdm:
            gate(max(tx, rx) <= 1.02, "G_LINK")
    return tx, rx


def reduce_bw(c, row, rc, ready, perf_text, source):
    """One bandwidth cell -> one row. See the module docstring for the rule."""
    n = notes_dict(row)
    stream = c["placement"] == "stream"
    partial = c["mask_id"] != "full64"
    hdm = c["target_kind"] == "hdm"
    issued, done = number(row or {}, "issued_ops"), number(row or {},
                                                            "completed_ops")
    active = number(n, "hw_s")
    wall = number(n, "wall_s" if stream else "rep_wall_s")
    wb = c["write_bytes"]
    g = Gates()

    g(rc == 0 and number(n, "err") == 0, "G_RC")
    g(issued == done == P.expected_ops(c), "G_OPS")
    g(n.get("bstat_ok") == "1" and "bstat_identities" not in n
      and number(n, "bstat_ops_done") == done, "G_BSTAT")
    # Per port: AW = W = B, the two ports sum to the completed ops, an idle
    # port is silent and a two-port row really engaged port 0.
    fire = {}
    ports_ok = True
    for p in (1, 0):
        aw, w, b = (number(n, "bstat_p%d_%s_fire" % (p, ch), 0)
                    for ch in ("aw", "w", "b"))
        fire[p] = b
        ports_ok &= aw == w == b
    if c["ports"] == 1:
        ports_ok &= fire[0] == 0
    else:
        ports_ok &= fire[0] > 0 and fire[1] > 0 and n.get("bstat_p0") == "engaged"
    ports_ok &= fire[1] + fire[0] == done
    g(ports_ok, "G_PORTFIRE")
    g(n.get("hugetlb") == "1" and number(n, "node") == float(c["home_node"])
      and number(n, "target_hdm") == int(hdm) and n.get("d2h_bypass") == "0",
      "G_PA")

    # G_MASK, on the W handshake and per port (ds §5 "实际 mask").
    g(n.get("mask_id") == c["mask_id"], "G_MASK_ID")
    g(n.get("pw_ok") == "1", "G_MASK_CAP")
    pb = {p: number(n, "pw_pbeats_p%d" % p) for p in (1, 0)}
    if partial:
        g(all(pb[p] == fire[p] for p in (1, 0)), "G_MASK_BEATS")
        g(all(n.get("pw_witness_p%d" % p, "").lower() == c["wstrb_hex"].lower()
              for p in (1, 0) if fire[p] > 0), "G_MASK_WITNESS")
    else:
        # A full-line control must show ZERO partial beats on BOTH ports:
        # otherwise it silently absorbed a leaked sticky mask.
        g(pb[1] == 0 and pb[0] == 0, "G_MASK_BEATS")

    if c["placement"] in ("shard", "split"):
        g(number(n, "src_placed_frac") == 1
          and number(n, "src_placed") == c["window_bytes"], "G_PLACE")
    if not stream:
        g(n.get("imc_bracket") in ("work", "per_pass")
          and number(n, "imc_passes") == c["rounds"], "G_IMC")
    if hdm:
        g(n.get("dev_flush_post") == "ok", "G_FLUSH")
    g(ready, "G_IDLE")
    g(finite(active) and active > 0 and finite(wall) and wall > 0
      and active <= wall * 1.01, "G_FRAME")
    if stream and not c.get("rate_probe"):
        g(active >= 1, "G_SHORT")

    tx = rx = NAN
    if stream and perf_text is not None:
        tx, rx = link_util(perf_text, active, hdm, g)

    ok_a = finite(active) and active > 0
    ok_w = finite(wall) and wall > 0
    r = blank_row(c)
    r.update(
        issued_ops=issued, completed_ops=done, barrier_ops=0,
        active_s=active, wall_s=wall,
        # bw_run has no separate drain frame: the FPGA task timer already ends
        # at the last B. NA, never the rebuild time.
        drain_s=NAN,
        duty=active / wall if ok_a and ok_w else NAN,
        achieved_mops=done / active / 1e6 if ok_a else NAN,
        useful_GBps=done * wb / active / 1e9 if ok_a else NAN,
        line_equiv_GBps=done * 64 / active / 1e9 if ok_a else NAN,
        wall_useful_GBps=done * wb / wall / 1e9 if ok_w else NAN,
        p1_stall=number(n, "bstat_p1_aw_stall_frac"),
        p0_stall=number(n, "bstat_p0_aw_stall_frac"),
        link_util_tx=NAN if hdm else tx, link_util_rx=NAN if hdm else rx,
        # bw_run prints CAS TOTALS (imc_cas_rd / imc_cas_wr) over the passes
        # it bracketed and a per-op figure for reads only; the per-op write
        # count is derived here from the same total. On an HDM target these
        # are the socket's host iMCs, not the HDM media.
        imc_rd_per_op=(number(n, "imc_cas_rd") / done
                       if finite(done) and done > 0 else NAN),
        imc_wr_per_op=(number(n, "imc_cas_wr") / done
                       if finite(done) and done > 0 else NAN),
        lat_p50_ns=NAN, lat_p95_ns=NAN, lat_p99_ns=NAN,
        bytes_checked=NAN, byte_mismatches=NAN,
        pw_witness_p1=n.get("pw_witness_p1", "NA"),
        pw_witness_p0=n.get("pw_witness_p0", "NA"),
        pw_pbeats_p1=pb[1], pw_pbeats_p0=pb[0],
        completed_p1=fire[1], completed_p0=fire[0],
        actual_samples=NAN,
        gate_mask=g.mask(), valid=int(not g.fired), rc=rc,
        source_raw=str(source))
    for k in ("completed_p1", "completed_p0", "pw_pbeats_p1", "pw_pbeats_p0",
              "issued_ops", "completed_ops"):
        if finite(r[k]):
            r[k] = int(r[k])
    return finish(r)


# ------------------------------------------------------------ timer (trace)
def reduce_timer(c, row, rc, ready, source):
    """One serialized, traced, one-port cold stream: the AW->B distribution
    from the TGEN issue/complete trace, for comparison with the latency
    actor's per-op TASK cycles on the same topology/hint/mask."""
    n = notes_dict(row)
    g = Gates()
    issued, done = number(row or {}, "issued_ops"), number(row or {},
                                                            "completed_ops")
    active = number(n, "hw_s")
    pct = [number(row or {}, "p%d_issue_complete_ns" % q) for q in (50, 95, 99)]
    partial = c["mask_id"] != "full64"
    g(rc == 0 and number(n, "err") == 0, "G_RC")
    g(issued == done == c["window_bytes"] // 64, "G_OPS")
    g(finite(pct[0]) and pct[0] > 0, "G_TRACE")
    g(n.get("mask_id") == c["mask_id"] and n.get("pw_ok") == "1", "G_MASK_ID")
    g(number(n, "pw_pbeats_p1") == (done if partial else 0)
      and number(n, "pw_pbeats_p0") == 0, "G_MASK_BEATS")
    g(number(n, "target_hdm") == 0 and n.get("d2h_bypass") == "0", "G_PA")
    g(ready, "G_IDLE")
    r = blank_row(c)
    r.update({k: NAN for k in (
        "wall_s", "drain_s", "duty", "useful_GBps", "line_equiv_GBps",
        "wall_useful_GBps", "p0_stall", "link_util_tx", "link_util_rx",
        "imc_rd_per_op", "imc_wr_per_op", "bytes_checked",
        "byte_mismatches")})
    r.update(issued_ops=issued, completed_ops=done, barrier_ops=0,
             active_s=active,
             achieved_mops=done / active / 1e6 if finite(active) and active > 0
             else NAN,
             p1_stall=number(n, "bstat_p1_aw_stall_frac"),
             lat_p50_ns=pct[0], lat_p95_ns=pct[1], lat_p99_ns=pct[2],
             pw_witness_p1=n.get("pw_witness_p1", "NA"),
             pw_witness_p0=n.get("pw_witness_p0", "NA"),
             pw_pbeats_p1=number(n, "pw_pbeats_p1"),
             pw_pbeats_p0=number(n, "pw_pbeats_p0"),
             completed_p1=done, completed_p0=0,
             actual_samples=number(n, "trace_pairs"),
             gate_mask=g.mask(), valid=int(not g.fired), rc=rc,
             source_raw=str(source))
    return finish(r)


# ------------------------------------------------------------------ latency
def reduce_lat(c, out_dir, rc, ready, stdout, before, after, source):
    """One latency cell. Every sample is one device write timed by its own
    traffic-generator task (--dev-batch off), so the percentiles are over
    single ops, not over page means."""
    out_dir = Path(out_dir)
    g = Gates()
    rows = []
    if (out_dir / "latencies.csv").exists():
        with (out_dir / "latencies.csv").open() as f:
            rows = list(csv.DictReader(f))
    # The actor's own report is result.rpt; it prints PLAN lines only on
    # --dry-run, so every identity check reads the report plus stdout.
    report = ((out_dir / "result.rpt").read_text(errors="replace")
              if (out_dir / "result.rpt").exists() else "")
    stdout = stdout or ""
    text = report + "\n" + stdout
    nrow = len(rows)
    cyc = [int(r["latency_ticks"]) for r in rows]
    ns = [x * 1e9 / P.FPGA_HZ for x in cyc]
    m = re.search(r"CASE .*?samples=(\d+).*?status=OK", stdout)

    g(rc == 0 and m is not None, "G_RC")
    g(ready, "G_IDLE")
    g(nrow == c["samples"] and int(m.group(1) if m else -1) == nrow
      and all(r["status"] == "ok" and r["timing_source"] == "fpga"
              for r in rows), "G_SAMPLES")
    g(("mask_id=%s " % c["mask_id"]) in text, "G_MASK_ID")
    g(("timing_mode=%s" % c["timing_mode"]) in text, "G_MODE")
    g(("dev_ctrl_cpu=%d dev_batch=off" % P.CTRL_CPU) in text, "G_CTRL")
    # FPGA-timed AND per op: a batched run would record page means.
    g("op timing=fpga_cycles" in report and "dev_timing=per-op(" in report,
      "G_FRAME")
    g(("; target_hdm=%d;" % (c["target_kind"] == "hdm")) in report,
      "G_TARGET")
    g(nrow > 0 and min(cyc) > 0, "G_CYC")

    # The mask on the wire, from the port-1 counter bracketed around the cell.
    # Port keys arrive as ints from a live probe and as strings from the
    # cell's raw .json; a re-reduction must reach the live verdict.
    before, after = (
        {f: ({int(p): v for p, v in d.get(f, {}).items()}
             if isinstance(d.get(f), dict) else d.get(f))
         for f in d} if d else d
        for d in (before, after))
    d1 = d0 = NAN
    wit = "NA"
    if before and after and all(p in before["pbeats"] and p in after["pbeats"]
                                for p in (1, 0)):
        d1 = (after["pbeats"][1] - before["pbeats"][1]) % PBEATS_MOD
        d0 = (after["pbeats"][0] - before["pbeats"][0]) % PBEATS_MOD
        wit = after["witness"].get(1, "NA")
    if c.get("pmon"):
        # The PMON replay writes the same masked op a number of extra times
        # the plan does not fix; the timed + CLST writes are the floor.
        ok = (d1 >= P.expected_lat_pbeats(c) if c["mask_id"] != "full64"
              else d1 == 0)
        g(ok and d0 == 0, "G_MASK_BEATS")
    else:
        g(d1 == P.expected_lat_pbeats(c) and d0 == 0, "G_MASK_BEATS")
    if c["mask_id"] != "full64":
        g(wit == c["wstrb_hex"].lower(), "G_MASK_WITNESS")
    g(bool(after) and all(after["wstrb"].get(p) == "0xffffffffffffffff"
                          for p in (1, 0)), "G_BANKS")

    # Linear interpolation between order statistics (numpy's default method).
    if nrow >= 2:
        q = statistics.quantiles(ns, n=100, method="inclusive")
        pct = (q[49], q[94], q[98])
    else:
        pct = (ns[0],) * 3 if nrow else (NAN,) * 3
    r = blank_row(c)
    r.update(issued_ops=nrow, completed_ops=nrow,
             barrier_ops=nrow if c["timing_mode"] == "fenced" else 0,
             active_s=NAN, wall_s=NAN, drain_s=NAN, duty=NAN,
             lat_p50_ns=float(pct[0]), lat_p95_ns=float(pct[1]),
             lat_p99_ns=float(pct[2]),
             achieved_mops=NAN, useful_GBps=NAN, line_equiv_GBps=NAN,
             wall_useful_GBps=NAN, p1_stall=NAN, p0_stall=NAN,
             link_util_tx=NAN, link_util_rx=NAN,
             imc_rd_per_op=NAN, imc_wr_per_op=NAN,
             bytes_checked=NAN, byte_mismatches=NAN,
             pw_witness_p1=wit, pw_witness_p0=(after or {}).get(
                 "witness", {}).get(0, "NA"),
             pw_pbeats_p1=d1, pw_pbeats_p0=d0,
             completed_p1=nrow, completed_p0=0, actual_samples=nrow,
             gate_mask=g.mask(), valid=int(not g.fired), rc=rc,
             source_raw=str(source))
    for k in ("pw_pbeats_p1", "pw_pbeats_p0"):
        if finite(r[k]):
            r[k] = int(r[k])
    return finish(r)


# -------------------------------------------------------------------- smoke
def kv_line(line):
    return dict(t.split("=", 1) for t in line.split() if "=" in t)


def reduce_smoke(c, stdout, rc, ready, source):
    """One byte-correctness cell. Passes only on bytes AND every port gate;
    no output at all is a failure, never zero bytes checked."""
    ports, res = {}, None
    for line in (stdout or "").splitlines():
        if line.startswith("PWB_PORT "):
            d = kv_line(line)
            ports[int(d["port"])] = d
        elif line.startswith("PWB_RESULT "):
            res = kv_line(line)
    g = Gates()
    total = 2 * P.SMOKE_LINES + 2
    want = {1: c["port_mode"] in ("p1", "both", "both_xmask"),
            0: c["port_mode"] in ("p0", "both", "both_xmask")}
    untouched = total - P.SMOKE_LINES * sum(want.values())
    g(rc == 0, "G_RC")
    g(res is not None and set(ports) == {0, 1}, "G_OUTPUT")
    res = res or {}
    g(number(res, "bytes_checked", -1) == total * 64
      and number(res, "mismatches", -1) == 0, "G_BYTES")
    g(number(res, "sentinel_lines", -1) == untouched
      and number(res, "sentinel_mismatches", -1) == 0, "G_SENTINEL")
    g(all(ports.get(p, {}).get("ok") == "1"
          and ports.get(p, {}).get("active") == str(int(want[p]))
          for p in (1, 0)), "G_PORTS")
    g(number(res, "target_hdm", -1) == int(c["target_kind"] == "hdm"),
      "G_TARGET")
    g(ready, "G_IDLE")
    r = blank_row(c)
    r.update({k: NAN for k in (
        "active_s", "wall_s", "drain_s", "duty", "lat_p50_ns", "lat_p95_ns",
        "lat_p99_ns", "achieved_mops", "useful_GBps", "line_equiv_GBps",
        "wall_useful_GBps", "p1_stall", "p0_stall", "link_util_tx",
        "link_util_rx", "imc_rd_per_op", "imc_wr_per_op", "actual_samples")})
    r.update(issued_ops=sum(int(number(ports.get(p, {}), "aw_fire", 0))
                            for p in (1, 0)),
             completed_ops=sum(int(number(ports.get(p, {}), "b_fire", 0))
                               for p in (1, 0)),
             barrier_ops=sum(want.values()),
             bytes_checked=int(number(res, "bytes_checked", 0)),
             byte_mismatches=int(number(res, "mismatches", -1)),
             pw_witness_p1=ports.get(1, {}).get("witness", "NA"),
             pw_witness_p0=ports.get(0, {}).get("witness", "NA"),
             pw_pbeats_p1=ports.get(1, {}).get("pbeats_delta", "NA"),
             pw_pbeats_p0=ports.get(0, {}).get("pbeats_delta", "NA"),
             completed_p1=ports.get(1, {}).get("b_fire", "NA"),
             completed_p0=ports.get(0, {}).get("b_fire", "NA"),
             gate_mask=g.mask(), valid=int(not g.fired), rc=rc,
             source_raw=str(source))
    return finish(r)


# ------------------------------------------------------------------- PMON
# stat_fmt() in the latency actor prints "%.1f[%lu,%lu]": the mean over the
# PMON windows of a WORK - IDLE net count, then its min and max.
PMON_VAL = re.compile(r"^(-?[0-9.]+)\[(-?[0-9]+),(-?[0-9]+)\]$")


def parse_pmon(stdout):
    """The actor's `PMON case=... name=mean[min,max] ...` line ->
    (meta, {name: (mean, min, max)}). (None, {}) when there is no line."""
    for line in (stdout or "").splitlines():
        if line.startswith("PMON case="):
            d = kv_line(line)
            meta = {k: d.get(k) for k in ("case", "pmon_reps", "replay_samples",
                                          "top_socket", "top_cha",
                                          "top_cha_net")}
            vals = {}
            for k, v in d.items():
                m = PMON_VAL.match(v)
                if m:
                    vals[k] = tuple(float(x) for x in m.groups())
            return meta, vals
    return None, {}


# ------------------------------------------------------------------ summary
METRICS = ("achieved_mops", "useful_GBps", "line_equiv_GBps",
           "wall_useful_GBps", "duty", "p1_stall", "p0_stall",
           "lat_p50_ns", "lat_p95_ns", "lat_p99_ns", "link_util_tx",
           "link_util_rx", "imc_rd_per_op", "imc_wr_per_op")


def fval(x):
    try:
        v = float(x)
    except (TypeError, ValueError):
        return None
    return v if math.isfinite(v) else None


def summarize(rows):
    """Group by the ds §7 key minus the rep. Statistics over VALID reps only;
    fewer than three valid reps is `incomplete`, not a result."""
    groups = {}
    for r in rows:
        groups.setdefault(tuple(str(r[k]) for k in P.GROUP), []).append(r)
    out = []
    for key, rs in groups.items():
        good = [r for r in rs if str(r["valid"]) == "1"]
        d = dict(zip(P.GROUP, key), reps=len(rs), valid_reps=len(good),
                 status="complete" if len(good) >= 3 else "incomplete",
                 op_expected=rs[0]["op_expected"],
                 write_bytes=rs[0]["write_bytes"])
        for m in METRICS:
            vals = [v for v in (fval(r.get(m)) for r in good) if v is not None]
            d[m + "_median"] = statistics.median(vals) if vals else "NA"
            d[m + "_min"] = min(vals) if vals else "NA"
            d[m + "_max"] = max(vals) if vals else "NA"
        out.append(d)
    return out


SUMMARY_FIELDS = (P.GROUP + ["op_expected", "write_bytes", "reps",
                             "valid_reps", "status"]
                  + [m + s for m in METRICS
                     for s in ("_median", "_min", "_max")])
