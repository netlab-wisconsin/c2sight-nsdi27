#!/usr/bin/env python3
"""Run ONE phase of the partial-write remeasurement into a campaign root.

Methodology: doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md.
Execution sheet: doc/specs/2026-09-11-partial-write-remeasure-plan.zh.md.
Results: doc/opened_issues/partial_write_paths/README.md.

    # every command line, no hardware
    python3 run_partial_write_paths.py --phase smoke --dry-run
    # one phase; the root and its run_index.json are created on first use
    sudo python3 run_partial_write_paths.py \\
        --campaign log/partial_write_paths/<stamp>_remeasure --phase smoke
    #   ... then --phase pilot, timer, lat, bw, ladder, holder, hb_stream
    # re-reduce one phase directory from its result.csv (no hardware)
    python3 run_partial_write_paths.py --reduce <campaign>/<phase>

A phase directory holds manifest.json, result.csv, summary.csv, raw/ and
report.txt. The campaign root holds run_index.json: every phase attempt's
actual path, hashes, status and spec version, so nothing downstream finds
"the latest" by mtime. A phase that already has a directory gets a NEW one
(`<phase>_r2`, ...); a stopped phase is kept exactly as it stopped.

NEEDS A BITSTREAM WITH TGEN_PW_ID ON BOTH PORTS. Every phase refuses to start
unless `bin/tgen_pw_probe` reports the capability on both banks and both
banks read full64: on an image without the strobe the mask write vanishes and
every cell completes as a FULL-LINE write under a partial-write name, and a
leaked mask would do the opposite to a full64 control.

ORDER IS ENFORCED, NOT SUGGESTED (ds §4): every phase after `smoke` needs a
complete smoke attempt in run_index.json, and every formal phase needs a
complete pilot, whose measured stream rates freeze the stream `loops`.

A FAILED CELL STOPS THE PHASE. Its raw output stays where it is and the phase
is marked stopped_on_failure; nothing is reset and retried behind the
operator's back (ds §5 "状态与恢复"). `touch <phase dir>/STOP` or SIGUSR1 stops
after the current cell.

MACHINE STATE IS BRACKETED, NEVER CONSTANT-RESTORED. PCI COMMAND, the 2 MiB
hugepage reservation of each node, MSR 0x1a4 on every cpu and 0x620 per
package are read as found, changed for the phase, written back with the value
that was read, and read again to prove it.
"""
import argparse
import csv
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import socket
import statistics
import subprocess
import sys
import time
from datetime import datetime, timezone

try:
    from . import plan as P
    from . import reduce_partial_write as R
except ImportError:
    import plan as P
    import reduce_partial_write as R

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "python/lib"))
sys.path.insert(0, str(REPO / "python/experiments/device_bw_ceiling"))
from prefetch_msr import PrefetchBracket                   # noqa: E402
import run_device_bw_ceiling as D                           # noqa: E402

SPEC = "doc/specs/2026-09-13-write-corner-se-fill-plan.zh.md"
PLAN_DOC = "doc/specs/2026-09-11-partial-write-remeasure-plan.zh.md"
PHASES = (("smoke", "pilot", "timer") + P.FORMAL_PHASES
          + ("ladder_low", "confirm", "pmon", "smoke_se", "lat_se"))
TIMEOUT_S = {"smoke": 120, "lat": 1800, "timer": 300, "bw": 900}
PW_ID_EXPECT = "0x0000000001015057"
FULL = "0xffffffffffffffff"
HP_PATH = "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/%s"
# 2 MiB pages kept reserved per node while a phase runs: one 1 GiB stream
# window (512) plus slack on each DRAM node; the 128 MiB HB stream (64) plus
# slack on HDM. The as-found reservation is written back at the end.
HP_NEED = {"dram0": 520, "dram1": 520, "hdm": 72}
UNCORE_PIN = "0x1717"            # the device_op_saturation setting (2.3 GHz)
BINARIES = ("pw_bytes_test", "bw_run", "cacheline_state_latency",
            "tgen_pw_probe")
RTL_PKG = ("fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/"
           "common/traffic_monitor/traffic_monitor_pkg.sv")


class CellFailed(RuntimeError):
    pass


def now():
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def dump(path, value):
    Path(path).write_text(json.dumps(value, indent=2, ensure_ascii=False,
                                     default=str) + "\n")


def sh(cmd, check=True, timeout=60):
    return subprocess.run(cmd, text=True, capture_output=True, check=check,
                          timeout=timeout)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def expand(cpus):
    out = set()
    for part in cpus.split(","):
        if "-" in part:
            lo, hi = part.split("-")
            out |= set(range(int(lo), int(hi) + 1))
        elif part.strip():
            out.add(int(part))
    return out


# ------------------------------------------------------------ machine facts
def discover_hdm():
    """The HDM node, the way hdm_discover() finds it. A record, not an input:
    no actor is told this number -- each proves its own PA."""
    for tn in sorted(Path("/sys/bus/cxl/devices").glob("region*/target_node")):
        try:
            n = int(tn.read_text().strip())
        except (OSError, ValueError):
            continue
        if n >= 0:
            return n, "cxl_sysfs"
    for nd in sorted(Path("/sys/devices/system/node").glob("node[0-9]*")):
        if (nd / "cpulist").read_text().strip():
            continue
        m = re.search(r"MemTotal:\s+(\d+)", (nd / "meminfo").read_text())
        if m and int(m.group(1)) > 0:
            return int(nd.name[4:]), "cpuless_node"
    return None, "none"


def cpu_proof():
    """Package and SMT siblings of every core a cell names (ds §3: the control
    core must be neither a holder nor a holder's sibling, on THIS boot)."""
    cpus = sorted(set(P.LAT_CPU.values()) | set(P.SE_COSHARER.values()) | {P.CTRL_CPU}
                  | {c for p in P.PROFILE.values() for c in p["cpus"]})
    facts = {}
    for cpu in cpus:
        t = Path("/sys/devices/system/cpu/cpu%d/topology" % cpu)
        facts[cpu] = dict(
            package=int((t / "physical_package_id").read_text()),
            siblings=sorted(expand((t / "thread_siblings_list").read_text())))
    pk = {cpu: f["package"] for cpu, f in facts.items()}
    held = set()
    for cpu in cpus:
        if cpu != P.CTRL_CPU:
            held |= set(facts[cpu]["siblings"])
    cosh_ok = all(pk[P.SE_COSHARER[s]] == pk[P.LAT_CPU[s]]
                  and P.SE_COSHARER[s] not in facts[P.LAT_CPU[s]]["siblings"]
                  for s in P.SE_COSHARER)
    ok = (P.CTRL_CPU not in held
          and pk[P.CTRL_CPU] == pk[P.LAT_CPU["LS"]]
          and all(pk[c] == pk[P.LAT_CPU["LS"]] for c in range(32, 48))
          and all(pk[c] == pk[P.LAT_CPU["RS"]] for c in range(0, 16))
          and pk[P.LAT_CPU["LS"]] != pk[P.LAT_CPU["RS"]]
          and cosh_ok)
    return ok, facts


def probe(bdf):
    p = subprocess.run([str(REPO / "bin/tgen_pw_probe"), "--bdf", bdf],
                       text=True, capture_output=True, timeout=30)
    d = R.parse_probe(p.stdout + p.stderr)
    d["rc"] = p.returncode
    d["text"] = p.stdout + p.stderr
    return d


def hp_node_list(hdm_node):
    return [("dram0", 0), ("dram1", 1)] + (
        [("hdm", hdm_node)] if hdm_node is not None else [])


def hp_read(node, what="nr_hugepages"):
    return int(Path(HP_PATH % (node, what)).read_text())


def hp_write(node, n):
    Path(HP_PATH % (node, "nr_hugepages")).write_text("%d\n" % n)


def rtl_repo_tag():
    m = re.search(r"TIMESTAMP\s*=\s*64'h([0-9A-Fa-f_]+)",
                  (REPO / RTL_PKG).read_text())
    return "0x" + m.group(1).replace("_", "").lower().rjust(16, "0") if m else "NA"


def bmc_tail():
    try:
        return sh(["ipmitool", "sel", "list"], timeout=30).stdout.strip().splitlines()
    except Exception as exc:                          # noqa: BLE001
        return ["ERROR " + repr(exc)]


# ---------------------------------------------------------------- the index
def load_index(root):
    p = root / "run_index.json"
    return json.loads(p.read_text()) if p.exists() else None


def new_index(root, root_rel):
    reuse = {}
    for prof, topo in P.LAT_SOURCE.items():
        reuse[prof] = dict(latency_topology=topo, shared_with=sorted(
            q for q, t in P.LAT_SOURCE.items() if t == topo and q != prof))
    return dict(schema=1, campaign=root_rel, log_root_rel=root_rel,
                log_root_abs=str(root.resolve()), created_utc=now(),
                spec=SPEC, spec_sha256=sha256(REPO / SPEC), plan=PLAN_DOC,
                plan_sha256=sha256(REPO / PLAN_DOC),
                latency_reuse=reuse, phases={}, notes=[])


def selected(index, phase):
    """The newest COMPLETE attempt of a phase, or None."""
    done = [a for a in (index or {}).get("phases", {}).get(phase, [])
            if a.get("status") == "complete"]
    return done[-1] if done else None


def record_attempt(root, attempt):
    index = load_index(root)
    lst = index["phases"].setdefault(attempt["phase"], [])
    lst[:] = [a for a in lst if a["path"] != attempt["path"]] + [attempt]
    dump(root / "run_index.json", index)


def attempt_dir(root, phase):
    for k in range(1, 100):
        d = root / (phase if k == 1 else "%s_r%d" % (phase, k))
        if not d.exists():
            return d
    raise SystemExit("too many attempts of " + phase)


# ---------------------------------------------------------------- the cells
def build_cells(phase, reps, hdm_node, rates, confirm=None):
    if phase == "smoke":
        raw = P.cells("smoke", 1)
    elif phase == "smoke_se":
        raw = P.se_smoke_cells()
    elif phase == "pilot":
        raw = P.pilot_cells()
    elif phase == "timer":
        raw = P.timer_cells()
    elif phase == "confirm":
        raw = confirm_cells(confirm)
    elif phase == "ladder_low":
        raw = P.ladder_low_cells(reps)
    elif phase == "pmon":
        raw = P.pmon_cells()
    else:
        raw = P.cells(phase, reps)
    return [P.complete_cell(c, hdm_node="NA" if hdm_node is None else hdm_node,
                            rates=rates) for c in raw]


def confirm_cells(spec_path):
    """ds §5: a paced point whose group median beat unpaced by > 5 % is rerun
    with its unpaced anchor, three independent reps, in its own phase."""
    groups = json.loads(Path(spec_path).read_text())
    out = []
    for rep in range(1, 4):
        for gspec in groups:
            for rung in (0, int(gspec["rung_mops"])):
                c = P._bw("confirm", gspec["profile_id"], gspec["hint"],
                          gspec["mask_id"], int(gspec.get("ports", 2)),
                          rung=rung, placement=gspec.get("placement"),
                          window=gspec.get("window_bytes"))
                out.append(dict(c, rep=rep))
    return out


# ------------------------------------------------------------ one cell
def killpg(proc, sig):
    try:
        os.killpg(proc.pid, sig)
    except ProcessLookupError:
        pass


def run_cell(c, out, ctx):
    bdf = ctx["bdf"]
    base = str(out / "raw" / c["case_id"])
    log_path = Path(base + ".log")
    target = None
    before = after = None
    perf_path = None
    if c["kind"] == "lat":
        target = Path(base)
        target.mkdir(parents=True, exist_ok=True)
    elif c["kind"] in ("bw", "timer"):
        target = Path(base + ".csv")
    cmd = P.command(c, target, bdf, str(REPO))
    if (c["kind"] == "bw" and c["placement"] == "stream"
            and not c.get("rate_probe")):
        perf_path = Path(base + ".perf")
        cmd = D.perf_prefix(str(perf_path)) + cmd
    if c["kind"] == "lat":
        before = probe(bdf)
    start = time.monotonic()
    with log_path.open("w") as log:
        proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT,
                                start_new_session=True, cwd=str(REPO))
        try:
            rc = proc.wait(timeout=TIMEOUT_S.get(c["kind"], 900))
        except BaseException:
            killpg(proc, signal.SIGTERM)
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                killpg(proc, signal.SIGKILL)
                proc.wait()
            raise
    elapsed = time.monotonic() - start
    ready = D.dev_ready(bdf)
    if c["kind"] == "lat":
        after = probe(bdf)
    stdout = log_path.read_text(errors="replace")
    dump(base + ".json", dict(cell=c, argv=cmd, rc=rc, ready=ready,
                              elapsed_s=elapsed,
                              probe_before=before, probe_after=after))
    src = os.path.relpath(base, str(ctx["root"]))
    if c["kind"] == "smoke":
        r = R.reduce_smoke(c, stdout, rc, ready, log_path)
    elif c["kind"] == "lat":
        r = R.reduce_lat(c, target, rc, ready, stdout, before, after, target)
    else:
        rows = []
        if target.exists():
            with target.open() as f:
                rows = list(csv.DictReader(f))
        row = rows[0] if len(rows) == 1 else {}
        if c["kind"] == "timer":
            r = R.reduce_timer(c, row, rc, ready, target)
        else:
            perf_text = (perf_path.read_text(errors="replace")
                         if perf_path and perf_path.exists() else
                         ("" if perf_path else None))
            r = R.reduce_bw(c, row, rc, ready, perf_text, target)
    r["source_run"] = ctx["out_rel"]
    r["source_raw"] = src
    r["rtl_timestamp"] = ctx["rtl_timestamp"]
    r["pw_id_p1"] = ctx["pw_id"].get(1, "NA")
    r["pw_id_p0"] = ctx["pw_id"].get(0, "NA")
    r["correctness_run"] = ctx["correctness_run"]
    r["saturation_status"] = "NA"
    r["operating_point"] = "NA"
    return r, elapsed


def write_pmon_csv(out, root):
    """pmon.csv: one row per `pmon` cell, every PMON figure's mean over the
    windows and, for the both-socket figures, that mean per replayed write."""
    with (out / "result.csv").open() as f:
        rows = list(csv.DictReader(f))
    recs = []
    for r in rows:
        log = Path(root) / (r["source_raw"] + ".log")
        meta, vals = R.parse_pmon(log.read_text(errors="replace")
                                  if log.exists() else "")
        meta = meta or {}
        rec = dict(case_id=r["case_id"], topology_id=r["topology_id"],
                   hint=r["hint"], mask_id=r["mask_id"], valid=r["valid"],
                   pmon_reps=meta.get("pmon_reps", "NA"),
                   replay_samples=meta.get("replay_samples", "NA"))
        try:
            n = float(rec["replay_samples"])
        except (TypeError, ValueError):
            n = 0.0
        for k in sorted(vals):
            rec[k] = vals[k][0]
            if not k.endswith(("_s0", "_s1")):
                rec[k + "_per_op"] = vals[k][0] / n if n else "NA"
        recs.append(rec)
    keys = []
    for rec in recs:
        keys.extend(k for k in rec if k not in keys)
    with (out / "pmon.csv").open("w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys or ["empty"])
        w.writeheader()
        w.writerows(recs)


def write_summary(out):
    with (out / "result.csv").open() as f:
        rows = list(csv.DictReader(f))
    groups = R.summarize(rows)
    with (out / "summary.csv").open("w") as f:
        w = csv.DictWriter(f, fieldnames=R.SUMMARY_FIELDS)
        w.writeheader()
        w.writerows(groups)
    return dict(cells=len(rows), valid=sum(r["valid"] == "1" for r in rows),
                groups=len(groups),
                groups_complete=sum(g["status"] == "complete" for g in groups))


# ------------------------------------------------------------ the pilot
def pilot_outputs(out, root):
    """rates.json (unpaced stream rate per group) and estimate.json (ds §4:
    estimated_wall_s = sum(cell_class_count x pilot_wall_s))."""
    with (out / "result.csv").open() as f:
        rows = {r["case_id"]: r for r in csv.DictReader(f)}
    with (out / "cell_walls.csv").open() as f:
        walls = list(csv.DictReader(f))
    rates, klass, overhead = {}, {}, []
    for w in walls:
        c = json.loads(Path(root / w["raw_json"]).read_text())["cell"]
        r = rows[w["case_id"]]
        if c.get("rate_probe"):
            if r["valid"] == "1":
                rates[P.stream_rate_key(c)] = float(r["achieved_mops"])
                overhead.append(float(w["elapsed_s"]) - float(r["active_s"]))
        else:
            klass.setdefault(w["class"], []).append(float(w["elapsed_s"]))
    klass = {k: statistics.median(v) for k, v in klass.items()}
    ov = statistics.median(overhead) if overhead else 3.0
    est = {}
    for phase in P.FORMAL_PHASES:
        total, missing = 0.0, set()
        for c in (P.complete_cell(x, rates=rates) for x in P.cells(phase)):
            cl = P.cell_class(c)
            if c["placement"] == "stream":
                rate = rates.get(P.stream_rate_key(dict(c, rung_mops=0)))
                if c["rung_mops"]:
                    rate = min(rate or 1e9, float(c["rung_mops"]))
                total += ov + (P.expected_ops(c) / (rate * 1e6) if rate else 5)
            else:
                base = cl.replace("_paced", "")
                v = klass.get(cl, klass.get(base))
                if v is None:
                    missing.add(cl)
                    v = klass.get("bw_shard", 10.0)
                total += v
        est[phase] = dict(estimated_wall_s=round(total, 1),
                          classes_without_pilot=sorted(missing))
    dump(out / "rates.json", rates)
    dump(out / "estimate.json", dict(class_wall_s=klass,
                                     stream_overhead_s=ov, phases=est))
    return rates, est


# ------------------------------------------------------------------ main
def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--phase", choices=PHASES)
    ap.add_argument("--campaign", type=Path,
                    help="campaign root under log/partial_write_paths/")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--bdf", default=D.BDF)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--reduce", type=Path)
    ap.add_argument("--confirm", type=Path,
                    help="JSON list of groups for --phase confirm")
    a = ap.parse_args()
    if a.reduce:
        print(write_summary(a.reduce))
        return
    if not a.phase:
        ap.error("--phase is required")
    hdm_node, hdm_how = discover_hdm()
    root = index = None
    rates = None
    if a.campaign:
        root = (REPO / a.campaign) if not a.campaign.is_absolute() else a.campaign
        index = load_index(root)
        pil = selected(index, "pilot")
        if pil and (REPO / pil["path"] / "rates.json").exists():
            rates = json.loads((REPO / pil["path"] / "rates.json").read_text())
    if a.phase == "confirm" and not a.confirm:
        ap.error("--phase confirm needs --confirm <groups.json>")
    cells = build_cells(a.phase, a.reps, hdm_node, rates, a.confirm)

    if a.dry_run:
        from collections import Counter
        print(json.dumps(dict(
            phase=a.phase, cells=len(cells), hdm_node=hdm_node,
            rates_frozen=rates is not None,
            classes=Counter(P.cell_class(c) for c in cells),
            matrix=[dict(case_id=c["case_id"], argv=P.command(
                c, "<out>/raw/" + c["case_id"] + (
                    "" if c["kind"] in ("lat", "smoke") else ".csv"), a.bdf))
                for c in cells]), indent=1))
        return

    if os.geteuid() != 0:
        ap.error("a hardware run requires root")
    if not a.campaign:
        ap.error("--campaign is required for a hardware run")
    if not re.fullmatch(r"log/partial_write_paths/[^/]+_(?:remeasure|se_fill)",
                        str(a.campaign)):
        ap.error("--campaign must be log/partial_write_paths/<stamp>_remeasure "
                 "or <stamp>_se_fill (relative to the repo)")
    root_rel = str(a.campaign)
    root.mkdir(parents=True, exist_ok=True)
    if index is None:
        index = new_index(root, root_rel)
        dump(root / "run_index.json", index)

    # ---- ORDER GATES (ds §4) ------------------------------------------
    smoke_ok = selected(index, "smoke")
    se_smoke_ok = selected(index, "smoke_se")
    if a.phase not in ("smoke", "smoke_se", "lat_se") and not smoke_ok:
        raise SystemExit("REFUSED: no complete smoke in run_index.json -- the "
                         "byte gate must pass before any other phase")
    if (a.phase in P.FORMAL_PHASES + ("confirm", "ladder_low")
            and not selected(index, "pilot")):
        raise SystemExit("REFUSED: no complete pilot -- stream loops and the "
                         "wall estimate must be frozen first")
    if a.phase == "lat_se" and not se_smoke_ok:
        raise SystemExit("REFUSED: no complete smoke_se in run_index.json -- "
                         "the S/E byte gate must pass before latency")
    correctness_attempt = se_smoke_ok if a.phase == "lat_se" else smoke_ok
    if hdm_node is None and any(c["target_kind"] == "hdm" for c in cells):
        raise SystemExit("REFUSED: no HDM node found; HDM cells cannot run")

    out = attempt_dir(root, a.phase)
    out.mkdir(parents=True)
    (out / "raw").mkdir()
    out_rel = root_rel + "/" + out.name
    lock = os.open(D.RIGLOCK, os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(lock)
        raise SystemExit("shared rig lock is held; no hardware touched")
    if D.tenants():
        os.close(lock)
        raise SystemExit("another rig binary is active: %s; no hardware "
                         "touched" % D.tenants())
    os.write(lock, ("claude partial_write_paths %s %s\n"
                    % (now(), out_rel)).encode())

    attempt = dict(phase=a.phase, path=out_rel, status="preflight",
                   started_utc=now(), cells=len(cells))
    record_attempt(root, attempt)
    m = dict(schema=P.SCHEMA_VERSION, phase=a.phase, attempt=out_rel,
             campaign=root_rel, log_root_abs=str(root.resolve()),
             started_utc=now(), hostname=socket.gethostname(), argv=sys.argv,
             resolved=dict(bdf=a.bdf, reps=a.reps, hdm_node=hdm_node,
                           hdm_node_how=hdm_how, order_seed=P.ORDER_SEED,
                           lat_seed=P.LAT_SEED, rates_frozen=rates is not None,
                           ctrl_cpu=P.CTRL_CPU, lat_cpu=P.LAT_CPU,
                           confirm=str(a.confirm) if a.confirm else None),
             n_cells=len(cells), cells=cells,
             mask_map={k: "0x%016x" % v[0] for k, v in P.MASKS.items()},
             spec=SPEC, spec_sha256=sha256(REPO / SPEC), plan=PLAN_DOC,
             plan_sha256=sha256(REPO / PLAN_DOC),
             git_sha=sh(["git", "rev-parse", "HEAD"], check=False).stdout.strip(),
             binary_sha256={b: sha256(REPO / "bin" / b) for b in BINARIES},
             script_sha256={p.name: sha256(p) for p in
                            Path(__file__).parent.glob("*.py")},
             rtl_tag_checkout=rtl_repo_tag(),
             correctness_run=(correctness_attempt["path"]
                              if correctness_attempt else "this phase"),
             status="preflight")
    pil = selected(index, "pilot")
    if pil and (REPO / pil["path"] / "estimate.json").exists():
        est = json.loads((REPO / pil["path"] / "estimate.json").read_text())
        m["estimated_wall_s"] = est["phases"].get(a.phase, {}).get(
            "estimated_wall_s")
        m["estimate_source"] = pil["path"] + "/estimate.json"
    diff = sh(["git", "diff", "--", "src", "include", "python", "tests",
               "fpga"], check=False).stdout
    (out / "git.diff").write_text(diff)
    (out / "git.status").write_text(sh(["git", "status", "--short"],
                                       check=False).stdout)
    m["git_dirty"] = bool(diff.strip())
    for path in Path(__file__).parent.glob("*.py"):
        (out / path.name).write_bytes(path.read_bytes())
    dump(out / "manifest.json", m)

    pf = PrefetchBracket()
    saved = dict(bar=None, hp={}, uncore={})
    graceful = []

    def stop(signum, frame):
        raise KeyboardInterrupt("signal %d" % signum)

    def stop_after_cell(signum, frame):
        graceful.append("signal %d" % signum)
        print("stop requested; finishing the current cell", flush=True)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGUSR1, stop_after_cell)
    pre = m["preflight"] = {}
    status = "stopped"
    try:
        pre["bmc_before"] = bmc_tail()
        pre["numactl"] = sh(["numactl", "-H"], check=False).stdout
        ok, facts = cpu_proof()
        pre["cpu_proof_ok"], pre["cpu_topology"] = ok, facts
        if not ok:
            raise RuntimeError("cpu topology does not match the plan's cores")
        sh(["modprobe", "msr"], check=False)
        # PCI COMMAND: record, then set ONLY Memory Space + Bus Master.
        saved["bar"] = sh(["setpci", "-s", a.bdf, "COMMAND"]).stdout.strip()
        pre["bar_command_before"] = saved["bar"]
        sh(["setpci", "-s", a.bdf, "COMMAND=0006:0006"])
        pre["bar_command_armed"] = sh(["setpci", "-s", a.bdf,
                                       "COMMAND"]).stdout.strip()
        if int(pre["bar_command_armed"], 16) & 6 != 6:
            raise RuntimeError("PCI COMMAND Memory/Bus Master did not stick")
        pre["link"] = D.lnksta(a.bdf)
        # Hugepages: record per node, raise to the need, verify.
        for name, node in hp_node_list(hdm_node):
            saved["hp"][node] = hp_read(node)
            if saved["hp"][node] < HP_NEED[name]:
                hp_write(node, HP_NEED[name])
            got = hp_read(node, "free_hugepages")
            pre.setdefault("hugepages", {})[node] = dict(
                before=saved["hp"][node], nr=hp_read(node), free=got,
                need=HP_NEED[name])
            if got < HP_NEED[name]:
                raise RuntimeError("node %d has %d free 2 MiB pages, need %d"
                                   % (node, got, HP_NEED[name]))
        pf.read_all()
        pre["msr_1a4_before_run"] = pf.summary()
        pre["msr_1a4_per_cpu"] = pf.saved
        for cpu in (0, 32):
            saved["uncore"][cpu] = sh(["rdmsr", "-p", str(cpu),
                                       "0x620"]).stdout.strip()
        pre["msr_620_before_run"] = dict(saved["uncore"])
        pf.arm()
        for cpu in saved["uncore"]:
            sh(["wrmsr", "-p", str(cpu), "0x620", UNCORE_PIN])
        pre["msr_620_run"] = {cpu: sh(["rdmsr", "-p", str(cpu), "0x620"]
                                      ).stdout.strip() for cpu in (0, 32)}
        pre["unfreeze_uncore"] = D.unfreeze_uncore()
        pre["dev_ready"] = D.dev_ready(a.bdf)
        if not pre["dev_ready"]:
            raise RuntimeError("device not READY before the phase")
        # THE CAPABILITY PREFLIGHT, both ports, and both banks at full64.
        pr = probe(a.bdf)
        pre["pw_probe"] = pr["text"]
        pre["rtl_timestamp_loaded"] = pr["timestamp"]
        if pr["timestamp"].lower() in ("0xffffffffffffffff", "na"):
            raise RuntimeError("all-ones BAR read: MMIO is not valid")
        if not (pr["rc"] == 0 and pr["ok"]
                and all(pr["pw_id"].get(p, "").lower() == PW_ID_EXPECT
                        for p in (1, 0))):
            raise RuntimeError("partial-write capability missing on a port")
        if any(pr["wstrb"].get(p) != FULL for p in (1, 0)):
            raise RuntimeError("a strobe bank is not full64 before the phase "
                               "(leaked mask): %s" % pr["wstrb"])
        ctx = dict(bdf=a.bdf, root=root, out_rel=out_rel,
                   rtl_timestamp=pr["timestamp"], pw_id=pr["pw_id"],
                   correctness_run=m["correctness_run"])
        m["status"] = "running"
        dump(out / "manifest.json", m)
        attempt["status"] = "running"
        record_attempt(root, attempt)

        with (out / "result.csv").open("w", buffering=1) as f, \
             (out / "cell_walls.csv").open("w", buffering=1) as fw, \
             (out / "report.txt").open("w", buffering=1) as report:
            w = csv.DictWriter(f, fieldnames=P.FIELDS)
            w.writeheader()
            ww = csv.writer(fw)
            ww.writerow(["case_id", "class", "elapsed_s", "raw_json"])
            report.write("phase %s  %s  cells=%d  spec=%s\n"
                         % (a.phase, out_rel, len(cells), SPEC))
            t0 = time.monotonic()
            for i, c in enumerate(cells, 1):
                D.unfreeze_uncore()
                r, elapsed = run_cell(c, out, ctx)
                w.writerow(r)
                ww.writerow([c["case_id"], P.cell_class(c), "%.3f" % elapsed,
                             os.path.relpath(str(out / "raw" / c["case_id"])
                                             + ".json", str(root))])
                if c["kind"] in ("lat", "timer"):
                    shown = "p50=%s p99=%s ns" % (r["lat_p50_ns"],
                                                  r["lat_p99_ns"])
                elif c["kind"] == "smoke":
                    shown = "bytes=%s mism=%s" % (r["bytes_checked"],
                                                  r["byte_mismatches"])
                else:
                    shown = "%s Mops/s %s GB/s useful" % (
                        r["achieved_mops"], r["useful_GBps"])
                line = ("[%d/%d %.0fs] %s %s gate=%s wall=%.1fs"
                        % (i, len(cells), time.monotonic() - t0, c["case_id"],
                           shown, r["gate_mask"] or "PASS", elapsed))
                print(line, flush=True)
                report.write(line + "\n")
                if str(r["valid"]) != "1":
                    raise CellFailed("cell failed %s: %s; raw %s"
                                     % (c["case_id"], r["gate_mask"],
                                        r["source_raw"]))
                if (out / "STOP").exists():
                    graceful.append(str(out / "STOP"))
                if graceful:
                    m["stopped_after_cell"] = dict(
                        reason=graceful[0], cells_done=i,
                        cells_planned=len(cells))
                    break
        status = "complete" if not graceful else "stopped_after_cell"
    except CellFailed as exc:
        status = "stopped_on_failure"
        m["error"] = str(exc)
        print("STOPPED: " + str(exc), flush=True)
    except BaseException as exc:
        status = "stopped"
        m["error"] = repr(exc)
        raise
    finally:
        rest = m["restore"] = {}
        pr = probe(a.bdf) if saved["bar"] is not None else None
        if pr:
            rest["pw_banks_after"] = pr["wstrb"]
            rest["pw_banks_full64"] = all(pr["wstrb"].get(p) == FULL
                                          for p in (1, 0))
        rest["dev_ready_after"] = D.dev_ready(a.bdf) if saved["bar"] else None
        pf.restore()
        rest["prefetch_mismatches"] = pf.verify() if pf.fds else {}
        rest["uncore"] = {}
        for cpu, value in saved["uncore"].items():
            try:
                sh(["wrmsr", "-p", str(cpu), "0x620", "0x" + value])
                cur = sh(["rdmsr", "-p", str(cpu), "0x620"]).stdout.strip()
                rest["uncore"][cpu] = dict(expected=value, current=cur,
                                           ok=cur == value)
            except Exception as exc:                  # noqa: BLE001
                rest["uncore"][cpu] = dict(error=repr(exc))
        rest["hugepages"] = {}
        for node, n in saved["hp"].items():
            try:
                hp_write(node, n)
                rest["hugepages"][node] = dict(expected=n, current=hp_read(node),
                                               ok=hp_read(node) == n)
            except Exception as exc:                  # noqa: BLE001
                rest["hugepages"][node] = dict(error=repr(exc))
        if saved["bar"] is not None:
            sh(["setpci", "-s", a.bdf, "COMMAND=" + saved["bar"]], check=False)
            cur = sh(["setpci", "-s", a.bdf, "COMMAND"], check=False).stdout.strip()
            rest["bar_command"] = dict(expected=saved["bar"], current=cur,
                                       ok=cur == saved["bar"])
        rest["bmc_after"] = bmc_tail()
        rest["bmc_unchanged"] = rest["bmc_after"] == pre.get("bmc_before")
        if (out / "result.csv").exists():
            m["reduction"] = write_summary(out)
            if a.phase == "pmon":
                write_pmon_csv(out, root)
            if a.phase == "pilot" and status == "complete":
                rates, est = pilot_outputs(out, root)
                m["pilot_estimate"] = est
        m["status"] = status
        m["finished_utc"] = now()
        dump(out / "manifest.json", m)
        attempt.update(status=status, finished_utc=m["finished_utc"],
                       reduction=m.get("reduction"),
                       manifest_sha256=sha256(out / "manifest.json"))
        for name in ("result.csv", "summary.csv"):
            if (out / name).exists():
                attempt[name.split(".")[0] + "_sha256"] = sha256(out / name)
        record_attempt(root, attempt)
        # Hand the phase back to the operator who ran sudo, so the analysis
        # and the result docs can be written without root.
        if os.environ.get("SUDO_UID"):
            owner = "%s:%s" % (os.environ["SUDO_UID"],
                               os.environ.get("SUDO_GID", os.environ["SUDO_UID"]))
            subprocess.run(["chown", "-R", owner, str(out),
                            str(root / "run_index.json")], check=False)
        os.close(lock)
    print("DONE %s status=%s %s" % (out_rel, status, m.get("reduction")),
          flush=True)
    if status != "complete":
        sys.exit(3)


if __name__ == "__main__":
    main()
