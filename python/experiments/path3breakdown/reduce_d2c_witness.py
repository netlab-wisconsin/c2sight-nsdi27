#!/usr/bin/env python3
"""reduce_d2c_witness.py -- turn a path3breakdown / d2c_witness run into
result.csv / summary.csv / perf_events.csv / report.txt, with every ds §5 gate
judged per row and every ds §6.1 expectation checked per column.

Design: doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md
        (§5 gates, §6 the shapes written down in advance, §7 the frozen schema).
Results: doc/opened_issues/path3_breakdown.md §11.

    python3 reduce_d2c_witness.py log/path3breakdown/<run_id>

WHAT THE NUMBERS ARE.  Every counter column is PER TIMED OP: the perf count for
one event, summed over every box of that PMU on that socket, divided by the
`samples=` the binary printed on its `CASE` line.  The window also holds the
page build and the state construction (ds §10.1), so a column that the
construction also touches lands above its per-op value -- which is exactly why
ds §6.1 judges only the S1-side D2C columns and the S0-side RxC columns on a
Path-1/2/3 cell.  The polluted ones are recorded and never judged; they are
named in d2c_witness_cells.POLLUTED_BY_CONSTRUCTION.

A row that fails a gate is still written out -- it just is not `quotable`.
stdlib only; the result.rpt / latencies.csv parsers are imported from
breakdown_tor_residency/reduce_v1.py rather than written a second time.
"""
import csv, importlib.util, json, pathlib, statistics, sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


_red = _load(REPO / "python/experiments/breakdown_tor_residency/reduce_v1.py", "btr_reduce")
_d2c = _load(REPO / "python/experiments/d2c_return_path/reduce_d2c.py", "reduce_d2c")
cells = _load(HERE / "d2c_witness_cells.py", "d2c_witness_cells")

# ── ds §5 gate thresholds ───────────────────────────────────────────────────
MIN_OPS = 64000                 # G2: ds §3.1's 1000 x 64
MIN_PERF_ROWS = 10              # G2
MIN_PERF_PCT = 99.99            # G2, our addition: perf's own "enabled" column.
                                # Below 100 % the counters time-multiplexed and a
                                # ~1-per-op signal cannot survive that.  This is
                                # a direct read of the "<= 4 events per box"
                                # assumption rather than a promise about it.
AMBIENT_MAX = 0.02              # G3
# G4, AMENDED (ds §11.12).  The gate's physical claim is "the data crossed UPI".
# Which counter carries it is exactly what the manual leaves open: Table 2-392
# calls BL_WB "Data Response (WB) messages ... remote reads and writes, or cache
# to cache transfers" and BL_RSP "Response (RSP) messages ... grants and
# completions".  Gating on BL_RSP alone therefore bets on one reading, and the
# wrong bet would void every Path-3 cell for an instrument reason.  So G4 is the
# SUM of the two BL data classes, which is >= 1 under either reading, and the
# two halves are still recorded separately -- that split is what G5 tests.
UPI_DATA_LO, UPI_DATA_HI = 0.8, 3.0     # G4 on a cell that must cross UPI
UPI_DATA_MAX = 0.3                      # G4 on a Path-1 / Path-2 control, which
                                        # is also what CALIBRATES the gate: those
                                        # corners move no data over UPI at all,
                                        # so whatever they read is this window's
                                        # ambient + construction floor.
WB_LO, WB_HI = 0.8, 1.5                 # G5 when a writeback is expected
WB_MAX = 0.3                            # G5 when it is not
HOT_FLOOR_LO, HOT_FLOOR_HI = 19.0, 25.0  # G6: 22 +/- 3 ns
UNCORE_GHZ = 2.3                         # G6: 0x620 pinned to 0x1717
DEV_LAT_TOL = 0.03                       # G7 device side
DIR_MIN = 0.8                            # G8 on a Path-3 cell (a MARK)
TAKEN_MIN = 0.8                          # G8 on the W9 control -- the whole of it

# `open_perf_window` sleeps this long AFTER starting perf and BEFORE the cell's
# clock starts, so perf counts this much extra idle that the window_s divisor
# does not know about.  The AMB bracket has it the other way round: its t0 is
# taken BEFORE open_perf_window, so its window_s is longer than it counted for.
# Both corrections are applied where the ambient is converted (ds §11.9).
PERF_ARM_S = 0.3

# ── the frozen schema (ds §7, schema 1) ─────────────────────────────────────
# Do not reorder or extend.  Diagnostics that are NOT in the ds (the raw
# per-socket counts, the perf "enabled" percentage, the ambient rates) go to
# perf_events.csv beside it.
FIELDS = ["set", "cell_id", "corner", "probe", "path", "requester", "op", "hint", "rep",
          "median_ns", "p25_ns", "p75_ns", "hot_floor_ns", "frame",
          "ops", "window_s", "process_s",
          "d2c_sent_s0", "d2c_sent_s1", "d2u_sent_s0", "d2u_sent_s1",
          "rxc_bl_rsp_s0", "rxc_bl_rsp_s1", "rxc_bl_wb_s0", "rxc_bl_wb_s1",
          "d2c_taken_s0", "d2c_taken_s1", "d2c_nt_dir_s0", "d2c_nt_dir_s1",
          "d2u_taken_s0", "d2u_taken_s1", "imc_rd_s0", "imc_rd_s1",
          "upi_d2c_s0", "upi_d2c_s1", "upi_d2k_s0", "upi_d2k_s1",
          "cha_go_s1", "cha_fast_go_s1", "cha_go_pull_s1", "cha_fast_go_pull_s1",
          "cha_pull_s1",
          "cha_ha_tor_dealloc_s1", "cha_ha_suppress_no_d2c_s1", "cha_ha_suppress_drd_s1",
          "amb_d2c_sent_s1", "amb_d2u_sent_s0", "amb_upi_d2c_s1",
          "gate_rig", "gate_window", "gate_ambient", "gate_upi_data", "gate_wb",
          "gate_clock", "gate_latency", "gate_dir", "quotable"]

# The eight columns ds §6.1's table is written in, in its column order.
EXPECT_COLS = ["d2c_sent_s1", "d2u_sent_s0", "d2c_taken_s1", "d2c_nt_dir_s1",
               "d2u_taken_s0", "upi_d2c_s1", "rxc_bl_rsp_s0", "rxc_bl_wb_s0"]

SUMMARY_FIELDS = (["set", "cell_id", "corner", "probe", "path", "n_rep",
                   "median_ns", "hot_floor_ns", "frame", "ops", "window_s"]
                  + EXPECT_COLS
                  + ["d2c_sent_s0", "d2u_sent_s1", "d2u_taken_s1",
                     "rxc_bl_rsp_s1", "rxc_bl_wb_s1",
                     "d2c_taken_s0", "imc_rd_s0", "imc_rd_s1", "upi_d2k_s1",
                     "cha_go_s1", "cha_fast_go_s1", "cha_go_pull_s1",
                     "cha_fast_go_pull_s1", "cha_pull_s1",
                     "cha_ha_tor_dealloc_s1", "cha_ha_suppress_no_d2c_s1",
                     "cha_ha_suppress_drd_s1",
                     "gates_failed", "quotable", "expect_misses", "verdict"])

# perf_events.csv is NOT frozen by the ds, so it is where the ambient bookkeeping
# lives: `per_op` is the ds §2 quantity (raw count / timed ops), `amb_per_op` is
# what the matched idle bracket would have contributed to the same window, and
# `net_per_op` is the difference.  result.csv keeps the ds's definition.
PERF_FIELDS = ["set", "cell_id", "rep", "socket", "label", "count", "pct_enabled",
               "window_s", "ops", "per_op", "amb_per_op", "net_per_op", "note"]


def _fmt(x, nd=3):
    return "" if x is None else (f"{x:.{nd}f}" if isinstance(x, float) else str(x))


def med(xs):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else None


def _f(row, key):
    v = row.get(key, "")
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


# ── perf parsing ────────────────────────────────────────────────────────────
# ALL_SPECS is every (label, perf spec) of every ds §3.2 set, so one call reads a
# Set A window and a Set B / C window alike.
ALL_SPECS = [(l, s) for st in ("A", "B", "C") for l, s, _p, _n in cells.SETS[st]]


# ── aliased PMU indices (ds §12.5, found by the author 2026-09-05) ───────────
# On this host perf's `uncore_m3upi_0/1/2` and `uncore_upi_0/1/2` are ONE
# physical box per socket, exposed three times: programming a DIFFERENT event on
# each index returns the same count on all three (0x2b / 0x2a / 0x41 -> 171122 /
# 171121 / 171118 in a 2 s idle window; 0x2a alone reads 0 everywhere else), and
# every run window shows the three indices equal to within a handful of counts
# (one counter read three times, microseconds apart).  Summing them therefore
# triples every M3UPI / UPI per-op number.  The M2M and CHA boxes are real
# (different events on different indices give different counts).
#
# The rule below is checked, not assumed: a PMU listed here is collapsed to ONE
# box only when its per-index counts agree to ALIAS_ABS_TOL counts or
# ALIAS_REL_TOL relative -- whichever is larger -- so on a host where the links
# are real boxes with real per-link traffic the sum is kept and the report says
# so.  What was collapsed in each window is recorded in ALIAS_COLLAPSED.
ALIASED_PMUS = {"uncore_m3upi", "uncore_upi"}
ALIAS_ABS_TOL = 16.0
ALIAS_REL_TOL = 1e-3
ALIAS_COLLAPSED = {}        # str(path) -> {(socket, label): (nbox, spread)}
PMU_OF_LABEL = {l: p for st in ("A", "B", "C") for l, _s, p, _n in cells.SETS[st]}


def perf_boxes(path, specs):
    """-> {(socket, label): [count per PMU index, in file order]}."""
    out = {}
    try:
        txt = pathlib.Path(path).read_text(errors="replace")
    except OSError:
        return out
    for line in txt.splitlines():
        f = line.split(",")
        if len(f) < 3 or not f[0].startswith("S"):
            continue
        try:
            val = float(f[2])
        except ValueError:
            continue
        for label, spec in specs:
            if spec in line:
                out.setdefault((f[0], label), []).append(val)
                break
    return out


def parse_perf(path, specs=None):
    """`perf stat -a --per-socket -x,` -> {socket: {label: (count, pct_min)}}.

    The COUNTS come from `reduce_d2c.parse_perf`, through the `specs=` parameter
    ds §8 asks for -- one parser, not two.  What is added here is `pct_min`: the
    smallest "enabled" percentage any box of that label reported, which is how
    time-multiplexing announces itself and which the other experiment has no use
    for (ds §11.4) -- and the aliased-index collapse above (ds §12.5).
    """
    specs = ALL_SPECS if specs is None else specs
    counts = _d2c.parse_perf(path, specs)
    pct = perf_pct(path, specs)
    boxes = perf_boxes(path, specs)
    collapsed = {}
    for (sock, lab), vals in boxes.items():
        if PMU_OF_LABEL.get(lab) not in ALIASED_PMUS or len(vals) < 2:
            continue
        spread = max(vals) - min(vals)
        if spread <= max(ALIAS_ABS_TOL, ALIAS_REL_TOL * max(vals)):
            counts[sock][lab] = sum(vals) / len(vals)      # one box, read n times
            collapsed[(sock, lab)] = (len(vals), spread)
    if collapsed:
        ALIAS_COLLAPSED[str(path)] = collapsed
    return {sock: {lab: (v, pct.get((sock, lab), 100.0)) for lab, v in kv.items()}
            for sock, kv in counts.items()}


def perf_pct(path, specs):
    """-> {(socket, label): the SMALLEST 'enabled' percentage over that label's
    boxes}.  perf's own multiplex fraction, read back rather than assumed.

    The percentage is the last non-empty field of the line, not a fixed column:
    an event spec may itself contain a comma (`event=0x41,umask=0x08`) or not
    (`event=0x2b`), and a fixed index would be off by one for half of Set A.
    """
    out = {}
    try:
        txt = pathlib.Path(path).read_text(errors="replace")
    except OSError:
        return out
    for line in txt.splitlines():
        f = line.split(",")
        if len(f) < 3 or not f[0].startswith("S"):
            continue
        try:
            float(f[2])                   # skip <not counted> / <not supported>
        except ValueError:
            continue
        tail = [x for x in f if x != ""]
        try:
            v = float(tail[-1])
        except (ValueError, IndexError):
            continue
        for label, spec in specs:
            if spec in line:
                k = (f[0], label)
                out[k] = min(out.get(k, 100.0), v)
                break
    return out


def perf_health(path):
    """-> (n_rows, n_bad) where a bad row is `<not counted>` / `<not supported>`
    -- ds §5 G2.  Counted separately from parse_perf because parse_perf's job is
    to drop them and the gate's job is to notice they were there."""
    try:
        txt = pathlib.Path(path).read_text(errors="replace")
    except OSError:
        return (0, 0)
    rows = [l for l in txt.splitlines() if l.split(",")[0].startswith("S")]
    bad = [l for l in rows if "<not counted>" in l or "<not supported>" in l]
    return (len(rows), len(bad))


def read_window(run_dir, set_id, cid, rep):
    """-> (counts, meta, (n_rows, n_bad)) for one bracketed window."""
    d = run_dir / "raw" / set_id / cid / f"r{rep}"
    counts = parse_perf(d / "perf.csv")
    meta = {}
    p = d / "meta.json"
    if p.exists():
        try:
            meta = json.loads(p.read_text())
        except ValueError:
            meta = {}
    return counts, meta, perf_health(d / "perf.csv")


# ── one cell x one rep ──────────────────────────────────────────────────────
def read_cell(run_dir, cell, set_id, rep, amb_rate):
    """`amb_rate` is {(socket, label): counts per second}: this cell's OWN
    adjacent bracket when rev 2 recorded one (`<cell>/r<k>/amb/perf.csv`, taken
    seconds after the cell and exactly as long), else this rep's shared bracket,
    else the median over reps."""
    d = run_dir / "raw" / set_id / cell["id"] / f"r{rep}"
    if not (d / "meta.json").exists():
        return None
    own = parse_perf(d / "amb" / "perf.csv")
    if own:
        try:
            aw = (json.loads((d / "meta.json").read_text()).get("amb_window_s") or 0.0)
        except ValueError:
            aw = 0.0
        # PLUS, not minus.  The shared per-rep bracket takes its t0 BEFORE
        # open_perf_window, so its window_s includes the 0.3 s arm and the
        # counting time is window_s - 0.3.  This one takes t1 AFTER it, so perf
        # was already counting for 0.3 s when the clock started and the counting
        # time is amb_window_s + 0.3 -- the same correction the cell gets, which
        # is why an adjacent bracket of the cell's own length cancels exactly.
        aw += PERF_ARM_S
        if aw > 0:
            amb_rate = dict(amb_rate)
            amb_rate.update({(sk, l): v[0] / aw for sk, kv in own.items()
                             for l, v in kv.items()})
    counts, meta, (nrows, nbad) = read_window(run_dir, set_id, cell["id"], rep)
    median, p25, p75, hotmed, _n = _red.parse_latencies(d / "latencies.csv")
    rpt = _red.parse_rpt(d / "result.rpt")
    if median is None and rpt["timed"]:
        median = rpt["timed"][1]
    probe = cell["probe"]
    ops = meta.get("ops") or 0
    win = meta.get("window_s") or 0.0

    row = dict.fromkeys(FIELDS, "")
    row.update(set=set_id, cell_id=cell["id"], corner=cells.corner_of(cell), probe=probe,
               path=cell["path"], requester=cell["op_node"], op=cell["op"],
               hint=cell["hint"] or "", rep=rep,
               median_ns=_fmt(median, 1), p25_ns=_fmt(p25, 1), p75_ns=_fmt(p75, 1),
               # a device cell is timed on the FPGA clock and has no hot floor at
               # all (host_arm.c re-measures only a HOST op); "" is honest, 0 is not
               hot_floor_ns=("" if probe == "device" else _fmt(hotmed, 1)),
               frame=("fpga" if probe == "device" else "tsc"),
               ops=ops, window_s=_fmt(win, 3), process_s=_fmt(meta.get("process_s"), 3))

    for label in cells.A_LABELS:
        for sock in ("S0", "S1"):
            key = f"{label}_{sock.lower()}"
            if key not in FIELDS:
                continue
            v = counts.get(sock, {}).get(label)
            row[key] = _fmt(v[0] / ops, 4) if (v is not None and ops) else ""
    for label in cells.BC_LABELS:
        key = f"{label}_s1"
        v = counts.get("S1", {}).get(label)
        row[key] = _fmt(v[0] / ops, 4) if (v is not None and ops) else ""

    # ds §5 G3: the idle bracket is a RATE; convert it into this cell's own
    # per-op units before comparing, because the two windows differ in length.
    counted_s = win + PERF_ARM_S          # what perf actually had the boxes open for
    for key, (label, sock) in (("amb_d2c_sent_s1", ("d2c_sent", "S1")),
                               ("amb_d2u_sent_s0", ("d2u_sent", "S0")),
                               ("amb_upi_d2c_s1", ("upi_d2c", "S1"))):
        r = amb_rate.get((sock, label))
        row[key] = _fmt(r * counted_s / ops, 4) if (r is not None and ops) else ""
    # every label's ambient share, for report.txt and perf_events.csv.  The
    # frozen result.csv keeps the ds §2 definition (raw count / ops); this is
    # what says how much of that number is the machine rather than the corner.
    row["_amb_per_op"] = {f"{l}_{sk.lower()}": (amb_rate[(sk, l)] * counted_s / ops)
                          for (sk, l) in amb_rate if ops}

    row["_nrows"], row["_nbad"] = nrows, nbad
    row["_pct_min"] = min([v[1] for kv in counts.values() for v in kv.values()],
                          default=None)
    row["_counts"] = counts
    row["_rc"] = meta.get("rc")
    return row


# ── the gates (ds §5) ───────────────────────────────────────────────────────
def _band(v, lo, hi):
    return v is not None and lo <= v <= hi


def judge(row, rig_ok, clock_run_ok):
    """Fill the nine gate columns and `quotable` in place.  A gate that does not
    apply to this row reads "na" and never blocks `quotable`; a gate that DOES
    apply and has no number reads 0, because a missing measurement is not a pass."""
    cid, probe, path = row["cell_id"], row["probe"], int(row["path"])
    set_id = row["set"]
    has_A = row["d2c_sent_s1"] != "" or row["rxc_bl_rsp_s0"] != ""

    # G1 rig -- one verdict for the whole run, carried onto every row.
    row["gate_rig"] = int(bool(rig_ok))

    # G2 window: the bracket closed on the marker, the counters did not
    # multiplex, the window held enough timed ops to push the per-op noise under
    # G3's limit, and SOMETHING was counted at all.
    #
    # The last clause is the uncore global freeze, MSR 0x2FF0 bit 0 "freeze all
    # uncore performance monitors" (guide Table 1-1, p12 / Table 1-8, p18).
    # `cacheline_state_latency` leaves it SET on exit, and while it is set every
    # perf uncore box -- M2M, UPI and M3UPI included, not just the MSR-space CHA
    # -- reads exactly 0.  A window that comes back all-zero on BOTH sockets is
    # that, not a corner with no traffic, and it must never be read as "the
    # device takes no shortcut".
    win, proc = _f(row, "window_s"), _f(row, "process_s")
    pct = row.get("_pct_min")
    # PER SOCKET, not summed: a freeze left on ONE package leaves that socket's
    # every column at 0 while the other socket keeps the total above zero.
    percounted = [sum(v[0] for v in kv.values())
                  for kv in (row.get("_counts") or {}).values()]
    counted = min(percounted) if len(percounted) == 2 else 0
    row["gate_window"] = int(
        win is not None and proc is not None and win < proc
        and (row["ops"] or 0) >= MIN_OPS
        and row.get("_nrows", 0) >= MIN_PERF_ROWS and row.get("_nbad", 1) == 0
        and (pct is None or pct >= MIN_PERF_PCT)
        and counted > 0
        and row.get("_rc") == 0)

    # G3 ambient: the idle bracket, in this cell's per-op units.
    if has_A:
        vals = [_f(row, k) for k in ("amb_d2c_sent_s1", "amb_d2u_sent_s0", "amb_upi_d2c_s1")]
        row["gate_ambient"] = int(all(v is not None and v <= AMBIENT_MAX for v in vals))
    else:
        row["gate_ambient"] = "na"

    # G4 the data really crossed UPI (or really did not, on a control).
    def bl(sock):
        a, b = _f(row, f"rxc_bl_rsp_{sock}"), _f(row, f"rxc_bl_wb_{sock}")
        return None if (a is None or b is None) else a + b

    if has_A:
        s0, s1 = bl("s0"), bl("s1")
        # S0 only.  The ds's G4 also asked the Path-1/2 controls for
        # `rxc_bl_rsp_s1 <= 0.3`, but ds §10.1 puts the S1-side RxC columns on
        # the "record, do not judge" list, and gating a column the ds says not
        # to judge is a contradiction inside the ds.  The S1 sums are printed in
        # report.txt's calibration block instead (ds §11.12).
        if path in (3, 4):
            row["gate_upi_data"] = int(_band(s0, UPI_DATA_LO, UPI_DATA_HI))
        else:
            row["gate_upi_data"] = int(s0 is not None and s0 <= UPI_DATA_MAX)
        row["_bl_s1"] = s1
    else:
        row["gate_upi_data"] = "na"

    # G5 the writeback class: RspFwdWb on W1 / W3, none on the RspIFwd / RspI
    # cells.  A miss means the holder state was not built (M came out E, or the
    # other way round), so the cell is not about what its name says.
    if has_A and path == 3:
        v = _f(row, "rxc_bl_wb_s0")
        if cid in ("W1", "W3"):
            row["gate_wb"] = int(_band(v, WB_LO, WB_HI))
        else:
            row["gate_wb"] = int(v is not None and v <= WB_MAX)
    else:
        row["gate_wb"] = "na"

    # G6 clock: the host hot floor is the core-clock canary; the uncore pin is a
    # property of the whole run.
    if probe == "host":
        v = _f(row, "hot_floor_ns")
        row["gate_clock"] = int(_band(v, HOT_FLOOR_LO, HOT_FLOOR_HI) and clock_run_ok)
    else:
        row["gate_clock"] = int(bool(clock_run_ok))

    # G7 latency.  The device side is a rig-state check at 3 %; the host side is
    # MARKED and never gated, because the host e2e drifts run to run (ds §10.5).
    ref = cells.REF_E2E.get(cid)
    v = _f(row, "median_ns")
    if ref and v is not None:
        lo, hi, _src = ref
        row["gate_latency"] = int(lo <= v <= hi)
    else:
        row["gate_latency"] = "na"

    # G8 the directory, in M2M's shadow.  Path 3 must read dir=A (the home
    # refuses D2C); the W9 control must read dir=I AND take D2C.
    #
    # AMENDMENT A6 (ds §11.8): the ds's W9 clause was `d2c_nt_dir_s1 <= 0.2 AND
    # d2c_taken_s1 >= 0.8`.  The first half is dropped.  A plain CLFLUSH does not
    # write the home's in-memory directory (`d2c_return_path/README.md`, which is
    # why `--i-construct` exists), so an `S0_I` corner built with `plain` does NOT
    # control the directory, and the identical window measured 0.58-1.28 there.
    # What is left is the half the ds's prose actually asks for -- "prove the
    # counter is alive" -- and it is one-sided, so the construction and the
    # ambient can only help it.
    if has_A and path == 3:
        row["gate_dir"] = int((_f(row, "d2c_nt_dir_s1") or 0) >= DIR_MIN)
    elif has_A and cid == "W9":
        row["gate_dir"] = int((_f(row, "d2c_taken_s1") or 0) >= TAKEN_MIN)
    else:
        row["gate_dir"] = "na"

    # ds §5: `quotable` = G1-G6.  G7's HOST side and G8 are marks by
    # construction; G7's DEVICE side is a "stop the run" signal rather than a
    # per-row veto, and report.txt shouts about it separately.
    hard = ["gate_rig", "gate_window", "gate_ambient", "gate_upi_data",
            "gate_wb", "gate_clock"]
    row["_failed"] = [k.replace("gate_", "") for k in hard if row[k] == 0]
    row["quotable"] = int(not row["_failed"] and row["median_ns"] != "")
    return row


# ── ds §6.1: check every pre-registered expectation ─────────────────────────
def check_expect(row_or_summary):
    """-> (verdict, misses).  `verdict` is ds §6.1's cell: OK when every bold
    judgement column landed where the ds said it would, MISMATCH when one did
    not, and `?` when the ds itself left the cell open."""
    cid = row_or_summary["cell_id"]
    exp = cells.EXPECT.get(cid)
    if not exp or row_or_summary.get("d2c_sent_s1", "") == "":
        return ("", [])
    misses = []
    for col, want in exp.items():
        v = _f(row_or_summary, col)
        if want == "?":
            continue
        if want.startswith(">="):
            # one-sided: "at least ~1, no upper bound".  For a column whose
            # window also carries the construction and a large ambient, this is
            # the only honest form of "the counter fires here" (ds §11.8).
            ok = v is not None and v >= cells.NEAR1[0]
        elif want.startswith("="):
            o = _f(row_or_summary, want[1:])
            ok = v is not None and o is not None and abs(v - o) <= 0.2
        elif want == "1":
            ok = _band(v, *cells.NEAR1)
        else:
            ok = v is not None and cells.NEAR0[0] <= v <= cells.NEAR0[1]
        if not ok:
            misses.append(f"{col}={_fmt(v, 3) or 'NA'}(want {want})")
    judged = cells.JUDGE.get(cid, [])
    if not judged:
        return ("?", misses)
    bad = [m for m in misses if m.split("=")[0] in judged]
    return ("MISMATCH" if bad else "OK", misses)


# ── the reduction ───────────────────────────────────────────────────────────
def reduce(run_dir):
    run_dir = pathlib.Path(run_dir)
    man = json.loads((run_dir / "manifest.json").read_text())
    clock_run_ok = _red.clock_ok(man)
    ghz, ghz_known = _red.uncore_ghz(man)
    clock_run_ok = clock_run_ok and abs(ghz - UNCORE_GHZ) < 0.05 and ghz_known
    # WHAT IS ON DISK, not what the LAST invocation's argv said.  ds §4 runs Set
    # A first, a human reads its gates, and Set B / C follow into the SAME run
    # directory (ds §7 freezes one result.csv holding all three).  The driver
    # merges rc/seconds forward but replaces `args` wholesale, so trusting
    # `args.sets` here would make the second pass rewrite result.csv with Set B/C
    # only -- silently deleting the run's entire headline result.  Same for reps.
    raw = run_dir / "raw"
    on_disk = sorted(d.name for d in raw.iterdir()
                     if d.is_dir() and d.name in cells.SETS) if raw.is_dir() else []
    set_ids = sorted(set(man.get("args", {}).get("sets") or []) | set(on_disk)) or ["A"]
    reps = max([int(man.get("args", {}).get("reps", 3))]
               + [int(d.name[1:]) for s in set_ids
                  for c in (raw / s).glob("*") if c.is_dir()
                  for d in c.glob("r*") if d.name[1:].isdigit()] or [3])

    # ds §5 G1: the driver already refused to start on a busy rig; what survives
    # into the artifacts is the MSR bracket and the BAR.
    before = (man.get("rig") or {}).get("msr_1a4_before_run") or []
    after = man.get("msr_1a4_after_run") or []
    rig_ok = bool(before) and "2f" not in before and sorted(after) == sorted(before)

    rows, perf_rows, amb_by_set = [], [], {}

    # ---- the ambient brackets, first: everything else is measured against them.
    # PER REP as well as pooled: the idle bracket is not a constant -- the
    # 2026-09-04 run's three AMB windows read 8.7k / 72.4k / 55.7k d2c_taken per
    # second, an 8x swing -- so a cell is compared with the bracket taken beside
    # it and the median is only the fallback (ds §11.9).
    for set_id in set_ids:
        rates, per_rep = {}, {}
        for rep in range(1, reps + 1):
            counts, meta, _h = read_window(run_dir, set_id, cells.AMBIENT_ID, rep)
            w = (meta.get("window_s") or 0.0) - PERF_ARM_S   # it counted this long
            if not counts or w <= 0:
                continue
            for sock, kv in sorted(counts.items()):
                for label, (v, pct) in sorted(kv.items()):
                    rates.setdefault((sock, label), []).append(v / w)
                    per_rep.setdefault(rep, {})[(sock, label)] = v / w
                    perf_rows.append(dict(set=set_id, cell_id=cells.AMBIENT_ID, rep=rep,
                                          socket=sock, label=label, count=_fmt(v, 1),
                                          pct_enabled=_fmt(pct, 2),
                                          window_s=_fmt(meta.get("window_s"), 3),
                                          ops="", per_op=_fmt(v / w, 1),
                                          note="idle bracket, per SECOND in per_op"))
        amb_by_set[set_id] = ({k: med(v) for k, v in rates.items()}, per_rep)

    # ---- the cells
    for set_id in set_ids:
        for cid in cells.RUN_ORDER:
            cell = cells.cell(cid)
            for rep in range(1, reps + 1):
                pooled, per_rep = amb_by_set.get(set_id, ({}, {}))
                amb = dict(pooled); amb.update(per_rep.get(rep, {}))
                row = read_cell(run_dir, cell, set_id, rep, amb)
                if row is None:
                    continue
                judge(row, rig_ok, clock_run_ok)   # reads row["_counts"]
                rows.append(row)
                amb_per_op = row.pop("_amb_per_op", {})
                for sock, kv in sorted((row.pop("_counts") or {}).items()):
                    for label, (v, pct) in sorted(kv.items()):
                        a = amb_per_op.get(f"{label}_{sock.lower()}")
                        po = (v / row["ops"]) if row["ops"] else None
                        perf_rows.append(dict(
                            set=set_id, cell_id=cid, rep=rep, socket=sock, label=label,
                            count=_fmt(v, 1), pct_enabled=_fmt(pct, 2),
                            window_s=row["window_s"], ops=row["ops"],
                            per_op=_fmt(po, 6),
                            amb_per_op=_fmt(a, 6),
                            net_per_op=_fmt(po - a, 6) if (po is not None and a is not None) else "",
                            note=row["corner"]))

    summ = summarise(rows)
    pairs = paired(rows)
    fams = families(rows)
    _write(run_dir / "result.csv", FIELDS, rows)
    _write(run_dir / "summary.csv", SUMMARY_FIELDS, summ)
    _write(run_dir / "perf_events.csv", PERF_FIELDS, perf_rows)
    _write(run_dir / "paired.csv", PAIR_FIELDS, pairs)
    _write(run_dir / "families.csv", FAMILY_FIELDS, fams)
    (run_dir / "report.txt").write_text(
        report(run_dir, man, rows, summ, pairs, fams, rig_ok, clock_run_ok, ghz, ghz_known))
    print((run_dir / "report.txt").read_text())
    return rows, summ


def summarise(rows):
    """One row per (set, cell): the median over reps of every measured column,
    plus ds §6.1's verdict.  Medians, not means: three reps and a single bad
    window would drag a mean across a gate threshold."""
    by = {}
    for r in rows:
        by.setdefault((r["set"], r["cell_id"]), []).append(r)
    out = []
    for (set_id, cid), rs in sorted(by.items()):
        cell = cells.cell(cid)

        def m(k, nd=4):
            return _fmt(med([_f(x, k) for x in rs]), nd)

        row = dict.fromkeys(SUMMARY_FIELDS, "")
        row.update(set=set_id, cell_id=cid, corner=rs[0]["corner"], probe=rs[0]["probe"],
                   path=cell["path"], n_rep=len(rs), frame=rs[0]["frame"],
                   median_ns=m("median_ns", 1), hot_floor_ns=m("hot_floor_ns", 1),
                   ops=m("ops", 0), window_s=m("window_s", 3),
                   quotable=int(all(x["quotable"] == 1 for x in rs)))
        for k in SUMMARY_FIELDS:
            if k.endswith(("_s0", "_s1")):
                row[k] = m(k)
        failed = sorted({g for x in rs for g in x.get("_failed", [])})
        row["gates_failed"] = "|".join(failed)
        v, misses = check_expect(row)
        row["verdict"], row["expect_misses"] = v, "; ".join(misses)
        out.append(row)
    return out


def paired(rows):
    """rev 2 (ds §11.13): `d2c_sent_s1(cell) - d2c_sent_s1(control)`, PER REP,
    then the median over reps.  The two windows run the same requester through
    the same shape with only "does the data cross UPI" changed, so whatever the
    ambient does to one it does to the other and no ambient model is needed.

    Reported for the ambient-subtracted value as well, because the two windows
    are not literally simultaneous and the box drifts."""
    by = {}
    for r in rows:
        by[(r["set"], r["cell_id"], r["rep"])] = r
    out = []
    for cid, ctrl in cells.CONTROL.items():
        for set_id in sorted({k[0] for k in by}):
            raw_d, net_d = [], []
            for rep in sorted({k[2] for k in by}):
                a, b = by.get((set_id, cid, rep)), by.get((set_id, ctrl, rep))
                if not a or not b:
                    continue
                va, vb = _f(a, "d2c_sent_s1"), _f(b, "d2c_sent_s1")
                aa, ab = _f(a, "amb_d2c_sent_s1"), _f(b, "amb_d2c_sent_s1")
                if va is None or vb is None:
                    continue
                raw_d.append(va - vb)
                if aa is not None and ab is not None:
                    net_d.append((va - aa) - (vb - ab))
            if not raw_d:
                continue
            m = med(raw_d)
            want = cells.DIFF_EXPECT.get(cid, "?")
            if want == "?":
                verdict = "?"
            elif want == "1":
                verdict = "OK" if m is not None and m >= cells.NEAR1[0] else "MISMATCH"
            else:
                verdict = "OK" if m is not None and abs(m) <= cells.NEAR0[1] else "MISMATCH"
            out.append(dict(set=set_id, cell_id=cid, control=ctrl,
                            corner=by[(set_id, cid, sorted({k[2] for k in by})[0])]["corner"]
                            if (set_id, cid, sorted({k[2] for k in by})[0]) in by else "",
                            probe=cells.cell(cid)["probe"], path=cells.cell(cid)["path"],
                            n=len(raw_d),
                            d_raw_med=_fmt(m, 3), d_raw_min=_fmt(min(raw_d), 3),
                            d_raw_max=_fmt(max(raw_d), 3),
                            d_net_med=_fmt(med(net_d), 3) if net_d else "",
                            expect=want, verdict=verdict))
    return out


def families(rows):
    """ds §11.14: `d2c_sent_s1(host read) - d2c_sent_s1(device read)`, per rep,
    inside ONE construction family, ambient-subtracted on both sides.

    The page build and the state construction are identical work in a family, so
    they cancel; the only thing left is who issued the timed op.  The two
    no-UPI-data families (Path 1, Path 2) are the BASELINE for that contrast --
    whatever a host window carries over a device window when no data crosses UPI
    at all.  The quantity H5 is about is the family's contrast MINUS that
    baseline."""
    by = {(r["cell_id"], r["rep"]): r for r in rows if r["set"] == "A"}
    reps = sorted({k[1] for k in by})

    def net(cid, rep, col="d2c_sent_s1"):
        r = by.get((cid, rep))
        if not r:
            return None
        v, a = _f(r, col), _f(r, f"amb_{col}")
        return None if v is None else (v - (a or 0.0))

    out, base = [], {}
    for key, host, devs, crosses in cells.FAMILY:
        for dev in devs:
            d = [net(host, rep) - net(dev, rep) for rep in reps
                 if net(host, rep) is not None and net(dev, rep) is not None]
            if not d:
                continue
            # the sign test is the statistic that does not care how wide the
            # spread is: under "no effect" each rep is a coin flip, so k of n
            # positive has probability C(n,k)/2^n.  9 of 9 is p = 0.002.
            out.append(dict(family=key, host=host, device=dev,
                            crosses_upi=int(crosses), n=len(d),
                            n_pos=sum(1 for x in d if x > 0),
                            contrast_med=_fmt(med(d), 3),
                            contrast_min=_fmt(min(d), 3), contrast_max=_fmt(max(d), 3)))
            if not crosses:
                base.setdefault(key, med(d))
    # THE H5 STATISTIC.  Both no-UPI families are themselves strongly positive
    # (a host window carries more than a device window whatever the corner), so
    # the quantity to test is the family's contrast MINUS the no-UPI baseline's,
    # PAIRED BY REP so the box's minute-to-minute state cancels there too.
    perrep = {}
    for key, host, devs, crosses in cells.FAMILY:
        for dev in devs:
            perrep[(key, dev)] = {rep: net(host, rep) - net(dev, rep) for rep in reps
                                  if net(host, rep) is not None and net(dev, rep) is not None}
    b1 = perrep.get(("S1.S1_M", "W13"), {})
    b2 = perrep.get(("S1.S0_I", "W14"), {})
    bmed = {"S1.S1_M": base.get("S1.S1_M"), "S1.S0_I": base.get("S1.S0_I")}
    for r in out:
        if not r["crosses_upi"]:
            continue
        # a holder family baselines on Path 1 (there IS a holder), a no-holder
        # family on Path 2 (there is not) -- the closest no-UPI-data twin.
        holder = r["family"].endswith(("_M", "_E"))
        bser, b = (b1, bmed["S1.S1_M"]) if holder else (b2, bmed["S1.S0_I"])
        if b is None:
            continue
        r["baseline_family"] = "S1.S1_M" if holder else "S1.S0_I"
        r["baseline"] = _fmt(b, 3)
        r["over_baseline"] = _fmt(float(r["contrast_med"]) - b, 3)
        dd = [perrep[(r["family"], r["device"])][rep] - bser[rep]
              for rep in reps
              if rep in perrep[(r["family"], r["device"])] and rep in bser]
        if dd:
            r["dd_med"] = _fmt(med(dd), 3)
            r["dd_pos"] = sum(1 for x in dd if x > 0)
            r["dd_n"] = len(dd)
    return out


FAMILY_FIELDS = ["family", "host", "device", "crosses_upi", "n", "n_pos",
                 "contrast_med", "contrast_min", "contrast_max",
                 "baseline_family", "baseline", "over_baseline",
                 "dd_med", "dd_pos", "dd_n"]


PAIR_FIELDS = ["set", "cell_id", "control", "corner", "probe", "path", "n",
               "d_raw_med", "d_raw_min", "d_raw_max", "d_net_med", "expect", "verdict"]


def _write(path, fields, rows):
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=fields, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)


# ── report.txt ──────────────────────────────────────────────────────────────
def report(run_dir, man, rows, summ, pairs, fams, rig_ok, clock_run_ok, ghz, ghz_known):
    L = []
    A = L.append
    A(f"path3breakdown / d2c_witness -- {run_dir}")
    A("design: doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md")
    A(f"git={man.get('git_sha','?')[:12]} start={man.get('start','?')} end={man.get('end','?')}")
    A(f"perf={man.get('perf_version','?')}")
    nwin = len(ALIAS_COLLAPSED)
    if nwin:
        labs = sorted({lab for kv in ALIAS_COLLAPSED.values() for (_s, lab) in kv})
        A(f"aliased PMU indices COLLAPSED to one box in {nwin} perf windows "
          f"(ds §12.5): {', '.join(labs)} -- uncore_m3upi_0/1/2 and uncore_upi_0/1/2 "
          f"read one physical counter each on this host; every per-op value below is "
          f"per BOX, not the x3 sum")
    else:
        A("no aliased PMU indices detected: per-op values are per-socket sums over real boxes")
    A(f"uncore pinned={clock_run_ok} f={ghz:.2f} GHz ({'read back' if ghz_known else 'ASSUMED'})"
      f"  msr_1a4 before={(man.get('rig') or {}).get('msr_1a4_before_run')} "
      f"after={man.get('msr_1a4_after_run')}")
    A("")
    A("== ds §5 gates ==")
    A(f"  G1 rig (1a4 bracket + no leaked 0x2f) -> {'PASS' if rig_ok else 'FAIL'}")
    A(f"  G6 uncore pin -> {'PASS' if clock_run_ok else 'FAIL'}")
    nq = sum(1 for r in rows if r["quotable"] == 1)
    A(f"  rows: {len(rows)} written, {nq} quotable  (quotable = G1..G6; "
      f"G7-host and G8 are marks, ds §5)")
    for r in rows:
        if r["quotable"] != 1:
            A(f"    NOT quotable: set {r['set']} {r['cell_id']:>4s} r{r['rep']} "
              f"gates_failed={r.get('_failed') or ['(no median)']}")
    dev_bad = [r for r in summ if r["probe"] == "device" and _f(r, "median_ns") is not None
               and cells.REF_E2E.get(r["cell_id"])
               and not (cells.REF_E2E[r["cell_id"]][0] <= float(r["median_ns"])
                        <= cells.REF_E2E[r["cell_id"]][1])]
    if dev_bad:
        A("  G7 DEVICE FAIL -- ds §5 says the rig is not in the state this experiment")
        A("     assumes and the run should STOP.  Rows:")
        for r in dev_bad:
            lo, hi, src = cells.REF_E2E[r["cell_id"]]
            A(f"       {r['cell_id']} {r['corner']}: {r['median_ns']} ns, "
              f"reference [{lo}, {hi}] ({src})")
    A("")
    A("== THE CLEANEST CONTRAST: host read MINUS device read, inside ONE ==")
    A("== construction family, both ambient-subtracted (ds §11.14) ==")
    A("   Same --home / --start-node / --start-state, so the page build and the")
    A("   state construction are identical work and cancel.  Only the requester of")
    A("   the timed op differs -- which is what H5 is about.  The two families")
    A("   where NO data crosses UPI are the baseline for 'what a host window")
    A("   carries over a device window anyway'.")
    A(f"  {'family':>9s} {'host':>4s} {'dev':>4s} {'UPI?':>4s} {'n+/n':>6s} "
      f"{'contrast':>9s} {'[min':>8s} {'max]':>8s} {'base':>7s} {'over base':>9s}")
    for r in fams:
        A(f"  {r['family']:>9s} {r['host']:>4s} {r['device']:>4s} "
          f"{'yes' if r['crosses_upi'] else 'no':>4s} "
          f"{str(r['n_pos']) + '/' + str(r['n']):>6s} "
          f"{r['contrast_med']:>9s} {r['contrast_min']:>8s} {r['contrast_max']:>8s} "
          f"{r.get('baseline') or '-':>7s} {r.get('over_baseline') or '-':>9s}")
    A("  n+/n is the sign test on the contrast itself.  But BOTH no-UPI families")
    A("  are positive too -- a host window carries more than a device window")
    A("  whatever the corner -- so the H5 quantity is the DOUBLE difference:")
    A("")
    A(f"  {'family':>9s} {'host':>4s} {'dev':>4s} {'vs baseline':>12s} "
      f"{'dd_med':>8s} {'dd sign':>8s}")
    for r in fams:
        if not r["crosses_upi"] or "dd_med" not in r:
            continue
        A(f"  {r['family']:>9s} {r['host']:>4s} {r['device']:>4s} "
          f"{r['baseline_family']:>12s} {r['dd_med']:>8s} "
          f"{str(r['dd_pos']) + '/' + str(r['dd_n']):>8s}")
    A("  dd = (host-device) in THIS family minus (host-device) in its no-UPI")
    A("  baseline family, PAIRED BY REP so the box's minute-to-minute state")
    A("  cancels on both halves.  H5 predicts dd > 0 here and 0 where no data")
    A("  crosses UPI.  Sign test: 9/9 is p = 0.002, 8/9 p = 0.02, 7/9 p = 0.09.")
    A("  `over base` is the quantity H5 predicts to be POSITIVE where the data")
    A("  crosses UPI and ZERO where it does not.  It is NOT a per-op count: see")
    A("  ds §11.14 -- the window carries the construction, so the scale is not 1.")
    A("")
    A("== rev 2's first pairing: d2c_sent@S1, cell MINUS its no-UPI-data control ==")
    A("   (ds §11.13.  The absolute per-op value is ambient-dominated -- this box")
    A("    idles at 1.18 d2c_sent per 64k ops on S1, the same size as the signal.")
    A("    The pair runs the SAME requester through the SAME window shape with only")
    A("    'does the data cross UPI' changed, so the ambient cancels.)")
    A(f"  {'cell':>4s} {'ctrl':>4s} {'corner':>22s} {'probe':>6s} {'P':>1s} {'n':>2s} "
      f"{'d_raw':>8s} {'[min':>8s} {'max]':>8s} {'d_net':>8s} {'want':>4s} {'verdict':>8s}")
    for r in pairs:
        A(f"  {r['cell_id']:>4s} {r['control']:>4s} {r['corner']:>22s} {r['probe']:>6s} "
          f"{r['path']:>1} {r['n']:>2} {r['d_raw_med'] or '-':>8s} "
          f"{r['d_raw_min'] or '-':>8s} {r['d_raw_max'] or '-':>8s} "
          f"{r['d_net_med'] or '-':>8s} {r['expect']:>4s} {r['verdict']:>8s}")
    A("  want 1 = the direct return fires here (>= 0.8/op above the control);")
    A("  want 0 = it does not (|d| <= 0.2/op);  ? = both compatible with H5.")
    A("")
    A("== ds §6.1: the pre-registered ABSOLUTE table (ambient-dominated, kept as")
    A("   the record of what the ambient does to it) ==")
    hdr = ["cell", "corner", "probe", "P"] + EXPECT_COLS + ["quot", "verdict"]
    A("  " + f"{hdr[0]:>4s} {hdr[1]:>22s} {hdr[2]:>6s} {hdr[3]:>1s} "
      + "".join(f"{h.replace('_s0', '@0').replace('_s1', '@1'):>15s}" for h in EXPECT_COLS)
      + f" {'quot':>4s} {'verdict':>8s}")
    for r in summ:
        exp = cells.EXPECT.get(r["cell_id"], {})
        A("  " + f"{r['cell_id']:>4s} {r['corner']:>22s} {r['probe']:>6s} {r['path']:>1} "
          + "".join(f"{(r[c] or '-') + '/' + exp.get(c, '-'):>15s}" for c in EXPECT_COLS)
          + f" {r['quotable']:>4} {r['verdict'] or '-':>8s}")
    A("  (each cell prints  measured/expected;  expected 1 = 0.8-1.2, 0 = <= 0.2,")
    A("   ? = both outcomes compatible with H5, =col = equal to that column)")
    A("")
    A("  expectation misses, per cell:")
    for r in summ:
        if r["expect_misses"]:
            A(f"    {r['cell_id']:>4s} {r['expect_misses']}")
    A("")
    A("== the columns ds §6.1 records but does NOT judge (construction pollution, §10.1) ==")
    A("  " + f"{'cell':>4s}" + "".join(f"{c:>16s}" for c in cells.POLLUTED_BY_CONSTRUCTION))
    for r in summ:
        A("  " + f"{r['cell_id']:>4s}"
          + "".join(f"{(r.get(c) or '-'):>16s}" for c in cells.POLLUTED_BY_CONSTRUCTION))
    A(f"  (clean on both sides, no construction data flow: {', '.join(cells.CLEAN_BOTH_SIDES)})")
    A("")
    A("== G4's calibration: BL_RSP + BL_WB per op on S0 (ds §11.12) ==")
    A(f"  {'cell':>4s} {'P':>1s} {'bl_rsp@0':>9s} {'bl_wb@0':>9s} {'sum@0':>7s} "
      f"{'sum@1':>7s} {'G4':>3s}")
    for r in summ:
        def sm(sk):
            a, b = _f(r, f"rxc_bl_rsp_{sk}"), _f(r, f"rxc_bl_wb_{sk}")
            return None if (a is None or b is None) else a + b
        g = [x["gate_upi_data"] for x in rows
             if x["cell_id"] == r["cell_id"] and x["set"] == r["set"]]
        A(f"  {r['cell_id']:>4s} {r['path']:>1} {r['rxc_bl_rsp_s0'] or '-':>9s} "
          f"{r['rxc_bl_wb_s0'] or '-':>9s} {_fmt(sm('s0')) or '-':>7s} "
          f"{_fmt(sm('s1')) or '-':>7s} "
          f"{('na' if g and g[0] == 'na' else ('ok' if all(x == 1 for x in g) else 'FAIL')):>3s}")
    A("  W8 / W9 / W10 move no data over UPI, so their sums ARE this window's")
    A("  ambient + construction floor.  A Path-3/4 sum that is not clearly above")
    A("  them is not evidence that the data crossed, whatever the gate says.")
    A("")
    A("== latency, beside the reference the ds gates / marks it against ==")
    A(f"  {'cell':>4s} {'corner':>22s} {'frame':>5s} {'median':>8s} {'floor':>6s} "
      f"{'reference':>16s} {'G7':>4s}")
    for r in summ:
        ref = cells.REF_E2E.get(r["cell_id"])
        A(f"  {r['cell_id']:>4s} {r['corner']:>22s} {r['frame']:>5s} "
          f"{r['median_ns'] or '-':>8s} {r['hot_floor_ns'] or '-':>6s} "
          + (f"{f'[{ref[0]},{ref[1]}]':>16s}" if ref else f"{'-':>16s}")
          + f" {('mark' if r['probe'] == 'host' else 'gate'):>4s}")
    A("")
    A("== ds §6.3, what the numbers would kill ==")
    def val(cid, col):
        for r in summ:
            if r["cell_id"] == cid and r[col] != "":
                return float(r[col])
        return None
    # ds §12.2 / §12.5: the ABSOLUTE per-op value is ambient-dominated (this box
    # idles at ~0.4 d2c_sent per 64k ops per box, the same size as the signal),
    # so the kill rules are read on the CONTROL-paired net (cell minus its
    # no-UPI-data control, both ambient-subtracted) and on the family double
    # difference, never on the raw column.  The raw value is printed beside them.
    dnet = {r["cell_id"]: float(r["d_net_med"]) for r in pairs if r.get("d_net_med") not in ("", None)}
    ddm = {(r["host"], r["device"]): float(r["dd_med"]) for r in fams if r.get("dd_med") not in ("", None)}
    def line(cid):
        raw, net = val(cid, "d2c_sent_s1"), dnet.get(cid)
        dds = [f"dd({h}-{d})={v:+.2f}" for (h, d), v in ddm.items() if cid in (h, d)]
        return (f"raw {raw:.3f}/op" if raw is not None else "raw -") \
            + (f", over its no-UPI control {net:+.2f}" if net is not None else "") \
            + (", " + ", ".join(dds) if dds else "")
    w1n, w11n = dnet.get("W1"), dnet.get("W11")
    if w1n is not None:
        A(f"  (1) W1 d2c_sent@S1: {line('W1')}"
          + ("  -> the remote forward DOES go direct to the core"
             if w1n >= cells.NEAR1[0] else
             "  -> H5's Path-3 instance DIES: the forward went through the home CHA"
             if w1n <= cells.NEAR0[1] else
             "  -> BETWEEN the two bands: ds §10.5 says look at p25/p75 for bimodality "
             "before averaging it away"))
    if w11n is not None:
        A(f"      W11 (the E twin): {line('W11')}")
    devs = [(c, dnet.get(c)) for c in ("W3", "W4", "W12", "W7")]
    devs = [(c, v) for c, v in devs if v is not None]
    if devs:
        A("  (2) device cells, d2c_sent@S1 over their no-UPI control: "
          + ", ".join(f"{c}={v:+.2f}" for c, v in devs)
          + ("  -> none of them takes the shortcut (no device >= 0.8 above its control)"
             if all(v < cells.NEAR1[0] for _c, v in devs)
             else "  -> a device DOES take it: H5 DIES"))
    w5n, w5u = dnet.get("W5"), val("W5", "d2u_sent_s0")
    if w5n is not None:
        A(f"  (3) W5 (Path 4) d2c_sent@S1: {line('W5')}; d2u_sent@S0 raw = "
          + (f"{w5u:.3f}" if w5u is not None else "-")
          + ("  -> the local D2C is there (D2U_SENT reads 0 under load and idle: unreadable)"
             if w5n > cells.NEAR0[1] else "  -> H5's Path-4 instance DIES"))
    bad_g4 = [r["cell_id"] for r in rows if r["gate_upi_data"] == 0]
    if bad_g4:
        A(f"  (4) G4 FAILED on {sorted(set(bad_g4))}: ds §6.3 says conclude NOTHING "
          f"from those cells -- the data did not cross UPI the way the corner assumes.")
    A("  (5) W2 / W6 / W10 decide only WHEN the RFO's data arrives, never H5 "
      "(ds §6.3.5 / §10.8): they belong in their own paragraph of the results doc.")
    A("  (6) W7's d2u_taken@S0 does not kill H5 either -- a far home may use D2U for a")
    A("      device request while the REQUESTER side still has no D2C (ds §6.3.6).")
    A("")
    A("blind spots that survive whatever the numbers say: ds §10.  Three matter here:")
    A("  * a counter says WHICH PATH the data took, never how long it took (§10.2).")
    A("  * D2C_SENT / D2U_SENT have one manual sentence and no umask; whether the GO")
    A("    also bypasses the CHA is not in this run (§10.3).")
    A("  * the Set B / C CHA umasks have NO manual description at all: record only,")
    A("    and only readable when host and device split >= 0.8 against <= 0.2 (§3.2).")
    return "\n".join(L) + "\n"


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    reduce(sys.argv[1])
