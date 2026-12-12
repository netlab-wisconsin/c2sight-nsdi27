#!/usr/bin/env python3
"""run_partial_llc -- H63 (ds 2026-09-11-llc-breakdown-counters s12): the LLC
request counters on 63 B partial device writes beside their 64 B controls.

    NC   = nc      + lo63   -> WOWrInv      NCF  = nc      + full64 -> WOWrInvF
    NCP  = nc_push + lo63   -> WrInv        NCPF = nc_push + full64 -> ItoMWr

Plan: doc/specs/2026-09-11-llc-breakdown-counters-plan.zh.md s7.
Results: doc/opened_issues/llc_breakdown_counters/README.md.

    python3 run_partial_llc.py --stage pilot --dry-run
    python3 run_partial_llc.py --stage full --dry-run
    sudo python3 run_partial_llc.py --stage pilot --run-id <id>_pilot [--wait]
    sudo python3 run_partial_llc.py --stage full --run-id <id> --pilot <id>_pilot [--wait]
    python3 reduce_partial_llc.py log/llc_breakdown_counters/<id>

THE CELLS ARE THE PARENT'S.  Every call is breakdown_tor_residency/run_v1.py's
binary_cmd() for one of its CELLS, with the H settings of the formal run (C15,
a 16-line bucket, 30 PMON pairs, --pmon-idle matched, --m-construct dram, the
parent's cores), plus --pmon-dump (the signed per-pair export, s12.3) and, on
a device write, --wstrb and --timing-mode fenced.  Nothing about the hardware
counters is programmed here.

    pilot  Path 1 (cells 6, 7) x {lo63, full64} + host canaries 1, 2; 1 rep = 6
    full   Path 1-4 (6,7 20,21 13,14 27,28) x {lo63, full64} + the canaries
           1,2,8,9,15,16,22,23; 3 reps = 72

ORDER (s12.2).  Per rep the units -- one (path, hint) 63/64 pair, or one host
canary -- are shuffled with Random(seed*1000 + rep); inside a pair the mask
order alternates across reps (and across pairs).  All in the manifest.

THE MASK IS CHECKED ON THE WIRE, AFTER EVERY CALL.  bin/tgen_pw_probe is read
before and after each call, and reduce_partial_llc.cell_gates() runs at once:
port-1 PBEATS must move by exactly the binary's own count of measured writes
for lo63 and by 0 otherwise, port 0 must not move, the lo63 witness must equal
the mask, and both banks must read full64 around the call.  A call that fires
any gate STOPS the stage; its raw output stays.  A rerun is a new run_id --
nothing here overwrites a result.

THE BYTE GATE RUNS FIRST (s12.3).  bin/pw_bytes_test on Path 1-4 x {lo63,
full64} x {nc, nc_push}, port 1, the holder core on the two M paths: the
unselected byte of a lo63 write must keep the holder's value.  The commands
and verdicts are partial_write_paths' (plan.smoke_command, reduce_smoke).

A FULL STAGE NEEDS A PASSED PILOT (plan s7 P63-5): --pilot names it, and its
H63/check.json must say pass.  The pilot is its own run_id, never a rep.

RIG.  The box-wide flock and the refusal checks are run_v1's (rig_check,
take_rig_lock); --wait queues on them, and after a busy spell waits for 60 s
of quiet.  Governors and uncore are pinned and restored with the parent's
helpers; the 2 MiB pages pw_bytes_test maps are raised only if short and put
back as found.  The run directory is handed back to the sudo user at the end.
stdlib only.
"""
import argparse
import csv
import datetime
import fcntl
import hashlib
import importlib.util
import json
import os
import pathlib
import random
import signal
import socket
import subprocess
import sys
import time
import traceback

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
LOGROOT = REPO / "log" / "llc_breakdown_counters"


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


V1 = _load(REPO / "python/experiments/breakdown_tor_residency/run_v1.py", "run_v1_h63")
LP = _load(HERE / "llc_passes.py", "llc_passes_h63run")
RP = _load(HERE / "reduce_partial_llc.py", "reduce_partial_llc_run")
PWP = RP.PWP

STAGES = ("pilot", "full")
WRITE_CELLS = {"pilot": (6, 7), "full": (6, 7, 20, 21, 13, 14, 27, 28)}
CANARY_CELLS = {"pilot": (1, 2), "full": (1, 2, 8, 9, 15, 16, 22, 23)}
REPS = {"pilot": 1, "full": 3}
MASK_ORDER = ("lo63", "full64")
ORDER_SEED = 20260911
# the parent's Path -> the partial-write campaign's topology, for the byte gate
BYTE_TOPO = {1: "ls_ls_m", 2: "ls_none_i", 3: "ls_rs_m", 4: "rs_none_i"}
BINARIES = ("cacheline_state_latency", "tgen_pw_probe", "pw_bytes_test")
HP_NEED = 2                    # free 2 MiB pages per DRAM node; pw_bytes_test maps one
QUIET_S = 60                   # after a busy spell, the rig must stay free this long
SPEC = "doc/specs/2026-09-11-llc-breakdown-counters-ds.zh.md"
PLAN_DOC = "doc/specs/2026-09-11-llc-breakdown-counters-plan.zh.md"
CELL = {c[0]: c for c in V1.CELLS}


class StopStage(Exception):
    pass


def check_tables():
    """The ids must be what s12.2 says: a device nc/nc_push write for every
    write id, a host S1 R/W for every canary, and the canaries must be the
    DA1 host corners.  A renumbered parent table fails here, not on the rig."""
    for cid in WRITE_CELLS["full"]:
        c = CELL[cid]
        if not (c[7] == "CXL" and c[8] == "W" and c[9] in PWP.HINTS):
            raise SystemExit("cell %d is not a device nc/nc_push write: %s" % (cid, c))
    for cid in CANARY_CELLS["full"]:
        c = CELL[cid]
        if not (c[7] == "S1" and c[9] is None):
            raise SystemExit("cell %d is not a host S1 canary: %s" % (cid, c))
    if sorted(V1.corner_of(CELL[c]) for c in CANARY_CELLS["full"]) != sorted(LP.HOST_CORNERS):
        raise SystemExit("the canaries are not the DA1 host corners")
    if {CELL[c][3] for c in WRITE_CELLS["full"]} != {1, 2, 3, 4}:
        raise SystemExit("the write cells do not cover Path 1-4")
    for stage in STAGES:
        if not set(WRITE_CELLS[stage]) <= set(WRITE_CELLS["full"]) \
                or not set(CANARY_CELLS[stage]) <= set(CANARY_CELLS["full"]):
            raise SystemExit("stage %s names a cell outside the full matrix" % stage)


def plan(stage, seed=ORDER_SEED):
    """-> every call of the stage, in run order.  Pure."""
    wr, can = WRITE_CELLS[stage], CANARY_CELLS[stage]
    units = [("write", cid) for cid in wr] + [("canary", cid) for cid in can]
    out = []
    for rep in range(1, REPS[stage] + 1):
        order = list(units)
        random.Random(seed * 1000 + rep).shuffle(order)
        for kind, cid in order:
            c = CELL[cid]
            if kind == "canary":
                masks = ("full64",)          # s12.4: a host canary's key
            else:
                k = wr.index(cid)
                masks = MASK_ORDER if (rep - 1 + k) % 2 == 0 else MASK_ORDER[::-1]
            base = V1.corner_of(c)
            for m in masks:
                out.append(dict(seq=len(out) + 1, rep=rep, cid=cid, kind=kind,
                                mask_id=m, hint=c[9] or "", path=c[3],
                                base_corner=base,
                                dir="raw/%s/%s/r%d" % (m, base, rep)))
    return out


def parent_args(bdf, timeout):
    """The parent runner's own defaults, resolved exactly as the formal H block
    resolved them (run_llc.py passed --pmon-idle matched)."""
    return V1.parse_args(["--pmon-idle", "matched", "--bdf", bdf,
                          "--timeout", str(timeout)])


def command(e, v1a, h63):
    cmd = V1.binary_cmd(v1a, CELL[e["cid"]], h63 / e["dir"])
    if e["kind"] == "write":
        cmd += ["--wstrb", e["mask_id"], "--timing-mode", "fenced"]
    return cmd + ["--pmon-dump"]


def byte_cells():
    out = []
    for path, topo in sorted(BYTE_TOPO.items()):
        for hint in PWP.HINTS:
            for m in MASK_ORDER:
                out.append(dict(path=path, topology_id=topo, hint=hint,
                                mask_id=m, p0_mask_id=m, port_mode="p1",
                                target_kind="dram",
                                name="p%d_%s_%s" % (path, hint, m)))
    return out


def gl0(smoke):
    """G-L0: the llc_req slots are alive in the smoke with these encodings."""
    verdict = pathlib.Path(smoke) / "verdict.csv"
    if not verdict.exists():
        return ["no smoke verdict at %s" % verdict]
    with open(verdict, newline="") as f:
        return LP.validate(list(csv.DictReader(f)))


def _json(p):
    try:
        return json.loads(pathlib.Path(p).read_text())
    except (OSError, ValueError):
        return None


def pilot_refusal(pilot_id, sink="pipe"):
    if not pilot_id:
        return "a full stage needs --pilot <run_id> (plan s7 P63-5)"
    d = LOGROOT / pilot_id / "H63"
    man, chk = _json(d / "manifest.json"), _json(d / "check.json")
    if not man or man.get("stage") != "pilot":
        return "%s is not a pilot run" % d
    if not chk or chk.get("pass") is not True:
        return "pilot %s did not pass: %s" % (pilot_id, chk)
    if man.get("stderr_sink", "pipe") != sink:
        return "pilot %s ran with --stderr-sink %s, this stage asks for %s" % (
            pilot_id, man.get("stderr_sink", "pipe"), sink)
    return None


# ---- hardware -----------------------------------------------------------------
def utcnow():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")


def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def sh(cmd, timeout=60):
    return subprocess.run(cmd, text=True, capture_output=True, timeout=timeout)


def hw():
    """The partial-write campaign's hardware helpers -- tgen_pw_probe parsing,
    the byte verdict, device readiness, hugepage access, the BMC tail.
    Imported only for a hardware run: that module imports `plan` by its bare
    name."""
    sys.path.insert(0, str(REPO / "python/experiments/partial_write_paths"))
    import run_partial_write_paths as pw
    return pw


def rig_busy():
    """None when the rig looks free, else why not.  The two checks run_v1
    refuses on, read without holding anything."""
    fd = os.open(str(REPO / V1.RIG_LOCK), os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(fd, fcntl.LOCK_UN)
    except OSError:
        return "flock %s held" % V1.RIG_LOCK
    finally:
        os.close(fd)
    for p in V1.PROBES:
        if subprocess.run(["pgrep", "-x", p], capture_output=True).returncode == 0:
            return "%s running" % p
    return None


def acquire(wait, v1a, run_id):
    """run_v1.rig_check + the box-wide flock; queued when @wait."""
    t0, last, quiet_from, busy_seen = time.time(), 0.0, None, False
    while True:
        why = rig_busy()
        if why is None:
            quiet_from = quiet_from or time.time()
            if not busy_seen or time.time() - quiet_from >= QUIET_S:
                try:
                    rig = V1.rig_check(v1a)
                    fd, hist = V1.take_rig_lock("llc_h63/" + run_id)
                    return rig, fd, hist
                except SystemExit:
                    why = "run_v1 refused (message above)"
        if why is not None:
            busy_seen, quiet_from = True, None
            if not wait:
                raise SystemExit("rig busy (%s); pass --wait to queue" % why)
            if time.time() - last > 600:
                print("[wait] %s; waited %d min" % (why, (time.time() - t0) / 60), flush=True)
                last = time.time()
        time.sleep(10 if why is None else 60)


def sink_wrap(cmd, sink):
    """@sink "pipe": the parent's way -- the binary's stderr joins stdout in the
    runner's pipe.  "null": its stderr goes to /dev/null.  The tgen library's
    DEBUG() lines (plat_log.h, DEBUG_EFFORT 1 unless NDEBUG) are ~22 unbuffered
    stderr writes per device op, all inside the counted WORK window; through a
    pipe each one also wakes the reading Python process.  stdout (CASE / PMON /
    CLST) is streamed either way."""
    return cmd if sink == "pipe" else ["sh", "-c", 'exec "$@" 2>/dev/null', "sh"] + cmd


def run_cell(e, v1a, h63, bdf, timeout, pw, sink="pipe"):
    out = h63 / e["dir"]
    out.mkdir(parents=True, exist_ok=True)
    cmd = command(e, v1a, h63)
    before = pw.probe(bdf)
    t0 = time.time()
    rc, kept = V1._swp.stream_subprocess(sink_wrap(cmd, sink), str(out / "run.log"),
                                         timeout, False)
    elapsed = time.time() - t0
    after = pw.probe(bdf)
    ready = pw.D.dev_ready(bdf)
    (out / "markers.txt").write_text("\n".join(
        l for l in kept.splitlines() if l.startswith(V1._swp.MARKER_PREFIXES)) + "\n")
    meta = dict(entry=e, argv=cmd, rc=rc, elapsed_s=round(elapsed, 1),
                dev_ready_after=ready,
                probe_before={k: v for k, v in before.items() if k != "text"},
                probe_after={k: v for k, v in after.items() if k != "text"},
                probe_after_text=after.get("text", ""))
    rpt = RP.parse_h63_rpt(out / "result.rpt")
    ds = RP.dump_stats(RP.load_dump(out / "raw_pmon.csv"))
    meta["gates"] = RP.cell_gates(e, meta, rpt, ds, vars(v1a))
    (out / "cell.json").write_text(json.dumps(meta, indent=1, default=str) + "\n")
    return meta


def byte_gate(bdf, pw, h63, man):
    d = h63 / "bytes"
    d.mkdir(exist_ok=True)
    rows, ok = [], True
    for c in byte_cells():
        cmd = pw.P.smoke_command(c, bdf, str(REPO) + "/")
        p = subprocess.run(cmd, text=True, capture_output=True, timeout=120)
        log = d / (c["name"] + ".log")
        log.write_text(p.stdout + p.stderr)
        r = pw.R.reduce_smoke(c, p.stdout, p.returncode, pw.D.dev_ready(bdf), log)
        good = str(r["valid"]) == "1"
        ok = ok and good
        rows.append(dict(name=c["name"], path=c["path"], topology_id=c["topology_id"],
                         hint=c["hint"], mask_id=c["mask_id"], rc=p.returncode,
                         valid=int(good), gate_mask=r["gate_mask"],
                         bytes_checked=r["bytes_checked"],
                         byte_mismatches=r["byte_mismatches"],
                         pw_pbeats_p1=r["pw_pbeats_p1"],
                         pw_witness_p1=r["pw_witness_p1"], argv=" ".join(cmd)))
        print("[bytes] %-22s %s" % (c["name"], "PASS" if good else "FAIL " + r["gate_mask"]),
              flush=True)
        if not good:
            break
    with open(d / "bytes.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    pr = pw.probe(bdf)
    man["byte_gate_banks_after"] = pr["wstrb"]
    man["byte_gate"] = [dict(name=r["name"], valid=r["valid"], gate_mask=r["gate_mask"])
                        for r in rows]
    return ok and len(rows) == len(byte_cells()) and all(
        pr["wstrb"].get(p) == pw.FULL for p in (1, 0))


def hand_back(path):
    """The run belongs to the operator who ran sudo, so the reduction and the
    result docs can be written without root."""
    if os.environ.get("SUDO_UID"):
        owner = "%s:%s" % (os.environ["SUDO_UID"],
                           os.environ.get("SUDO_GID", os.environ["SUDO_UID"]))
        subprocess.run(["chown", "-R", owner, str(path)], check=False)


def rdmsr_620(cpus):
    return {str(n): sh(["rdmsr", "-p", str(n), "0x620"]).stdout.strip() for n in sorted(cpus)}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--stage", choices=STAGES, required=True)
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--pilot", default=None,
                    help="the pilot run_id a full stage builds on (its H63/check.json must pass)")
    ap.add_argument("--seed", type=int, default=ORDER_SEED)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--wait", action="store_true", help="queue on the rig instead of refusing")
    ap.add_argument("--smoke", default=str(REPO / LP.SMOKE_RUN))
    ap.add_argument("--stderr-sink", choices=("pipe", "null"), default="pipe",
                    help="where the binary's stderr (the tgen DEBUG lines) goes; see sink_wrap()")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)
    check_tables()
    v1a = parent_args(a.bdf, a.timeout)
    ents = plan(a.stage, a.seed)
    run_id = a.run_id or (datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d_%H%M")
                          + "_h63" + ("_pilot" if a.stage == "pilot" else ""))
    run_dir = LOGROOT / run_id
    h63 = run_dir / "H63"
    probs = gl0(a.smoke)

    if a.dry_run:
        print(json.dumps(dict(
            stage=a.stage, run_dir=str(h63), calls=len(ents),
            write_calls=sum(e["kind"] == "write" for e in ents),
            canary_calls=sum(e["kind"] == "canary" for e in ents),
            reps=REPS[a.stage], seed=a.seed, gl0=probs or "pass",
            stderr_sink=a.stderr_sink,
            byte_gate_calls=len(byte_cells()),
            order={"r%d" % r: ["%s@%s" % (e["base_corner"], e["mask_id"])
                               for e in ents if e["rep"] == r]
                   for r in range(1, REPS[a.stage] + 1)}), indent=1))
        for c in byte_cells():
            print("BYTE " + " ".join(PWP.smoke_command(c, a.bdf, "")))
        for e in ents:
            print("CALL %d r%d %s %s@%s" % (e["seq"], e["rep"], e["kind"],
                                            e["base_corner"], e["mask_id"]))
            print("  " + " ".join(command(e, v1a, h63)))
        return 1 if probs else 0

    if os.geteuid() != 0:
        raise SystemExit("needs root: sudo python3 %s" % " ".join(sys.argv))
    if probs:
        raise SystemExit("G-L0 REFUSED:\n  " + "\n  ".join(probs))
    if a.stage == "full":
        why = pilot_refusal(a.pilot, a.stderr_sink)
        if why:
            raise SystemExit("REFUSED: " + why)
    if (h63 / "manifest.json").exists():
        raise SystemExit("REFUSED: %s exists -- a rerun is a new run_id" % h63)
    missing = [b for b in BINARIES if not (REPO / "bin" / b).exists()]
    if missing:
        raise SystemExit("missing binaries %s: build them first" % missing)
    os.chdir(REPO)
    pw = hw()
    rig, lock_fd, lock_hist = acquire(a.wait, v1a, run_id)
    h63.mkdir(parents=True, exist_ok=True)
    (h63 / "raw").mkdir(exist_ok=True)
    verdict = pathlib.Path(a.smoke) / "verdict.csv"
    diff = sh(["git", "diff", "--", "src", "include", "python", "tests"]).stdout
    (h63 / "git.diff").write_text(diff)
    (h63 / "git.status").write_text(sh(["git", "status", "--short"]).stdout)
    man = dict(
        schema=RP.SCHEMA_VERSION, stage=a.stage, run_id=run_id, argv=sys.argv,
        start_utc=utcnow(), hostname=socket.gethostname(),
        git_sha=sh(["git", "rev-parse", "HEAD"]).stdout.strip(),
        git_dirty=bool(diff.strip()), spec=SPEC, spec_sha256=sha256(REPO / SPEC),
        plan_doc=PLAN_DOC, plan_doc_sha256=sha256(REPO / PLAN_DOC),
        binary_sha256={b: sha256(REPO / "bin" / b) for b in BINARIES},
        script_sha256={p.name: sha256(p) for p in sorted(HERE.glob("*.py"))},
        smoke_run=str(a.smoke), smoke_verdict_sha256=sha256(verdict), gl0="pass",
        llc_passes=[dict(enum=e, name=p, slots=[list(s) for s in sl])
                    for e, p, sl in LP.H_PASSES],
        pilot=a.pilot, seed=a.seed, stderr_sink=a.stderr_sink, v1_args=vars(v1a),
        cells={str(cid): list(CELL[cid]) for cid in sorted({e["cid"] for e in ents})},
        plan=ents, rig=rig, rig_lock=V1.RIG_LOCK,
        rig_lock_history_tail=lock_hist.splitlines()[-3:],
        rtl_tag_checkout=pw.rtl_repo_tag(), status="preflight", rc={}, gates={})

    def save():
        (h63 / "manifest.json").write_text(json.dumps(man, indent=1, default=str) + "\n")
    save()
    stop = {"why": None}

    def on_term(signum, frame):
        raise KeyboardInterrupt("signal %d" % signum)

    def on_usr1(signum, frame):
        stop["why"] = "SIGUSR1"
    signal.signal(signal.SIGTERM, on_term)
    signal.signal(signal.SIGINT, on_term)
    signal.signal(signal.SIGUSR1, on_usr1)
    timing = (v1a.cpu_s0, v1a.cpu_s1, v1a.op_cpu_s0, v1a.op_cpu_s1)
    prev_gov = prev_unc = None
    hp_saved = {}
    pre = man["preflight"] = {}
    status = "stopped"
    try:
        pre["bmc_before"] = pw.bmc_tail()
        pre["msr_1a4_before_run"] = sorted(set(sh(["rdmsr", "-a", "0x1a4"]).stdout.split()))
        pre["dev_ready"] = pw.D.dev_ready(a.bdf)
        if not pre["dev_ready"]:
            raise RuntimeError("device not READY before the stage")
        pr = pw.probe(a.bdf)
        pre["pw_probe"] = pr["text"]
        man["rtl_timestamp_loaded"], man["pw_id"] = pr["timestamp"], pr["pw_id"]
        if not (pr["rc"] == 0 and pr["ok"] and all(
                str(pr["pw_id"].get(p, "")).lower() == pw.PW_ID_EXPECT for p in (1, 0))):
            raise RuntimeError("partial-write capability missing on a port")
        if any(pr["wstrb"].get(p) != pw.FULL for p in (1, 0)):
            raise RuntimeError("a strobe bank is not full64 before the stage "
                               "(leaked mask): %s" % pr["wstrb"])
        for node in (0, 1):
            nr, free = pw.hp_read(node), pw.hp_read(node, "free_hugepages")
            hp_saved[node] = nr
            if free < HP_NEED:
                pw.hp_write(node, nr + HP_NEED - free)
            pre.setdefault("hugepages", {})[str(node)] = dict(
                before=nr, free_before=free, nr=pw.hp_read(node),
                free=pw.hp_read(node, "free_hugepages"))
            if pw.hp_read(node, "free_hugepages") < HP_NEED:
                raise RuntimeError("node %d: no free 2 MiB page for pw_bytes_test" % node)
        save()
        man["byte_gate_ok"] = byte_gate(a.bdf, pw, h63, man)
        save()
        if not man["byte_gate_ok"]:
            status = "stopped_on_byte_gate"
            raise StopStage()
        prev_gov = V1._swp.pin_governors(timing)
        prev_unc = V1._swp.pin_uncore((v1a.cpu_s0, v1a.cpu_s1))
        man["uncore_0x620"] = {"as_found": {str(k): hex(v) for k, v in prev_unc.items()}}
        V1._swp.warm_cpus(timing)
        man["uncore_0x620"]["pinned"] = rdmsr_620(prev_unc)
        man["status"] = "running"
        save()
        for e in ents:
            print("[%d/%d r%d] %s@%s ..." % (e["seq"], len(ents), e["rep"],
                                            e["base_corner"], e["mask_id"]), flush=True)
            meta = run_cell(e, v1a, h63, a.bdf, a.timeout, pw, a.stderr_sink)
            man["rc"][e["dir"]] = meta["rc"]
            man["gates"][e["dir"]] = meta["gates"]
            save()
            print("    rc=%s %ss %s" % (meta["rc"], meta["elapsed_s"],
                                        "+".join(meta["gates"]) or "PASS"), flush=True)
            if meta["gates"]:
                status = "stopped_on_failure"
                man["error"] = "%s: %s" % (e["dir"], "+".join(meta["gates"]))
                raise StopStage()
            if (h63 / "STOP").exists():
                stop["why"] = str(h63 / "STOP")
            if stop["why"]:
                status = "stopped_after_cell"
                man["stopped"] = dict(reason=stop["why"], after_seq=e["seq"])
                raise StopStage()
        status = "complete"
    except StopStage:
        pass
    except (Exception, KeyboardInterrupt) as exc:          # noqa: BLE001
        status = "stopped"
        man["error"] = repr(exc)
        man["traceback"] = traceback.format_exc()
        print("STOPPED: %r" % exc, flush=True)
    finally:
        rest = man["restore"] = {}
        if prev_unc is not None:
            V1._swp.restore_uncore(prev_unc)
            man["uncore_0x620"]["restored"] = rdmsr_620(prev_unc)
        if prev_gov is not None:
            V1._swp.restore_governors(prev_gov)
        rest["hugepages"] = {}
        for node, n in hp_saved.items():
            try:
                pw.hp_write(node, n)
                rest["hugepages"][str(node)] = dict(expected=n, current=pw.hp_read(node),
                                                    ok=pw.hp_read(node) == n)
            except Exception as exc:                  # noqa: BLE001
                rest["hugepages"][str(node)] = dict(error=repr(exc))
        pr = pw.probe(a.bdf)
        rest["pw_banks_after"] = pr["wstrb"]
        man["banks_full64_after"] = all(pr["wstrb"].get(p) == pw.FULL for p in (1, 0))
        if not man["banks_full64_after"]:
            print("WARNING: a strobe bank is NOT full64 after the stage: %s -- the next "
                  "full-line write on it would silently be partial" % pr["wstrb"], flush=True)
        rest["dev_ready_after"] = pw.D.dev_ready(a.bdf)
        rest["msr_1a4_after_run"] = sorted(set(sh(["rdmsr", "-a", "0x1a4"]).stdout.split()))
        rest["bmc_after"] = pw.bmc_tail()
        rest["bmc_unchanged"] = rest["bmc_after"] == pre.get("bmc_before")
        man["status"] = status
        man["end_utc"] = utcnow()
        save()
        os.close(lock_fd)                  # releases the box-wide flock
        hand_back(run_dir)
    try:
        red = RP.reduce(run_dir)
        man["reduce"] = red["check"]
    except Exception as exc:                          # noqa: BLE001
        red = None
        man["reduce"] = dict(error=repr(exc), traceback=traceback.format_exc())
    save()
    hand_back(run_dir)
    print("DONE %s status=%s check=%s" % (h63, status, json.dumps(man["reduce"])), flush=True)
    return 0 if (status == "complete" and red and red["check"]["pass"]) else 3


if __name__ == "__main__":
    sys.exit(main())
