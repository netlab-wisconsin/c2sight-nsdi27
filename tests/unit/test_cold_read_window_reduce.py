"""tests/unit/test_cold_read_window_reduce.py -- the cold_read_window reducer.

Pins the ds §5.3 / §7 arithmetic of
python/experiments/cold_read_window/reduce_cold_read_window.py with no
hardware: the NET formula (blank, never 0, without a valid IDLE; negative kept),
the G5 and G6 tolerances, and an end-to-end reduce of a synthetic run whose
per-op answer is known in advance.
"""
import csv
import importlib.util
import json
import pathlib

REPO = pathlib.Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location(
    "crw_reduce",
    REPO / "python/experiments/cold_read_window/reduce_cold_read_window.py")
red = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(red)


def test_net_count():
    assert red.net_count(100, 10, 2.0, 1.0) == 80.0
    assert red.net_count(5, 10, 1.0, 1.0) == -5.0          # negative is kept
    assert red.net_count(100, 10, 1.0, 0.0) is None        # no IDLE window
    assert red.net_count(None, 10, 1.0, 1.0) is None
    assert red.net_count(100, None, 1.0, 1.0) is None


def test_g6_tolerance():
    ok, s, used = red.g6_check({"flush": 1.0, "flush_tail": 0.1,
                                "read": 0.5, "read_tail": 0.05}, 1.65)
    assert ok is True and abs(s - 1.65) < 1e-12
    assert used == ["flush", "flush_tail", "read", "read_tail"]
    assert red.g6_check({"flush": 1.0, "read": 0.5}, 2.0)[0] is False
    assert red.g6_check({}, 1.0)[0] is None
    assert red.g6_check({"read": 1.0}, None)[0] is None
    assert red.g6_check({"read": 0.015}, 0.0)[0] is True    # 0.015 <= 0.02
    assert red.g6_check({"read": 1.04}, 1.0)[0] is True     # 0.04 <= 5 %
    assert red.g6_check({"read": 1.06}, 1.0)[0] is False


def test_g5_tolerance():
    ref = {"cas_wr": 1.0, "dir_up": 1.0, "bw": 50.0}
    assert red.g5_check(ref, {"cas_wr": 1.04, "dir_up": 0.97, "bw": 52.0})[0]
    assert not red.g5_check(ref, {"cas_wr": 1.2, "dir_up": 1.0, "bw": 50.0})[0]
    assert not red.g5_check({"cas_wr": 0.0, "dir_up": 0.0, "bw": 50.0},
                            {"cas_wr": 0.015, "dir_up": 0.0, "bw": 53.0})[0]
    assert not red.g5_check({"cas_wr": None, "dir_up": 1, "bw": 1},
                            {"cas_wr": 1, "dir_up": 1, "bw": 1})[0]


# ---- a synthetic run --------------------------------------------------------
EVENTS = [("imc", "CAS_COUNT.RD"), ("imc", "CAS_COUNT.WR"),
          ("m2m", "DIRECTORY_LOOKUP.ANY"), ("m2m", "DIRECTORY_UPDATE.ANY"),
          ("m2m", "IMC_READS.ALL"), ("m2m", "IMC_WRITES.ALL")]
# per-read-op NET answer per phase; the four phases add up to the cycle
PEROP = {
    "flush":      [0.70, 1.50, 0.70, 1.00, 0.70, 1.50],
    "flush_tail": [0.00, 0.05, 0.00, 0.00, 0.00, 0.05],
    "read":       [1.00, 0.00, 1.00, 0.00, 1.00, 0.00],
    "read_tail":  [0.00, 0.00, 0.00, 0.00, 0.00, 0.00],
}
PEROP["cycle"] = [sum(PEROP[p][i] for p in ("flush", "flush_tail", "read", "read_tail"))
                  for i in range(6)]
ROUNDS, WS = 100, 512 << 20
READ_OPS = ROUNDS * WS // 64
IDLE_PER_S = 1000.0          # ambient count per second per box


def synth_summary(phase, mode="pmon", bw=50.0):
    win_s = 0.5
    counters = []
    if mode == "pmon":
        for pmu, ev in EVENTS:
            nbox = 2 if pmu == "imc" else 1
            want = PEROP[phase][EVENTS.index((pmu, ev))] * READ_OPS
            for b in range(nbox):
                idle_raw = int(IDLE_PER_S * win_s)
                work_raw = int(round(want / nbox)) + idle_raw
                acc = lambda raw: {"raw": raw, "enabled_ns": int(win_s * 1e9),
                                   "running_ns": int(win_s * 1e9), "windows": ROUNDS,
                                   "bad_windows": 0, "min_frac": 1.0}
                counters.append({"pmu": pmu, "socket": 0, "box_slot": b, "box_id": b,
                                 "box_cpu": 0, "event": ev, "code": "0x05",
                                 "umask": "0x00cf", "config": "0x0", "available": 1,
                                 "work": acc(work_raw), "idle": acc(idle_raw)})
    read_s = 64 * READ_OPS / bw / 1e9
    return {"schema": 1, "mode": mode, "phase": phase if mode == "pmon" else "none",
            "stream_rc": 0, "requester_socket": 1, "home_socket": 0, "target_node": 0,
            "threads": 2, "cpus": [32, 33], "cpu_pkg": [1, 1], "cpu_core": [0, 1],
            "cond_cpu_want": 34, "cond_cpu": 34, "cond_pkg": 1, "ws_bytes": WS,
            "page_bytes": 2 << 20, "hugetlb": 1, "buf_node": 0, "chunks": 1,
            "max_chunk_bytes": WS, "settle_us": 200, "drain_us": 200,
            "warmup_ms": 3000, "duration_ms": 3000, "rounds": ROUNDS,
            "idle_rounds": ROUNDS if mode == "pmon" else 0, "warmup_rounds": 50,
            "warmup_s": 3.0, "blocks_per_round": WS // 4096, "short_rounds": 0,
            "bytes_done": READ_OPS * 64, "read_ops": READ_OPS, "flush_ops": READ_OPS,
            "read_s": read_s, "flush_s": 1.0, "flush_tail_s": 0.02,
            "read_tail_s": 0.02, "edge_s": 0.03, "cycle_s": 3.0, "untimed_s": 1.1,
            "wall_s": 9.0, "idle_flush_s": 1.0, "idle_flush_tail_s": 0.02,
            "idle_read_s": read_s, "idle_read_tail_s": 0.02, "idle_edge_s": 0.03,
            "idle_wall_s": 3.0, "busy_mean_s": read_s, "busy_min_s": read_s,
            "busy_max_s": read_s, "read_bw_GBs": bw,
            "windows_work": ROUNDS if mode == "pmon" else 0,
            "windows_idle": ROUNDS if mode == "pmon" else 0, "ioctl_short": 0,
            "g1_ok": 1 if mode == "pmon" else None, "counters": counters}


def test_reduce_end_to_end(tmp_path):
    run = tmp_path / "20260911_000000"
    (run / "raw").mkdir(parents=True)
    recs = []
    cell = red.cell_id("A", 0, 2, 200, 200)
    for ph in ("flush", "flush_tail", "read", "read_tail", "cycle", "none"):
        rel = "raw/A/%s/rep1/%s.a0" % (cell, ph)
        (run / rel).mkdir(parents=True)
        mode = "timing_only" if ph == "none" else "pmon"
        with open(run / rel / "summary.json", "w") as f:
            json.dump(synth_summary(ph, mode), f)
        recs.append({"stage": "A", "cell_id": cell, "home": 0, "threads": 2,
                     "settle": 200, "drain": 200, "rep": 1, "phase": ph,
                     "ws_bytes": WS, "mode": mode, "attempt": 0, "dir": rel,
                     "rc": 0, "prefetch_ok": True, "uncore_ok": True})
    bcell = red.cell_id("B", 0, 16, 0, 200)
    recs.append({"stage": "B", "cell_id": bcell, "home": 0, "threads": 16,
                 "settle": 0, "drain": 200, "rep": 1, "phase": "flush_tail",
                 "ws_bytes": WS, "mode": "not_sampled", "attempt": 0, "dir": None,
                 "rc": None})
    with open(run / "raw" / "replays.jsonl", "w") as f:
        for r in recs:
            f.write(json.dumps(r) + "\n")

    gates, report = red.reduce_run(run)

    rows = list(csv.DictReader(open(run / "result.csv")))
    assert list(rows[0].keys()) == red.RESULT_COLS
    by = {(r["cell_id"], r["mode"], r["phase"]): r for r in rows}
    ns = by[(bcell, "work", "flush_tail")]
    assert ns["valid"] == "not_sampled" and ns["gate_mask"] == ""
    assert by[(cell, "idle", "read")]["read_ops"] == "0"
    assert by[(cell, "timing_only", "none")]["valid"] == "1"
    for ph in ("flush", "flush_tail", "read", "read_tail", "cycle"):
        w = by[(cell, "work", ph)]
        assert w["valid"] == "1", (ph, w["gate_mask"], gates["replays"])
        assert w["gate_mask"] == "0"

    crows = list(csv.DictReader(open(run / "counters.csv")))
    assert list(crows[0].keys()) == red.COUNTER_COLS
    assert len(crows) == 5 * (2 * 2 + 4)       # 5 phases x (2 iMC boxes x 2 + 4 M2M)
    rd = [c for c in crows if c["phase"] == "read" and c["event"] == "CAS_COUNT.RD"]
    assert len(rd) == 2
    assert abs(sum(float(c["per_read_op"]) for c in rd) - 1.0) < 1e-6

    sums = list(csv.DictReader(open(run / "phase_sums.csv")))
    wr_flush = [s for s in sums if s["phase"] == "flush" and s["event"] == "CAS_COUNT.WR"]
    assert abs(float(wr_flush[0]["per_read_op"]) - 1.5) < 1e-6

    g6 = [g for g in gates["G6"] if g["cell_id"] == cell][0]
    assert g6["ok"] is True and g6["complete"] is True
    assert "GATES" in report and cell in report


def test_g6_not_computable_without_flush(tmp_path):
    """A cell with read and cycle but no flush (the smoke stage) cannot be
    checked: G6 is None and sets no gate bit, instead of a false failure."""
    run = tmp_path / "20260911_000001"
    (run / "raw").mkdir(parents=True)
    cell = red.cell_id("smoke", 1, 2, 200, 200)
    recs = []
    for ph in ("read", "cycle", "none"):
        rel = "raw/smoke/%s/rep1/%s.a0" % (cell, ph)
        (run / rel).mkdir(parents=True)
        mode = "timing_only" if ph == "none" else "pmon"
        with open(run / rel / "summary.json", "w") as f:
            json.dump(synth_summary(ph, mode), f)
        recs.append({"stage": "smoke", "cell_id": cell, "home": 1, "threads": 2,
                     "settle": 200, "drain": 200, "rep": 1, "phase": ph,
                     "ws_bytes": WS, "mode": mode, "attempt": 0, "dir": rel,
                     "rc": 0, "prefetch_ok": True, "uncore_ok": True})
    with open(run / "raw" / "replays.jsonl", "w") as f:
        for r in recs:
            f.write(json.dumps(r) + "\n")
    gates, _ = red.reduce_run(run)
    g6 = [g for g in gates["G6"] if g["cell_id"] == cell][0]
    assert g6["ok"] is None
    for r in gates["replays"]:
        assert "G6" not in r["why"], r


def synth_paired(base_wr, alt_wr, bw_base, bw_alt, mode="pmon"):
    """A B2 replay: one process, even rounds = base arm, odd = alt arm. Each
    arm gets half the rounds; CAS_COUNT.WR / DIRECTORY_UPDATE.ANY per read op
    are @base_wr / @alt_wr, everything else as in synth_summary('read')."""
    s = synth_summary("read", mode)
    half = ROUNDS // 2
    ops = half * WS // 64
    s["paired"] = 1
    s["switch"] = "freeze"
    s["switch_check"] = {"ok": 1}
    s["arms"] = {
        "base": {"settle_us": 200, "drain_us": 200, "rounds": half, "idle_rounds": half,
                 "read_ops": ops, "flush_ops": ops, "read_s": 1.0, "read_bw_GBs": bw_base,
                 "windows_work": half if mode == "pmon" else 0,
                 "windows_idle": half if mode == "pmon" else 0},
        "alt": {"settle_us": 2000, "drain_us": 200, "rounds": half, "idle_rounds": half,
                "read_ops": ops, "flush_ops": ops, "read_s": 1.0, "read_bw_GBs": bw_alt,
                "windows_work": half if mode == "pmon" else 0,
                "windows_idle": half if mode == "pmon" else 0},
    }
    for c in s["counters"]:
        want = {"CAS_COUNT.WR": None, "DIRECTORY_UPDATE.ANY": None}
        nbox = 2 if c["pmu"] == "imc" else 1
        idle_raw = int(IDLE_PER_S * 0.25)
        for arm, key_w, key_i, wr in (("base", "work", "idle", base_wr),
                                      ("alt", "work_alt", "idle_alt", alt_wr)):
            per = wr if c["event"] in want else \
                PEROP["read"][EVENTS.index((c["pmu"], c["event"]))]
            raw = int(round(per * ops / nbox)) + idle_raw
            acc = lambda r_: {"raw": r_, "window_ns": int(0.25e9), "enabled_ns": int(0.5e9),
                              "running_ns": int(0.5e9), "windows": half,
                              "bad_windows": 0, "min_frac": 1.0}
            c[key_w] = acc(raw)
            c[key_i] = acc(idle_raw)
    return s


def test_paired_g5_within_process(tmp_path):
    """The revised G5 (ds §5.3): per process the alt - base difference first,
    then the median over repeats. Three processes at very different LEVELS
    (0.83 / 0.92 / 0.88) but the same small within-process step pass; the
    same levels with a real 0.06 step fail."""
    def run(steps, name):
        run = tmp_path / name
        (run / "raw").mkdir(parents=True)
        recs = []
        for axis in ("settle", "drain"):
            for home in (0, 1):
                cell = red.cell_id("B2", home, 16, 200, 200, axis, 2000)
                for rep, (lvl, step) in enumerate(steps, 1):
                    for ph, mode in (("read", "pmon"), ("none", "timing_only")):
                        rel = "raw/B2/%s/rep%d/%s.a0" % (cell, rep, ph)
                        (run / rel).mkdir(parents=True)
                        with open(run / rel / "summary.json", "w") as f:
                            json.dump(synth_paired(lvl, lvl + step, 63.0, 63.1, mode), f)
                        recs.append({"stage": "B2", "cell_id": cell, "home": home,
                                     "threads": 16, "settle": 200, "drain": 200,
                                     "axis": axis, "alt": 2000, "rep": rep, "phase": ph,
                                     "ws_bytes": WS, "mode": mode, "attempt": 0,
                                     "dir": rel, "rc": 0, "prefetch_ok": True,
                                     "uncore_ok": True})
        with open(run / "raw" / "replays.jsonl", "w") as f:
            for r in recs:
                f.write(json.dumps(r) + "\n")
        return red.reduce_run(run)[0]

    g = run([(0.83, 0.003), (0.92, -0.002), (0.88, 0.001)], "20260911_p1")
    assert g["B2_paired_stable"] is True and g["B_boundary_stable"] is True
    rows = list(csv.DictReader(open(tmp_path / "20260911_p1" / "result.csv")))
    cells = {r["cell_id"] for r in rows}
    assert any(c.endswith(".as2000.base") for c in cells)
    assert any(c.endswith(".as2000.alt") for c in cells)
    alt_rows = [r for r in rows if r["cell_id"].endswith(".as2000.alt") and r["mode"] == "work"]
    assert alt_rows and all(r["flush_settle_us"] == "2000" for r in alt_rows)

    g = run([(0.83, 0.06), (0.92, 0.06), (0.88, 0.06)], "20260911_p2")
    assert g["B2_paired_stable"] is False and g["B_boundary_stable"] is False


def test_freeze_window_scaling_and_gate():
    """Under the freeze switch perf's enabled_ns spans whole rounds; the IDLE
    scaling must use the counted window_ns, and G1 needs the gate check."""
    s = synth_summary("read")
    for c in s["counters"]:
        for k in ("work", "idle"):
            c[k]["window_ns"] = c[k]["enabled_ns"] // 4
    s["switch"] = "freeze"
    s["switch_check"] = {"ok": 1}
    e = red.event_sums(s)[("imc", "CAS_COUNT.RD")]
    assert abs(e["net"] / READ_OPS - 1.0) < 1e-6          # same ratio, same NET
    assert abs(e["work_s"] - 0.125) < 1e-9                 # the window, not the round
    assert red.g1_ok(s)
    s["switch_check"] = {"ok": 0}
    assert not red.g1_ok(s)
    del s["switch_check"]
    assert not red.g1_ok(s)

    # WORK and IDLE windows of different length: 0.2 s vs 0.4 s halves the
    # IDLE share. Scaling by enabled_ns (0.5 s both) would give READ_OPS.
    s2 = synth_summary("read")
    for c in s2["counters"]:
        c["work"]["window_ns"] = int(0.2e9)
        c["idle"]["window_ns"] = int(0.4e9)
    e2 = red.event_sums(s2)[("imc", "CAS_COUNT.RD")]
    idle_total = 2 * int(IDLE_PER_S * 0.5)                 # two iMC boxes
    assert abs(e2["net"] - (READ_OPS + idle_total * 0.5)) < 2
