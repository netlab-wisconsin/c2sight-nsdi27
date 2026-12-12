#!/usr/bin/env python3
"""
check_mixture -- the two readings of the mixture_pressure campaign, in the
order ds 2026-08-26-mixture-pressure §4 prescribes: G22 FIRST, and the snoop-
filter numbers only if it passed.

Design doc (the methodology authority): doc/specs/2026-08-26-mixture-pressure-ds.zh.md
  §4    the four cells and why G22 is read before cell 2's SF numbers
  §5.3  G22's threshold and the rule that it may not be widened while reading
  §5.4  the three predicates and the four verdicts they combine into
  §4.1  the two OVER cells (P = 26 / 32) added after the first run: the pin
        pool itself is pushed over the set's ways so it must INSERT, which is
        the one thing the steady-state pool of cell 2 never did
  §5.5  the OVER cells' four verdicts, each against `pinfit`
Results: doc/opened_issues/device_cached_not_tracked/README.md §13

Usage:
  python3 check_mixture.py --g22 <run-dir>     # one cell: is the family resident?
  python3 check_mixture.py <campaign-dir>      # every cell: §5.4's verdict

WHY G22 IS A SEPARATE MODE WITH ITS OWN EXIT CODE.  The two failures this
experiment has already had both produced a complete, clean, entirely
meaningless CSV -- a cell where the device issued 0 ops (issue §11) and a cell
where it thrashed (issue §12).  Neither is visible in the snoop-filter columns,
so the runner has to be able to STOP on the residency answer alone, before it
runs the twin.  `--g22` exits 1 when the family was not resident.

WHAT THIS TOOL WILL NOT DO: decide E1-E7.  It prints the material and the
mechanical verdict of §5.4; the reading against the expected shapes is written
by a person into the results index.
"""
import csv
import glob
import json
import os
import re
import sys

# ds §5.3.  Duplicated from HI_SFB_G22_T_OP_NS (hi_sfb.h) rather than parsed
# out of it: this is the READING side and it must be able to disagree with a
# probe build, which is exactly the case a stale binary produces.
G22_T_OP_NS = 300.0
# ds §5.4: `victim_works` wants two orders of magnitude between the twins.
VICTIM_WORKS_RATIO = 100.0
# ds §5.5, the fingerprint: dcoh_geometry's measured legs
# (log/dcoh_geometry/geom_20260825_161026/geometry.json, `owned`).  t_cold is a
# read of a line the DCOH does not hold and need not write a victim back for;
# t_thrash pays the DCOH's own victim writeback first.  Printed beside an OVER
# cell's t_op so a reader can see which one it sits on; never judged here.
T_HIT_NS = 120.0
T_COLD_NS = 517.5
T_THRASH_NS = 769.2
# ds §5.6: `chaX_occ_per_ins` is TOR_OCCUPANCY.IA / TOR_INSERTS.IA, i.e. UNCORE
# CYCLES per insert (the raw counter ratio -- 3.53e10 / 1.92e8 = 183.6 on the
# 2026-08-26 run).  The probe pins the uncore to ratio 0x17 = 2.3 GHz
# (plat_uncore_pin_all(0x17), manifest `uncore_pinned`), so cycles convert to
# ns at this one rate.  sf_evict_ack's +304 ns is 700 cycles.
UNCORE_HZ = 2.3e9

# ds §4.1: the cells on which G22 is a SIGNAL, not a gate -- a device the
# filter really evicted must refetch from the host, so its t_op LEAVING the hit
# region is the measurement, not a voided cell.  ds §4.2 adds the P ladder
# between the two edges (p23 .. p28); they are read the same way.
OVER_CELLS = ("p23", "p24", "p25", "over26", "p28", "over32")
CELLS = ("victim", "pinfit", "nonres") + OVER_CELLS

# The probe's own G22 line, which carries the BUSY-time rate.  Preferred over
# the `dev_ops_per_s` CSV column, and that is not a style choice:
#
#   a `serialize` leg has a finite TIMES (2^24 - 2^k) and the probe holds the
#   window open for window_s + 5 s of slack, so an engine that finishes early
#   idles for the rest.  `dev_ops_per_s` is ops / WALL WINDOW and is diluted by
#   that tail; the log line divides the same ops by the time port 0 was
#   actually issuing.  Measured on the run that caught it
#   (log/ldir_sf_busy/mixture_20260826_0319): 401 ns/op from the column, 164
#   ns/op from the busy time, on a cell whose warm-up independently says 164.
#
# The column is still read when the line is absent (an older probe build), and
# the table says WHICH source each number came from -- a mixed campaign that
# silently averaged the two would be unreadable.
_G22_RE = re.compile(
    r"G22 \(residency\): device ([\d.]+) Mop/s busy = ([\d.]+) ns/op")
# G18c: the monitor's shared timer across the shutter.  This is what licenses
# reading an in-window `dev_snpinv_per_s` of 0 as a RESULT -- G18's own burst
# runs after the co-run and only proves the monitor works THEN.  A frozen timer
# here means the capture channels went down inside the co-run, and the two
# readings are opposite conclusions about whether the host tracks the device.
_G18C_RE = re.compile(r"G18c \(monitor up during the window\): .*-> (RUNNING|FROZEN)")


def _f(v):
    try:
        return float(v) if v not in (None, "") else None
    except ValueError:
        return None


def _fmt(v, f="%.1f"):
    return "n/a" if v is None else (f % v)


def _median(xs):
    xs = sorted(x for x in xs if x is not None)
    if not xs:
        return None
    return xs[len(xs) // 2] if len(xs) % 2 else 0.5 * (xs[len(xs) // 2 - 1] + xs[len(xs) // 2])


def cell_dir(run_dir):
    """The probe's own output directory under an arm directory, or the arm itself."""
    if os.path.exists(os.path.join(run_dir, "result.csv")):
        return run_dir
    hits = sorted(glob.glob(os.path.join(run_dir, "sfb_*__*")))
    hits = [h for h in hits if os.path.exists(os.path.join(h, "result.csv"))]
    return hits[0] if hits else run_dir


def read_rows(run_dir):
    d = cell_dir(run_dir)
    with open(os.path.join(d, "result.csv")) as f:
        rows = [r for r in csv.DictReader(f) if r.get("cha_rel") == "same"]
    man = {}
    mp = os.path.join(d, "manifest.json")
    if os.path.exists(mp):
        with open(mp) as f:
            man = json.load(f)
    return d, man, rows


def g22_ns_from_logs(cell_d, seq):
    """The busy-time ns/op the probe itself computed for cell @seq, or None."""
    for path in sorted(glob.glob(os.path.join(cell_d, "raw", "cell.%04d.*.log" % seq))):
        m = _G22_RE.search(open(path).read())
        if m:
            return float(m.group(2))
    return None


def g18c_ok(cell_d, seq):
    """True/False if the cell logged G18c, None if it did not (older build)."""
    for path in sorted(glob.glob(os.path.join(cell_d, "raw", "cell.%04d.*.log" % seq))):
        m = _G18C_RE.search(open(path).read())
        if m:
            return m.group(1) == "RUNNING"
    return None


def loaded(rows, pmon_pass):
    """The rung-10 rows of one PMON pass -- the cells where the device runs.

    Rung 0 parks the device arena (home_interf_probe.c step 4d), so a rung-0
    row has no dev_ops_per_s at all and G22 has nothing to judge there."""
    out = []
    for r in rows:
        if int(r.get("pmon_pass", 0)) != pmon_pass:
            continue
        if (_f(r.get("press_target_gib_s")) or 0.0) == 0.0:
            continue
        out.append(r)
    return out


def baseline(rows, pmon_pass):
    return [r for r in rows
            if int(r.get("pmon_pass", 0)) == pmon_pass
            and (_f(r.get("press_target_gib_s")) or 0.0) == 0.0]


def t_op_list(cell_d, rows):
    """[(ns per op, source)] for every LOADED cell, busy-time first."""
    out = []
    for r in loaded(rows, 5) + loaded(rows, 4):
        seq = r.get("cell_seq")
        ns = g22_ns_from_logs(cell_d, int(seq)) if seq not in (None, "") else None
        if ns is not None:
            out.append((ns, "busy"))
            continue
        ops = _f(r.get("dev_ops_per_s"))
        if ops:
            # ds §5.3, the denominator note: this one is diluted whenever the
            # serialize leg ran out of TIMES inside the window.  Labelled so a
            # reader can see which rows it applies to.
            out.append((1e9 / ops, "window"))
    return out


def check_g22(run_dir):
    """ds §5.3 G22.  Returns 0 when every loaded cell is resident."""
    d, man, rows = read_rows(run_dir)
    mode = man.get("arena_mode")
    print("[G22] %s" % d)
    print("      arena_mode=%s arena_port=%s arena_lines=%s band_k=%s band_bits=%s"
          % (mode, man.get("arena_port"), man.get("arena_lines"),
             man.get("arena_band_k"), man.get("arena_band_bits")))
    print("      G23 buckets=%s max=%s ok=%s (W=4)"
          % (man.get("arena_bucket_n"), man.get("arena_bucket_max"),
             man.get("arena_bucket_ok")))
    if mode != "serialize":
        # ds §3.3: an open loop delivers the rung's cap whether it hits or
        # misses.  Reading a latency out of that number is the mistake issue
        # §1 was made of, so it is refused rather than reported.
        print("      REFUSED: arena_mode=%s -- t_op is only a latency under a "
              "closed loop (ds §3.3)" % mode)
        return 2
    ns = t_op_list(d, rows)
    if not ns:
        print("      FAIL: no loaded cell reported a device rate -- the device "
              "did not run (issue §11: --clst refuses a PRESSURE launch)")
        return 1
    bad = 0
    for t, src in sorted(ns):
        ok = t <= G22_T_OP_NS
        bad += 0 if ok else 1
        print("      %6.0f ns/op  (%s)  %s" % (t, src, "ok" if ok else "FAIL"))
    med = _median([t for t, _ in ns])
    print("      median %.0f ns/op against the %.0f ns bound -> %s"
          % (med, G22_T_OP_NS, "RESIDENT" if bad == 0 else "NOT RESIDENT"))
    if 0 < bad < len(ns):
        print("      NOTE: mixed -- some cells resident, some not.  That is a "
              "third state this construction does not model (ds §5.3); do not "
              "average it.")
    return 1 if bad else 0


def cell_summary(run_dir):
    d, man, rows = read_rows(run_dir)
    p4, p5 = loaded(rows, 4), loaded(rows, 5)
    b4, b5 = baseline(rows, 4), baseline(rows, 5)
    ns = t_op_list(d, rows)
    med_ns = _median([t for t, _ in ns])
    src = "busy" if any(s == "busy" for _, s in ns) else ("window" if ns else None)
    med_ops = (1e9 / med_ns) if med_ns else None
    return {
        "cell": os.path.basename(os.path.normpath(run_dir)),
        "band_bits": man.get("arena_band_bits"),
        "pin_ways": man.get("pin_ways"),
        "buckets": man.get("arena_bucket_n"),
        "bucket_max": man.get("arena_bucket_max"),
        "dev_ops_per_s": med_ops,
        "t_op_ns": med_ns,
        "t_op_src": src,
        "G22": (med_ns is not None and med_ns <= G22_T_OP_NS),
        "sf_evict_per_s": _median([_f(r.get("sf_evict_per_s")) for r in p4]),
        "sf_evict_per_s_rung0": _median([_f(r.get("sf_evict_per_s")) for r in b4]),
        "chaX_ins_per_s": _median([_f(r.get("chaX_ins_per_s")) for r in p5]),
        "chaX_ins_per_s_rung0": _median([_f(r.get("chaX_ins_per_s")) for r in b5]),
        "dev_snpinv_per_s": _median([_f(r.get("dev_snpinv_per_s")) for r in p5]),
        "clst_h2d_per_s": _median([_f(r.get("clst_h2d_per_s")) for r in p5]),
        "f_dev": _median([_f(r.get("f_dev")) for r in p5]),
        "has_clst": any(r.get("dev_snpinv_per_s") not in (None, "") for r in p5),
        # G18: the probe stores to lines the device holds and checks the
        # monitor moves.  A 0 here means the monitor CANNOT see a host ->
        # device invalidation at all, so `dev_snpinv_per_s = 0` is NO CAPTURE
        # and must never be read as NO SNOOP -- that confusion is what this
        # investigation was opened on.  Measured 2026-08-26: a read-only BAR2
        # handle failed the per-cell re-arm on 12 of 12 cells and every CLST
        # column came back a clean, meaningless zero.
        "clst_ok": all(_f(r.get("clst_ok")) == 1.0 for r in p5
                       if r.get("clst_ok") not in (None, "")),
        "clst_seen": any(r.get("clst_ok") not in (None, "") for r in p5),
        "g18c": all(g18c_ok(d, int(r["cell_seq"])) is not False for r in p5
                    if r.get("cell_seq") not in (None, "")),
        "g18c_seen": any(g18c_ok(d, int(r["cell_seq"])) is not None for r in p5
                         if r.get("cell_seq") not in (None, "")),
        # The run's CUMULATIVE host->device state changes, from the manifest.
        # It is the sanity check on the in-window delta: a run that recorded
        # thousands of `valid -> I` beats overall and ZERO inside its shutters
        # is telling you something about the delta, not about the device.
        "clst_host_events_run": man.get("clst_host_events"),
    }


def verdict(v, p):
    """ds §5.4, verbatim.  `v` is the victim cell, `p` its pinfit twin."""
    if not v["has_clst"]:
        # The exact mistake device_cached_not_tracked was opened on: a MISSING
        # CLST column read as 0.0 scores `not attributed` from an instrument
        # that was never armed.
        return "NO-CLST", {}
    if v.get("g18c_seen") and not v.get("g18c"):
        # The capture channels went down inside the co-run.  The in-window
        # zeros are no capture, and G18's post-co-run burst cannot speak for
        # them -- it tests the monitor at a different moment.
        return "CLST-VOID (G18c: the monitor was FROZEN during the window)", {}
    if v.get("clst_seen") and not v.get("clst_ok"):
        # The same mistake one step further in: the column EXISTS, the monitor
        # was armed, and G18's self-witness still says it cannot see a host ->
        # device invalidation.  Its zeros are no capture, not no snoop.
        return "CLST-VOID (G18 self-witness failed)", {}
    sfe_v = v["sf_evict_per_s"] or 0.0
    sfe_p = p["sf_evict_per_s"] or 0.0
    pred = {
        "victim_works": sfe_v >= VICTIM_WORKS_RATIO * sfe_p,
        "attributed": (v["dev_snpinv_per_s"] or 0.0) > 0.0,
        "refetch": ((v["chaX_ins_per_s"] or 0.0) - (p["chaX_ins_per_s"] or 0.0)) > 0.0,
    }
    if pred["victim_works"] and pred["attributed"]:
        verd = "MIXTURE_OK"
    elif pred["victim_works"]:
        verd = "SF_EVICTS_PIN_NOT_DEVICE"
    else:
        verd = "DEVICE_HOLDS_NO_SF_WAY"
    # THE IN-WINDOW ZERO IS NOT AUTOMATICALLY A NEGATIVE (2026-08-26).  G18
    # proves the monitor CAN see a host -> device invalidation and G18c proves
    # the block was running across the shutter -- but neither proves the
    # per-cell DELTA survives the hardware ring RESET the re-arm performs.
    # Measured: G18's 16 stores produced 4-8 beats while the same cell's 5008
    # in-window pokes produced 0, and the run as a whole recorded thousands.
    # Three orders apart is a statement about the instrument, so the verdict
    # refuses to pick a side rather than reporting `not attributed`.
    if not pred["attributed"] and (v.get("clst_host_events_run") or 0) > 0:
        verd += (" [attributed NOT ESTABLISHED: the in-window delta is 0 but "
                 "the run recorded %s host valid->I beats outside it]"
                 % v["clst_host_events_run"])
    if pred["attributed"] and not pred["refetch"]:
        verd += " (PRQ blind: §12's anomaly survives the HIT construction)"
    return verd, pred


def price(cell_run_dir):
    """ds §5.6: what a device victim costs the CHA, from pass 1.

    Returns a dict or None when the arm has no pass-1 rows.  rung 0 is the
    same pin pool with the device PARKED (every victim a host line); rung 10
    adds the device's 4 lines per set.  The difference in TOR_OCCUPANCY.IA per
    IA insert, times the insert rate, is the extra TOR-time per second the
    device's presence costs CHA X; divided by the device's refetch rate it is
    the TOR-time per device victim -- sf_evict_ack's +304 ns is the prediction.
    The host bystander's latency is NOT this number: the eviction is posted
    (sf_evict_ack H2), so co_p50 at rung 0 and rung 10 are expected equal."""
    d, man, rows = read_rows(cell_run_dir)
    p1_10, p1_0 = loaded(rows, 1), baseline(rows, 1)
    if not p1_10 or not p1_0:
        return None
    occ10 = _median([_f(r.get("chaX_occ_per_ins")) for r in p1_10])
    occ0 = _median([_f(r.get("chaX_occ_per_ins")) for r in p1_0])
    ins10 = _median([_f(r.get("chaX_ins_per_s")) for r in p1_10])
    ins0 = _median([_f(r.get("chaX_ins_per_s")) for r in p1_0])
    dev = _median([_f(r.get("dev_ops_per_s")) for r in p1_10 + loaded(rows, 4)])
    # the busy-time device rate (G22's) when the log carries it, else the column
    t_ops = t_op_list(d, rows)
    t_med = _median([t for t, _ in t_ops])
    dev_busy = (1e9 / t_med) if t_med else dev
    sfe = _median([_f(r.get("sf_evict_per_s")) for r in loaded(rows, 4)])
    resident = (t_med is not None and t_med <= G22_T_OP_NS)
    cyc_ns = 1e9 / UNCORE_HZ
    out = {
        "occ_cyc_per_ins_rung0": occ0, "occ_cyc_per_ins_rung10": occ10,
        "ins_per_s_rung0": ins0, "ins_per_s_rung10": ins10,
        "dev_ops_per_s": dev_busy, "sf_evict_per_s": sfe,
        "d_occ_cyc_per_ins": None, "extra_tor_ns_per_s": None,
        "c_dev_ns": None, "f_dev_lb": None,
        # the per-cell spread of the rung-0 and rung-10 medians' inputs, so a
        # zero can be given an upper bound instead of being read as exact
        "occ_spread_cyc": None,
    }
    occs = [_f(r.get("chaX_occ_per_ins")) for r in p1_10 + p1_0]
    occs = [x for x in occs if x is not None]
    if occs:
        out["occ_spread_cyc"] = max(occs) - min(occs)
    if occ0 is not None and occ10 is not None and ins10:
        out["d_occ_cyc_per_ins"] = occ10 - occ0
        out["extra_tor_ns_per_s"] = (occ10 - occ0) * cyc_ns * ins10
        if dev_busy:
            out["c_dev_ns"] = (occ10 - occ0) * cyc_ns * ins10 / dev_busy
            if out["occ_spread_cyc"] is not None:
                out["c_dev_ub_ns"] = out["occ_spread_cyc"] * cyc_ns * ins10 / dev_busy
    # f_dev's device-side lower bound only means something when the device is
    # REFETCHING (not resident): a hitting device inserts nothing.
    if dev_busy and sfe is not None and not resident:
        out["f_dev_lb"] = dev_busy / (dev_busy + sfe)
    return out


def over_verdict(o, p):
    """ds §5.5, verbatim.  `o` is an OVER cell (P alone > 25), `p` its pinfit
    twin.

    G18 IS NOT A SELF-WITNESS HERE.  G18 stores to 16 lines "the device holds
    right now" and expects valid->I beats; on an OVER cell whether the device
    still holds them is the thing being measured, so its +0 is read as the
    `post_holds` predicate beside t_op, never as CLST-VOID.  The monitor's
    liveness on these cells is pinfit's G18 in the same campaign (same
    bitstream, same code path, minutes apart) plus G18b/G18c.  The CLST guards
    that remain are the two that speak about the instrument alone."""
    if not o["has_clst"]:
        return "NO-CLST", {}
    if o.get("g18c_seen") and not o.get("g18c"):
        return "CLST-VOID (G18c: the monitor was FROZEN during the window)", {}
    sfe_o = o["sf_evict_per_s"] or 0.0
    sfe_p = p["sf_evict_per_s"] or 0.0
    pred = {
        "pool_churns": sfe_o >= VICTIM_WORKS_RATIO * sfe_p,
        "attributed": (o["dev_snpinv_per_s"] or 0.0) > 0.0,
        "resident": (o["t_op_ns"] is not None and o["t_op_ns"] <= G22_T_OP_NS),
        "post_holds": bool(o.get("clst_ok")) if o.get("clst_seen") else None,
        "refetch": ((o["chaX_ins_per_s"] or 0.0) - (p["chaX_ins_per_s"] or 0.0)) > 0.0,
    }
    if not pred["pool_churns"]:
        verd = "OVER_NOT_ASKED"
    elif pred["attributed"]:
        verd = "OVER_DEVICE_EVICTED"
    elif pred["resident"]:
        verd = "OVER_DEVICE_SURVIVES"
    elif pred["post_holds"] is False:
        verd = "OVER_DEVICE_LOST_LINES"
    else:
        verd = "OVER_RESIDENCY_LOST_UNATTRIBUTED"
    if not pred["attributed"] and (o.get("clst_host_events_run") or 0) > 0:
        verd += (" [attributed NOT ESTABLISHED: the in-window delta is 0 but "
                 "the run recorded %s host valid->I beats outside it]"
                 % o["clst_host_events_run"])
    if pred["attributed"] and not pred["refetch"]:
        verd += " (PRQ blind: §12's anomaly survives the HIT construction)"
    return verd, pred


def main(argv):
    if len(argv) >= 3 and argv[1] == "--g22":
        return check_g22(argv[2])
    if len(argv) != 2:
        print(__doc__)
        return 2
    campaign = argv[1]
    cells = {}
    for name in CELLS:
        d = os.path.join(campaign, name)
        if os.path.isdir(d) and glob.glob(os.path.join(d, "*", "result.csv")) \
                or os.path.exists(os.path.join(d, "result.csv")):
            cells[name] = cell_summary(d)
    if not cells:
        print("no cell directories under", campaign)
        return 2
    cols = ["cell", "band_bits", "pin_ways", "buckets", "bucket_max", "t_op_ns",
            "t_op_src", "G22", "sf_evict_per_s", "sf_evict_per_s_rung0",
            "chaX_ins_per_s", "dev_snpinv_per_s", "clst_h2d_per_s", "clst_ok",
            "g18c", "clst_host_events_run", "f_dev"]
    for name in CELLS:
        if name in cells:
            print(" | ".join("%s=%s" % (c, cells[name].get(c)) for c in cols))
    rc = 0
    judged = 0
    if "victim" in cells and "pinfit" in cells:
        judged += 1
        verd, pred = verdict(cells["victim"], cells["pinfit"])
        for k, val in pred.items():
            print("%-14s %s" % (k, val))
        print("VERDICT (ds §5.4):", verd)
        if not cells["victim"]["G22"]:
            print("  ...but the victim cell FAILED G22, so the verdict above "
                  "is about a family the device was not holding (ds §4).")
            rc = 1
    for name in OVER_CELLS:
        if name in cells and "pinfit" in cells:
            judged += 1
            verd, pred = over_verdict(cells[name], cells["pinfit"])
            for k, val in pred.items():
                print("%-14s %s" % (k, val))
            o, p = cells[name], cells["pinfit"]
            if o["t_op_ns"] is not None and p["t_op_ns"] is not None:
                print("t_op          %.0f ns against pinfit's %.0f (+%.0f ns/op; "
                      "an UPPER bound on the back-invalidation, ds §10 item 9)"
                      % (o["t_op_ns"], p["t_op_ns"], o["t_op_ns"] - p["t_op_ns"]))
                print("fingerprint   t_op - t_hit %+.0f, - t_cold %+.0f, - t_thrash "
                      "%+.0f ns (geometry.json; t_cold = taken by an external "
                      "invalidation, t_thrash = the DCOH's own replacement)"
                      % (o["t_op_ns"] - T_HIT_NS, o["t_op_ns"] - T_COLD_NS,
                         o["t_op_ns"] - T_THRASH_NS))
            print("VERDICT (ds §5.5, %s vs pinfit):" % name, verd)
    if not judged:
        print("VERDICT: not computable -- need `pinfit` and one of "
              "`victim` / `over26` / `over32`")
        rc = 2
    # ds §5.6: the price, wherever pass 1 ran.  pinfit is the zero control.
    for name in ("pinfit",) + OVER_CELLS:
        if name not in cells:
            continue
        pr = price(os.path.join(campaign, name))
        if pr is None:
            continue
        print("PRICE (ds §5.6, %s): TOR.IA occ/ins rung0 %s rung10 %s uncore cyc "
              "(cell spread %s) -> d_occ %s cyc = %s ns per IA insert; IA ins/s %s; "
              "extra TOR %s ns/s; device %s op/s; c_dev = %s ns per device victim "
              "(spread-bound %s ns; sf_evict_ack predicts +304); f_dev_lb = %s"
              % (name, _fmt(pr["occ_cyc_per_ins_rung0"], "%.2f"),
                 _fmt(pr["occ_cyc_per_ins_rung10"], "%.2f"),
                 _fmt(pr["occ_spread_cyc"], "%.2f"),
                 _fmt(pr["d_occ_cyc_per_ins"], "%.2f"),
                 _fmt(None if pr["d_occ_cyc_per_ins"] is None
                      else pr["d_occ_cyc_per_ins"] * 1e9 / UNCORE_HZ, "%.3f"),
                 _fmt(pr["ins_per_s_rung10"], "%.3e"),
                 _fmt(pr["extra_tor_ns_per_s"], "%.3e"), _fmt(pr["dev_ops_per_s"], "%.3e"),
                 _fmt(pr["c_dev_ns"]), _fmt(pr.get("c_dev_ub_ns")),
                 _fmt(pr["f_dev_lb"], "%.3f")))
    dest = os.path.join(campaign, "summary_mixture.csv")
    with open(dest, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for name in CELLS:
            if name in cells:
                w.writerow(cells[name])
    print("wrote", dest)
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
