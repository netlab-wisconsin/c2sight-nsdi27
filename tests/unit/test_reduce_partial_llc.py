"""H63 (llc_breakdown_counters ds 2026-09-11 s12): the runner's plan and the
reducer's gates, estimates and comparisons, on a synthetic run.  No hardware."""
import csv
import json
import math
import pathlib
import random
import re
import sys

REPO = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "python/experiments/llc_breakdown_counters"))
import reduce_partial_llc as RP      # noqa: E402
import run_partial_llc as RUN        # noqa: E402

V1 = dict(tests=2, iters=64, pmon_reps=4, cha_pin=15, cha_bucket=16)
FULL = "0x" + "f" * 16
LO63 = "0x7" + "f" * 15
XTRA = ("m2m_rd", "m2m_wr", "imc_cas_rd", "imc_cas_wr", "imc_cas_rd_uf")
HEAD = ("schema_version,rep,pass_idx,pass,pair_id,kind,figure,slot,event,umask,"
        "ext,socket,instance,work,idle,net_signed,ops,idle_arm,work_ns,"
        "idle_ns").split(",")
PASSES = [("llc_req", list(RP.LP.LLC_REQ)),
          ("tor", [("tor_ins_prq", 0x35, 0x01, 0), ("tor_ins_ia_any", 0x35, 0x01, 0)]),
          ("canary", [(f, 0x34, 0x10, 0) for f in RP.LP.CANARY_ENC])]
WRITES = (V1["tests"] * V1["iters"], V1["pmon_reps"] * len(PASSES) * 16, 64)


def rpt_text(figs, mask=None, hint=None, writes=WRITES, trim=10):
    L = ["==== cacheline_state_latency ====",
         "tests=2 iters=64 seed=0 pmon_reps=4 pmon_raw=0 pmon_raw_effective=0 "
         "pmon_idle=matched cha_pin=15 tsc_per_ns=2.0 sweep=scan"]
    if hint:
        L.append("device hints: rd=1 wr=%d; op timing=fpga_cycles; target_hdm=0; "
                 "dev_timing=batched" % RP.HINT_CODE[hint])
        L.append("device write strobe: mask_id=%s wstrb=0x%016x write_bytes=%d "
                 "op_expected=%s timing_mode=fenced" % (
                     mask, RP.PWP.MASKS[mask][0], RP.PWP.MASKS[mask][1],
                     RP.op_expected(hint, mask)))
    L.append("  calibrated home CHA index [PA-hash(hammer)]: C15  (home socket S1; "
             "read on BOTH sockets; calib cols = %d%%-trimmed mean[p%d,p%d] over 4 "
             "reps; per-op = (N-summed)/N)" % (trim, trim, 100 - trim))
    L.append("  cha-bucket: N=16 lines on the home CHA per window")
    L += ["  bucket_pa[%02d] = 0x%012x" % (i, 0x10000 + 64 * i) for i in range(16)]
    for name, (c0, c1) in figs.items():
        L.append("  %-22s %-26s %-28s %-24s %-24s %-11.2f %.2f" % (
            name, "1.0 s0.00[1,1]", "S1C15 1.0 s0.00[1,1]",
            "C15 %.2f s0.00[%.2f,%.2f]" % (c0, c0, c0),
            "C15 %.2f s0.00[%.2f,%.2f]" % (c1, c1, c1), 1.0, 1.0))
    if writes is not None:
        w = writes if hint else (0, 0, 0)
        L.append("device measured writes: timed=%d pmon=%d clst=%d total=%d"
                 % (w[0], w[1], w[2], sum(w)))
    L.append("DONE")
    return "\n".join(L) + "\n"


def write_cell(d, sig, ent, seed=1, meta_over=None):
    d.mkdir(parents=True, exist_ok=True)
    rng = random.Random(seed)
    rows, nets = [], {}
    for rep in range(V1["pmon_reps"]):
        for pi, (pname, evs) in enumerate(PASSES):
            base = dict(schema_version=1, rep=rep, pass_idx=pi, **{"pass": pname},
                        pair_id=rep * len(PASSES) + pi, ops=16,
                        idle_arm="duration_matched", work_ns=5000.0, idle_ns=5010.0)
            for e, (fig, ev, um, x) in enumerate(evs):
                for s in (0, 1):
                    net = round(sig(fig, s) * 16) + rng.choice((-1, 0, 1))
                    idle = 100 + rng.randrange(5)
                    nets.setdefault((fig, s), []).append(net)
                    rows.append(dict(base, kind="cha", figure=fig, slot=e,
                                     event="0x%02x" % ev, umask="0x%02x" % um,
                                     ext="0x%x" % x, socket=s, instance="C15",
                                     work=idle + net, idle=idle, net_signed=net))
            for xn in XTRA:
                for s in (0, 1):
                    net = round(sig(xn, s) * 16) + rng.choice((-2, 0, 2))
                    idle = 1000 + rng.randrange(50)
                    rows.append(dict(base, kind="xtra", figure=xn, slot="", event="",
                                     umask="", ext="", socket=s, instance="sock_sum",
                                     work=idle + net, idle=idle, net_signed=net))
    with open(d / "raw_pmon.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=HEAD)
        w.writeheader()
        w.writerows(rows)
    figs = {fig: tuple(round(RP.trim_mean_clipped(nets[(fig, s)], 10) / 16, 2)
                       for s in (0, 1))
            for fig in dict.fromkeys(f for f, _ in nets)}
    write = ent["kind"] == "write"
    (d / "result.rpt").write_text(rpt_text(
        figs, ent["mask_id"] if write else None, ent["hint"] if write else None))
    total = sum(WRITES) if (write and ent["mask_id"] == "lo63") else 0
    meta = dict(rc=0, dev_ready_after=True,
                probe_before=dict(wstrb={"1": FULL, "0": FULL},
                                  witness={"1": LO63, "0": FULL},
                                  pbeats={"1": 1000, "0": 7}),
                probe_after=dict(wstrb={"1": FULL, "0": FULL},
                                 witness={"1": LO63, "0": FULL},
                                 pbeats={"1": 1000 + total, "0": 7}))
    meta.update(meta_over or {})
    (d / "cell.json").write_text(json.dumps(meta))
    return figs


def signal_for(cid, mask):
    table = {("llc_wr_local", 1): 2.0 if (cid == 6 and mask == "lo63") else 1.0,
             ("llc_wr_manual_local", 1): 1.0,
             ("llc_rfo_any", 0): -0.05,          # a real negative: must survive
             ("tor_ins_prq", 1): 1.0 if cid != 1 else 0.0,
             ("tor_ins_ia_any", 1): 1.0 if cid == 1 else 0.0,
             ("sf_e", 1): 1.0 if cid == 1 else 0.0,
             ("imc_cas_wr", 1): 1.0}
    return lambda fig, s: table.get((fig, s), 0.0)


def make_run(tmp, stage="full"):
    h63 = tmp / "run" / "H63"
    plan = []
    reps = (1, 2, 3) if stage == "full" else (1,)
    for rep in reps:
        for cid, mask in ((6, "lo63"), (6, "full64"), (20, "lo63"), (20, "full64"),
                          (1, "full64")):
            c = RUN.CELL[cid]
            base = RUN.V1.corner_of(c)
            plan.append(dict(seq=len(plan) + 1, rep=rep, cid=cid,
                             kind="canary" if cid == 1 else "write", mask_id=mask,
                             hint=c[9] or "", path=c[3], base_corner=base,
                             dir="raw/%s/%s/r%d" % (mask, base, rep)))
    for e in plan:
        write_cell(h63 / e["dir"], signal_for(e["cid"], e["mask_id"]), e,
                   seed=7 if e["kind"] == "canary" else e["seq"])
    man = dict(stage=stage, run_id="fx", v1_args=V1,
               cells={str(c): list(RUN.CELL[c]) for c in (1, 6, 20)}, plan=plan,
               gl0="pass", byte_gate_ok=True, banks_full64_after=True,
               status="complete")
    (h63 / "manifest.json").write_text(json.dumps(man))
    # the reference run for G-L2: the canary as the fixture writes it
    old = tmp / "old" / "raw" / "S1.S1_M.S1_R" / "r1"
    old.mkdir(parents=True)
    first = next(e for e in plan if e["kind"] == "canary")
    (old / "result.rpt").write_text((h63 / first["dir"] / "result.rpt").read_text())
    return tmp / "run", h63, plan, tmp / "old"


def load_one(h63, e):
    d = h63 / e["dir"]
    return (json.loads((d / "cell.json").read_text()), RP.parse_h63_rpt(d / "result.rpt"),
            RP.dump_stats(RP.load_dump(d / "raw_pmon.csv")))


# ---- the plan -------------------------------------------------------------------
def test_schema_is_parent_plus_s12_columns():
    assert RP.SCHEMA == RP.RL.SCHEMA + [
        "schema_version", "base_corner", "mask_id", "wstrb_hex", "write_bytes",
        "op_expected", "estimate_method"]


def test_hint_codes_match_the_header():
    h = (REPO / "include/device/traffic_generator.h").read_text()
    for hint, macro in (("nc", "TGEN_HINT_WR_NC"), ("nc_push", "TGEN_HINT_WR_NC_PUSH")):
        m = re.search(r"#define\s+%s\s+(0x[0-9a-fA-F]+)u?\b" % macro, h)
        assert m and int(m.group(1), 16) == RP.HINT_CODE[hint]


def test_plan_counts_masks_and_argv():
    RUN.check_tables()
    v1a = RUN.parent_args("0000:bd:00.1", 1800)
    h63 = pathlib.Path("/x/H63")
    for stage, n, nw in (("pilot", 6, 4), ("full", 72, 48)):
        ents = RUN.plan(stage)
        assert len(ents) == n and sum(e["kind"] == "write" for e in ents) == nw
        assert len({e["dir"] for e in ents}) == n            # no two calls share a dir
        for e in ents:
            cmd = RUN.command(e, v1a, h63)
            s = " ".join(cmd)
            for need in ("--pmon-idle matched", "--cha-pin 15", "--cha-bucket 16",
                         "--pmon-reps 30", "--pmon-cha-calib", "--pmon-dump",
                         "--out-dir /x/H63/" + e["dir"]):
                assert need in s, (need, s)
            if RUN.CELL[e["cid"]][6] == "M":
                assert "--m-construct dram" in s
            if e["kind"] == "write":
                assert "--wstrb %s --timing-mode fenced" % e["mask_id"] in s
                assert "--dev-wr-hint %s" % e["hint"] in s
                assert e["dir"].startswith("raw/%s/" % e["mask_id"])
            else:
                assert "--wstrb" not in s and e["mask_id"] == "full64"
        for rep in range(1, RUN.REPS[stage] + 1):
            got = sorted((e["cid"], e["mask_id"]) for e in ents if e["rep"] == rep)
            want = sorted([(c, m) for c in RUN.WRITE_CELLS[stage] for m in RUN.MASK_ORDER]
                          + [(c, "full64") for c in RUN.CANARY_CELLS[stage]])
            assert got == want


def test_mask_order_alternates_and_the_seed_fixes_the_order():
    ents = RUN.plan("full")
    for cid in RUN.WRITE_CELLS["full"]:
        first = [next(e["mask_id"] for e in ents if e["cid"] == cid and e["rep"] == r)
                 for r in (1, 2, 3)]
        assert first[0] != first[1] and first[1] != first[2]
        # the two masks of a pair run back to back
        seqs = [e["seq"] for e in ents if e["cid"] == cid and e["rep"] == 1]
        assert seqs[1] == seqs[0] + 1
    assert RUN.plan("full") == ents
    assert [e["cid"] for e in RUN.plan("full", seed=1)] != [e["cid"] for e in ents]


def test_stderr_sink_only_redirects_stderr():
    cmd = ["sudo", "bin/cacheline_state_latency", "--out-dir", "/x"]
    assert RUN.sink_wrap(cmd, "pipe") == cmd
    w = RUN.sink_wrap(cmd, "null")
    assert w[:4] == ["sh", "-c", 'exec "$@" 2>/dev/null', "sh"] and w[4:] == cmd


def test_byte_gate_covers_paths_hints_masks_with_holders():
    cells = RUN.byte_cells()
    assert len(cells) == 16
    assert {(c["path"], c["hint"], c["mask_id"]) for c in cells} == {
        (p, h, m) for p in (1, 2, 3, 4) for h in ("nc", "nc_push") for m in ("lo63", "full64")}
    for c in cells:
        s = " ".join(RP.PWP.smoke_command(c, "0000:bd:00.1", ""))
        assert "--wstrb %s" % c["mask_id"] in s and "--port p1" in s
        assert ("--holder-cpu" in s) == (c["path"] in (1, 3))
        assert "--node %d" % (0 if c["path"] == 4 else 1) in s


# ---- the per-call gates ---------------------------------------------------------
def test_gates_pass_on_a_clean_run_and_catch_each_fault(tmp_path):
    _, h63, plan, _ = make_run(tmp_path)
    lo = next(e for e in plan if e["mask_id"] == "lo63")
    full = next(e for e in plan if e["mask_id"] == "full64" and e["kind"] == "write")
    can = next(e for e in plan if e["kind"] == "canary")
    for e in (lo, full, can):
        meta, rpt, ds = load_one(h63, e)
        assert RP.cell_gates(e, meta, rpt, ds, V1) == [], e

    meta, rpt, ds = load_one(h63, lo)
    bad = json.loads(json.dumps(meta))
    bad["probe_after"]["pbeats"]["1"] -= 1                  # one partial beat short
    assert "G63_PBEATS" in RP.cell_gates(lo, bad, rpt, ds, V1)
    bad = json.loads(json.dumps(meta))
    bad["probe_after"]["pbeats"]["0"] += 1                  # port 0 moved
    assert "G63_PBEATS" in RP.cell_gates(lo, bad, rpt, ds, V1)
    bad = json.loads(json.dumps(meta))
    bad["probe_after"]["witness"]["1"] = "0x00000000000000ff"
    assert RP.cell_gates(lo, bad, rpt, ds, V1) == ["G63_WITNESS"]
    bad = json.loads(json.dumps(meta))
    bad["probe_before"]["wstrb"]["0"] = LO63               # a leaked mask
    assert RP.cell_gates(lo, bad, rpt, ds, V1) == ["G63_BANKS"]

    meta, rpt, ds = load_one(h63, full)
    bad = json.loads(json.dumps(meta))
    bad["probe_after"]["pbeats"]["1"] += 5                  # a full64 row went partial
    assert RP.cell_gates(full, bad, rpt, ds, V1) == ["G63_PBEATS"]
    # the rpt says a different mask than the plan
    assert "G63_RPT" in RP.cell_gates(dict(full, mask_id="lo63"), meta, rpt, ds, V1)
    r2 = dict(rpt, writes=dict(rpt["writes"], pmon=rpt["writes"]["pmon"] - 16))
    assert "G63_WRITES" in RP.cell_gates(full, meta, r2, ds, V1)
    assert "G63_RC" in RP.cell_gates(full, dict(meta, rc=1), rpt, ds, V1)

    empty = RP.dump_stats([])
    g = RP.cell_gates(full, meta, rpt, empty, V1)
    assert {"G63_RAW", "G63_SLOTS", "G63_CALIB"} <= set(g)


def test_calib_check_catches_a_dump_from_other_windows(tmp_path):
    _, h63, plan, _ = make_run(tmp_path)
    e = plan[0]
    meta, rpt, ds = load_one(h63, e)
    figs = dict(rpt["figs"])
    v = figs["llc_wr_local"]
    figs["llc_wr_local"] = dict(v, s1=(v["s1"][0] + 0.05, v["s1"][1], v["s1"][2]))
    assert RP.cell_gates(e, meta, dict(rpt, figs=figs), ds, V1) == ["G63_CALIB"]


# ---- estimates -----------------------------------------------------------------------
def test_signed_estimate_keeps_a_negative_the_clipped_calib_hides():
    v = [(r, 0, 100 - 2, 100, -2, 16, 1.0, 1.0) for r in range(30)]
    E = RP.est(v)
    assert E["mean"] < 0 and math.isclose(E["mean"], -2 / 16)
    assert RP.trim_mean_clipped([x[4] for x in v], 10) == 0


def test_count_call_never_rounds_a_straddling_interval():
    assert RP.count_call(0.6, 1.4) == "1"
    assert RP.count_call(-0.2, 0.3) == "0"
    assert RP.count_call(1.6, 2.2) == "2"
    assert RP.count_call(0.4, 1.2) == "unresolved"
    assert RP.count_call(math.nan, 1.0) == "unresolved"


# ---- the whole reduction ---------------------------------------------------------------
def test_reduce_end_to_end(tmp_path):
    run, h63, plan, old = make_run(tmp_path)
    s = RP.reduce(run, old_dir=old)
    assert s["check"]["pass"], s["check"]
    rows = list(csv.DictReader(open(h63 / "result_h63.csv")))
    assert rows and set(RP.SCHEMA) == set(rows[0])
    neg = [r for r in rows if r["figure"] == "llc_rfo_any" and r["sock"] == "S0"]
    assert neg and all(float(r["net_per_op"]) < 0 for r in neg)
    assert all(r["quotable"] == "1" for r in rows)
    lo = [r for r in rows if r["mask_id"] == "lo63"]
    assert {r["op_expected"] for r in lo} == {"WOWrInv"}
    assert {r["wstrb_hex"] for r in lo} == {"0x7fffffffffffffff"}
    assert {r["write_bytes"] for r in lo} == {"63"}
    can = [r for r in rows if r["base_corner"] == "S1.S1_M.S1_R"]
    assert {r["gate_canary"] for r in can} == {"pass"} and {r["wstrb_hex"] for r in can} == {"NA"}

    summ = list(csv.DictReader(open(h63 / "summary_h63.csv")))
    allr = [r for r in summ if r["rep"] == "all" and r["figure"] == "llc_wr_local"
            and r["sock"] == "S1" and r["base_corner"] == "S1.S1_M.CXL_W-nc"]
    assert {r["mask_id"]: r["count_call"] for r in allr} == {"lo63": "2", "full64": "1"}

    comp = list(csv.DictReader(open(h63 / "compare_h63.csv")))
    d = [r for r in comp if r["comparison"] == "lo63_minus_full64" and r["rep"] == "all"
         and r["figure"] == "llc_wr_local" and r["sock"] == "S1"
         and r["a"] == "S1.S1_M.CXL_W-nc@lo63"]
    assert len(d) == 1 and abs(float(d[0]["diff"]) - 1.0) < 0.1
    assert d[0]["same_sign_all"] == "pos"
    p12 = [r for r in comp if r["comparison"] == "path1_minus_path2" and r["rep"] == "all"
           and r["figure"] == "llc_wr_local" and r["sock"] == "S1"]
    assert {r["mask_id"] for r in p12} == {"lo63", "full64"}
    assert "llc_wr_local" in (h63 / "report_h63.txt").read_text()
    assert json.loads((h63 / "check.json").read_text())["pass"] is True


def test_a_failed_call_fails_the_check_and_is_not_quotable(tmp_path):
    run, h63, plan, old = make_run(tmp_path)
    e = plan[0]
    meta = json.loads((h63 / e["dir"] / "cell.json").read_text())
    meta["rc"] = 1
    (h63 / e["dir"] / "cell.json").write_text(json.dumps(meta))
    s = RP.reduce(run, old_dir=old)
    assert not s["check"]["pass"] and e["dir"] in s["check"]["invalid"]
    rows = list(csv.DictReader(open(h63 / "result_h63.csv")))
    mine = [r for r in rows if r["base_corner"] == e["base_corner"]
            and r["mask_id"] == e["mask_id"] and r["rep"] == str(e["rep"])]
    assert mine and {r["quotable"] for r in mine} == {"0"}


def test_a_pilot_is_never_a_rep(tmp_path):
    run, h63, plan, old = make_run(tmp_path, stage="pilot")
    s = RP.reduce(run, old_dir=old)
    rows = list(csv.DictReader(open(h63 / "result_h63.csv")))
    assert {r["rep"] for r in rows} == {"pilot"} and {r["quotable"] for r in rows} == {"0"}
    assert not any(r["rep"] == "all" for r in s["summary"])
    assert s["check"]["pass"]            # the pilot's own verdict still exists


def test_gate_h_default_still_judges_all_eight(tmp_path):
    run, h63, plan, old = make_run(tmp_path)
    _, _, loaded = RP.load(h63)
    void, table, bad = RP.canary_gate(loaded, RP.RL.old_canary(old))
    assert not void and not bad
    rows = [dict({k: "" for k in RP.RL.SCHEMA}, corner="S1.S1_M.S1_R", figure=f,
                 rep="1", sock=s, net_per_op=0.0) for f in RP.LP.CANARY_ENC
            for s in ("S0", "S1")]
    void_all, _ = RP.RL.gate_h(rows, RP.RL.old_canary(old))
    assert void_all                     # seven host corners missing -> void, as before
