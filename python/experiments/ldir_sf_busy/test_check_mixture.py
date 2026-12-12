"""
test_check_mixture -- pin ds 2026-08-26-mixture-pressure §5.3's G22 threshold
and §5.4's three predicates.  They are the experiment's reading rule, written
before the run; a threshold changed here is a methodology change and belongs in
the ds first.

The numbers the G22 cases use are dcoh_geometry's measured ones -- t_hit 120,
t_cold 517, t_thrash(owned) 769 -- because the whole point of the gate is to
sit between the first and the other two with room on both sides.
"""
import csv
import json
import os

import check_mixture as cm

HEADER = ["schema_version", "cell_seq", "cha_rel", "pmon_pass",
          "press_target_gib_s", "dev_ops_per_s", "sf_evict_per_s",
          "chaX_ins_per_s", "chaX_occ_per_ins", "dev_snpinv_per_s",
          "clst_h2d_per_s", "clst_ok", "f_dev"]


def _write_cell(root, name, rows, manifest):
    # over26 / over32 run the victim LINE (ds §4.1): hi_sfb_pin_check only
    # asks for P + N_dev > 25, and the line key carries pin_ways.
    d = os.path.join(root, name, "sfb_intraC__alloc_dev_" +
                     ("pinfit" if name == "pinfit" else "victim"))
    os.makedirs(d)
    with open(os.path.join(d, "result.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=HEADER)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    with open(os.path.join(d, "manifest.json"), "w") as f:
        json.dump(manifest, f)
    return os.path.join(root, name)


def _rows(t_op_ns, sfe, prq, snpinv, sfe0=15.0, prq0=1e3):
    """One rep's four cells: rungs {0, 10} x passes {4, 5}."""
    ops = 1e9 / t_op_ns
    return [
        {"cell_seq": 0, "cha_rel": "same", "pmon_pass": 4,
         "press_target_gib_s": 0.0, "sf_evict_per_s": sfe0, "chaX_ins_per_s": prq0},
        {"cell_seq": 1, "cha_rel": "same", "pmon_pass": 5,
         "press_target_gib_s": 0.0, "chaX_ins_per_s": prq0, "dev_snpinv_per_s": 0.0},
        {"cell_seq": 2, "cha_rel": "same", "pmon_pass": 4,
         "press_target_gib_s": 10.0, "dev_ops_per_s": ops, "sf_evict_per_s": sfe},
        {"cell_seq": 3, "cha_rel": "same", "pmon_pass": 5,
         "press_target_gib_s": 10.0, "dev_ops_per_s": ops, "chaX_ins_per_s": prq,
         "dev_snpinv_per_s": snpinv, "clst_h2d_per_s": snpinv, "f_dev": 0.5},
    ]


MAN = {"arena_mode": "serialize", "arena_port": 0, "arena_lines": 128,
       "arena_band_k": 32, "arena_band_bits": 2045, "pin_ways": 22,
       "arena_bucket_n": 32, "arena_bucket_max": 4, "arena_bucket_ok": 1}


def _write_g22_log(arm, seq, ns, ran_out=1):
    """The probe's own G22 line, as home_interf_probe.c writes it."""
    d = glob_cell(arm)
    os.makedirs(os.path.join(d, "raw"), exist_ok=True)
    with open(os.path.join(d, "raw", "cell.%04d.alloc.same.p5.rep0.log" % seq), "w") as f:
        f.write("G22 (residency): device %.3f Mop/s busy = %.0f ns/op against "
                "the 300 ns hit bound -> ok (14952989 ops, busy 2.460 s of a "
                "6.000 s window, ran_out=%d; dev_ops_per_s column reads 2.492 "
                "Mop/s)\n" % (1e3 / ns, ns, ran_out))


def glob_cell(arm):
    import glob as _g
    return _g.glob(os.path.join(arm, "sfb_intraC__alloc_dev_*"))[0]


def test_busy_time_beats_the_diluted_column(tmp_path):
    """THE CORRECTION OF 2026-08-26.  A serialize leg that runs out of TIMES
    idles for the rest of a 6 s window, so `dev_ops_per_s` (ops / WALL window)
    reads 401 ns/op on a cell that is really hitting at 164.  The probe's own
    G22 line divides by the BUSY time; this tool must prefer it, and must say
    which source it used."""
    arm = _write_cell(str(tmp_path), "victim", _rows(401.0, 2.1e6, 5e6, 4900), MAN)
    assert cm.check_g22(arm) == 1                      # the column alone fails
    for seq in (2, 3):
        _write_g22_log(arm, seq, 164.0)
    assert cm.check_g22(arm) == 0                      # the busy time passes
    summ = cm.cell_summary(arm)
    assert summ["t_op_src"] == "busy" and abs(summ["t_op_ns"] - 164.0) < 1e-9


def test_g22_threshold_is_the_ds_number():
    """300 ns, and the bound itself passes.  It may not be widened at read
    time: a t_op between 300 and 500 is a third state, not a loose gate."""
    assert cm.G22_T_OP_NS == 300.0


def test_g22_resident(tmp_path):
    arm = _write_cell(str(tmp_path), "victim", _rows(176.0, 2.1e6, 5e6, 4900), MAN)
    assert cm.check_g22(arm) == 0


def test_g22_thrash_is_a_failure(tmp_path):
    """769 ns/op is issue §12's arena -- the one every HOST-side gate passed."""
    arm = _write_cell(str(tmp_path), "nonres", _rows(769.0, 20.0, 1e3, 0.0),
                      dict(MAN, arena_band_bits=0, arena_bucket_n=16,
                           arena_bucket_max=8, arena_bucket_ok=0))
    assert cm.check_g22(arm) == 1


def test_g22_refuses_an_open_loop(tmp_path):
    """Under TGEN_MODE_PRESSURE the rate is the rung's cap, hit or miss alike
    (ds §3.3).  Reading a latency out of it is issue §1's mistake, so it is
    refused (2) rather than answered."""
    arm = _write_cell(str(tmp_path), "victim", _rows(120.0, 2.1e6, 5e6, 4900),
                      dict(MAN, arena_mode="pressure"))
    assert cm.check_g22(arm) == 2


def test_g22_no_device_ops_is_a_failure(tmp_path):
    """issue §11: --clst refuses a PRESSURE launch and the cell completes
    SILENTLY with zero device ops.  An empty column is not a pass."""
    rows = _rows(120.0, 2.1e6, 5e6, 4900)
    for r in rows:
        r["dev_ops_per_s"] = ""
    arm = _write_cell(str(tmp_path), "victim", rows, MAN)
    assert cm.check_g22(arm) == 1


def _summ(**kw):
    base = {"has_clst": True, "clst_seen": True, "clst_ok": True,
            "g18c": True, "g18c_seen": True, "clst_host_events_run": 0,
            "sf_evict_per_s": 0.0, "chaX_ins_per_s": 0.0,
            "dev_snpinv_per_s": 0.0}
    base.update(kw)
    return base


def test_verdict_mixture_ok():
    v = _summ(sf_evict_per_s=2.1e6, chaX_ins_per_s=5e6, dev_snpinv_per_s=4900)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    verd, pred = cm.verdict(v, p)
    assert pred == {"victim_works": True, "attributed": True, "refetch": True}
    assert verd == "MIXTURE_OK"


def test_verdict_sf_evicts_the_pin_not_the_device():
    """The filter victimises, but CLST never saw the device invalidated: the
    entry it took was a pin line (ds §5.4 row 2)."""
    v = _summ(sf_evict_per_s=2.1e6, chaX_ins_per_s=5e6, dev_snpinv_per_s=0.0)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    verd, _ = cm.verdict(v, p)
    assert verd == "SF_EVICTS_PIN_NOT_DEVICE"


def test_verdict_no_sf_way():
    """26 > 25 and nothing evicts.  This time it cannot be blamed on
    residency -- that is what G22 is for (ds §5.4 row 3)."""
    v = _summ(sf_evict_per_s=18.0, chaX_ins_per_s=1e3, dev_snpinv_per_s=0.0)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    verd, _ = cm.verdict(v, p)
    assert verd == "DEVICE_HOLDS_NO_SF_WAY"


def test_verdict_prq_blind_is_appended_not_substituted():
    """§5.4 row 4: invalidated but no extra PRQ insert => PRQ is not a
    witness of attribution, only CLST is.  It qualifies the verdict, it does
    not replace it."""
    v = _summ(sf_evict_per_s=2.1e6, chaX_ins_per_s=1e3, dev_snpinv_per_s=4900)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    verd, pred = cm.verdict(v, p)
    assert pred["refetch"] is False
    assert verd.startswith("MIXTURE_OK") and "PRQ blind" in verd


def test_a_failed_g18_selftest_voids_the_zeros():
    """THE SECOND BUG OF 2026-08-26.  The BAR2 handle used for the per-cell
    CLST re-arm was opened READ-ONLY, so every re-arm returned -EPERM, the
    rings were never cleared, and dev_snpinv_per_s came back 0.0 on all 12
    cells.  Read naively that is `not attributed`; it is actually `no
    capture`, and clst_ok = 0 is the probe saying so."""
    v = _summ(clst_ok=False, sf_evict_per_s=2.1e6, chaX_ins_per_s=5e6,
              dev_snpinv_per_s=0.0)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    verd, pred = cm.verdict(v, p)
    assert verd.startswith("CLST-VOID") and pred == {}


def test_a_frozen_monitor_during_the_window_voids_the_zeros():
    """G18's burst runs AFTER the co-run, so it can pass on a monitor that
    went down in the middle of the window.  G18c is the only thing that speaks
    for the window itself, and it outranks G18."""
    v = _summ(g18c=False, clst_ok=True, sf_evict_per_s=2.1e6,
              chaX_ins_per_s=5e6, dev_snpinv_per_s=0.0)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    verd, pred = cm.verdict(v, p)
    assert verd.startswith("CLST-VOID") and "G18c" in verd and pred == {}


def test_an_in_window_zero_beside_a_nonzero_run_total_is_not_a_negative():
    """G18 says the monitor CAN see it and G18c says the block was up across
    the shutter -- but neither proves the per-cell delta survives the hardware
    ring RESET.  When the run as a whole recorded the very same beats outside
    the window, the verdict must say NOT ESTABLISHED, not `not attributed`."""
    v = _summ(sf_evict_per_s=2.1e6, chaX_ins_per_s=5e6, dev_snpinv_per_s=0.0,
              clst_host_events_run=4359)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    verd, pred = cm.verdict(v, p)
    assert pred["attributed"] is False
    assert "NOT ESTABLISHED" in verd and "4359" in verd
    # and it does NOT fire when the monitor really saw nothing all run
    v["clst_host_events_run"] = 0
    assert "NOT ESTABLISHED" not in cm.verdict(v, p)[0]


def test_verdict_needs_clst():
    """A run without --clst emits schema 6, which has no dev_snpinv_per_s
    column at all.  Reading that absence as 0 would score `not attributed`
    from an instrument that never ran -- the mistake this investigation was
    opened on."""
    v = _summ(has_clst=False, sf_evict_per_s=2.1e6, chaX_ins_per_s=5e6)
    p = _summ(sf_evict_per_s=16.0)
    assert cm.verdict(v, p)[0] == "NO-CLST"


def test_victim_works_wants_two_orders(tmp_path):
    """99x is not 100x.  The ratio is the ds's, not a judgement call."""
    v = _summ(sf_evict_per_s=99.0 * 16.0, chaX_ins_per_s=5e6, dev_snpinv_per_s=4900)
    p = _summ(sf_evict_per_s=16.0, chaX_ins_per_s=1e3)
    assert cm.verdict(v, p)[1]["victim_works"] is False
    v["sf_evict_per_s"] = 100.0 * 16.0
    assert cm.verdict(v, p)[1]["victim_works"] is True


def test_campaign_table(tmp_path):
    root = str(tmp_path)
    _write_cell(root, "victim", _rows(176.0, 2.1e6, 5e6, 4900), MAN)
    _write_cell(root, "pinfit", _rows(150.0, 16.0, 1e3, 0.0), dict(MAN, pin_ways=21))
    _write_cell(root, "nonres", _rows(769.0, 20.0, 1e3, 0.0),
                dict(MAN, arena_band_bits=0, arena_bucket_n=16,
                     arena_bucket_max=8, arena_bucket_ok=0))
    assert cm.main(["check_mixture.py", root]) == 0
    with open(os.path.join(root, "summary_mixture.csv")) as f:
        got = {r["cell"]: r for r in csv.DictReader(f)}
    assert set(got) == {"victim", "pinfit", "nonres"}
    assert got["victim"]["G22"] == "True" and got["nonres"]["G22"] == "False"
    assert got["nonres"]["buckets"] == "16"


def test_campaign_flags_a_non_resident_victim(tmp_path):
    """The verdict is still printed, but the run says it is about a family the
    device was not holding -- and exits non-zero so a driver stops."""
    root = str(tmp_path)
    _write_cell(root, "victim", _rows(769.0, 2.1e6, 5e6, 4900), MAN)
    _write_cell(root, "pinfit", _rows(150.0, 16.0, 1e3, 0.0), dict(MAN, pin_ways=21))
    assert cm.main(["check_mixture.py", root]) == 1


# ---- ds §5.5: the OVER cells, added after the first run ----------------------

def _over(**kw):
    base = _summ(t_op_ns=120.0)
    base.update(kw)
    return base


def test_over_not_asked_when_the_pool_does_not_churn():
    """P = 26 alone must overflow the set (device_cached_not_tracked §2 measured
    1.9e5 evictions/s there).  If it does not, the filter was never made to
    choose, and nothing else in the cell may be read (ds §5.5 row 1)."""
    o = _over(sf_evict_per_s=70.0, chaX_ins_per_s=0.0, dev_snpinv_per_s=0.0)
    p = _summ(sf_evict_per_s=60.0, chaX_ins_per_s=0.0, t_op_ns=120.0)
    verd, pred = cm.over_verdict(o, p)
    assert pred["pool_churns"] is False and verd == "OVER_NOT_ASKED"


def test_over_device_evicted():
    """The pool churns AND CLST saw the device invalidated: the filter picked
    the device (ds §5.5 row 2).  t_op leaving the hit region is consistent,
    not required -- attribution is CLST's alone."""
    o = _over(sf_evict_per_s=2.3e7, chaX_ins_per_s=5e5, dev_snpinv_per_s=4900,
              t_op_ns=410.0)
    p = _summ(sf_evict_per_s=60.0, chaX_ins_per_s=0.0, t_op_ns=120.0)
    verd, pred = cm.over_verdict(o, p)
    assert pred == {"pool_churns": True, "attributed": True,
                    "resident": False, "post_holds": True, "refetch": True}
    assert verd == "OVER_DEVICE_EVICTED"


def test_over_device_survives():
    """Hundreds of thousands of victim selections per set per second, the
    device's four entries never among them, t_op still t_hit: the device's
    entry is outside this pressure's victim pool, and THIS time residency is
    proven (ds §5.5 row 3)."""
    o = _over(sf_evict_per_s=2.3e7, chaX_ins_per_s=0.0, dev_snpinv_per_s=0.0,
              t_op_ns=121.0)
    p = _summ(sf_evict_per_s=60.0, chaX_ins_per_s=0.0, t_op_ns=120.0)
    verd, pred = cm.over_verdict(o, p)
    assert pred["resident"] is True and verd == "OVER_DEVICE_SURVIVES"


def test_over_residency_lost_but_still_holding_is_the_pools_own_cost():
    """t_op left the hit region, CLST saw nothing in the window, and G18
    AFTER the co-run still found the device holding family lines (+N).  issue
    §13 §4 measured +31 ns/op from ONE extra pin way with zero evictions, so a
    slower device that still holds its lines is the pool's own CHA cost, never
    `evicted` (ds §5.5 row 4, second half)."""
    o = _over(sf_evict_per_s=2.3e7, chaX_ins_per_s=0.0, dev_snpinv_per_s=0.0,
              t_op_ns=350.0, clst_ok=True)
    p = _summ(sf_evict_per_s=60.0, chaX_ins_per_s=0.0, t_op_ns=120.0)
    verd, pred = cm.over_verdict(o, p)
    assert pred["attributed"] is False and pred["resident"] is False
    assert pred["post_holds"] is True
    assert verd == "OVER_RESIDENCY_LOST_UNATTRIBUTED"


def test_over_device_lost_lines_two_witnesses():
    """MEASURED 2026-08-26 (mixture_20260826_0427): at P = 26 and 32 t_op is
    543/548 ns = t_cold + 26, and G18's 16 post-co-run stores produce +0 while
    pinfit's produce +4 minutes earlier.  On an OVER cell G18's premise (the
    device holds these lines) IS the measurement, so +0 is the second witness
    of `lost`, not a voided monitor (ds §5.5 row 4, first half)."""
    o = _over(sf_evict_per_s=1.1e6, chaX_ins_per_s=0.0, dev_snpinv_per_s=0.0,
              t_op_ns=543.0, clst_ok=False, clst_host_events_run=3241)
    p = _summ(sf_evict_per_s=156.0, chaX_ins_per_s=0.0, t_op_ns=120.0)
    verd, pred = cm.over_verdict(o, p)
    assert pred["post_holds"] is False and pred["resident"] is False
    assert verd.startswith("OVER_DEVICE_LOST_LINES")
    assert "NOT ESTABLISHED" in verd and "3241" in verd


def test_over_g18_is_never_clst_void_but_g18c_still_is():
    """Only the instrument-only guards void an OVER cell: a frozen timer
    across the shutter does, a +0 self-witness does not."""
    p = _summ(sf_evict_per_s=60.0, t_op_ns=120.0)
    o = _over(clst_ok=False, sf_evict_per_s=2.3e7, dev_snpinv_per_s=0.0,
              t_op_ns=121.0)
    assert not cm.over_verdict(o, p)[0].startswith("CLST-VOID")
    o = _over(g18c=False, sf_evict_per_s=2.3e7, dev_snpinv_per_s=0.0)
    assert cm.over_verdict(o, p)[0].startswith("CLST-VOID")
    o = _over(sf_evict_per_s=2.3e7, dev_snpinv_per_s=0.0,
              clst_host_events_run=10873)
    verd, _ = cm.over_verdict(o, p)
    assert verd.startswith("OVER_DEVICE_SURVIVES") and "NOT ESTABLISHED" in verd


def test_campaign_with_over_cells_and_no_victim(tmp_path):
    """The follow-up campaign has pinfit + over26 + over32 and no `victim`; it
    must still be judged (against pinfit), and its table must list the new
    cells."""
    root = str(tmp_path)
    _write_cell(root, "pinfit", _rows(120.0, 60.0, 0.0, 0.0), dict(MAN, pin_ways=21))
    _write_cell(root, "over26", _rows(125.0, 1.9e5, 0.0, 0.0), dict(MAN, pin_ways=26))
    _write_cell(root, "over32", _rows(130.0, 2.3e7, 0.0, 0.0), dict(MAN, pin_ways=32))
    assert cm.main(["check_mixture.py", root]) == 0
    with open(os.path.join(root, "summary_mixture.csv")) as f:
        got = {r["cell"]: r for r in csv.DictReader(f)}
    assert set(got) == {"pinfit", "over26", "over32"}
    assert got["over32"]["pin_ways"] == "32" and got["over32"]["G22"] == "True"


# ---- ds §5.6: the price, from pass 1 -----------------------------------------

def _rows_with_pass1(t_op_ns, sfe, occ0, occ10, ins=1.69e8):
    ops = 1e9 / t_op_ns
    return _rows(t_op_ns, sfe, 0.0, 0.0, sfe0=sfe) + [
        {"cell_seq": 4, "cha_rel": "same", "pmon_pass": 1,
         "press_target_gib_s": 0.0, "chaX_ins_per_s": ins, "chaX_occ_per_ins": occ0},
        {"cell_seq": 5, "cha_rel": "same", "pmon_pass": 1,
         "press_target_gib_s": 10.0, "dev_ops_per_s": ops,
         "chaX_ins_per_s": ins, "chaX_occ_per_ins": occ10},
    ]


def test_price_reads_the_device_victims_tor_time(tmp_path):
    """sf_evict_ack: +304 ns of TOR_OCCUPANCY.IA per device eviction, posted.
    At 1.84 M device refetches/s over 1.69e8 IA inserts/s that is +3.3 ns per
    insert; the reader must turn the rung10 - rung0 occupancy back into ns per
    device victim, and bound f_dev from the device side."""
    # occupancy is in UNCORE CYCLES (2.3 GHz): +304 ns = 700 cyc per victim,
    # 700 * 1.84e6 / 1.69e8 = 7.62 cyc per IA insert
    arm = _write_cell(str(tmp_path), "over26",
                      _rows_with_pass1(543.0, 1.1e6, 181.0, 188.62),
                      dict(MAN, pin_ways=26))
    pr = cm.price(arm)
    assert abs(pr["d_occ_cyc_per_ins"] - 7.62) < 1e-6
    c = 7.62 * (1e9 / 2.3e9) * 1.69e8 / (1e9 / 543.0)
    assert abs(pr["c_dev_ns"] - c) < 1e-6 and 295 < c < 310
    assert abs(pr["f_dev_lb"] - (1e9 / 543.0) / (1e9 / 543.0 + 1.1e6)) < 1e-9
    # a RESIDENT device inserts nothing, so its f_dev_lb is not a number
    arm = _write_cell(str(tmp_path), "pinfit",
                      _rows_with_pass1(120.0, 60.0, 183.6, 183.6),
                      dict(MAN, pin_ways=21))
    pr = cm.price(arm)
    assert pr["f_dev_lb"] is None and pr["d_occ_cyc_per_ins"] == 0.0


def test_price_is_none_without_pass1(tmp_path):
    arm = _write_cell(str(tmp_path), "over26", _rows(543.0, 1.1e6, 0.0, 0.0),
                      dict(MAN, pin_ways=26))
    assert cm.price(arm) is None
