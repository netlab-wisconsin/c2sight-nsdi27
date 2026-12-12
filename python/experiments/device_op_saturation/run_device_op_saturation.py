#!/usr/bin/env python3
"""Run the frozen device-op supplement, preserving every command and raw cell."""
import argparse
import csv
import fcntl
import hashlib
import json
import math
import os
import re
from pathlib import Path
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import time
from datetime import datetime, timezone

try:
    from . import plan as P
except ImportError:
    import plan as P

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "python/lib"))
sys.path.insert(0, str(REPO / "python/experiments/device_bw_ceiling"))
from prefetch_msr import PrefetchBracket
import run_device_bw_ceiling as D


def dump(path, value):
    path.write_text(json.dumps(value, indent=2, ensure_ascii=False) + "\n")


def shell(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, check=True,
                          timeout=30, **kw).stdout.strip()


def number(d, key, default=float("nan")):
    try:
        return float(d[key])
    except (KeyError, ValueError, TypeError):
        return default


def notes_dict(row):
    return dict(kv.split("=", 1) for kv in row.get("notes", "").split(";") if "=" in kv)


def reduce_cell(c, row, rc, ready, perf_text, source_csv, source_log):
    n = notes_dict(row)
    held, hdm = P.is_holder(c["path"]), c["path"].startswith("HDM")
    issued, done = number(row, "issued_ops"), number(row, "completed_ops")
    active = number(n, "hw_s")
    wall = number(n, "rep_wall_s" if held else "wall_s")
    rate = done / active / 1e6 if active > 0 else float("nan")
    direction = "aw" if P.op_spec(c["op"])[0] == "wr" else "ar"
    p0_direction = "aw" if c["op"] == "mix_nc" else direction
    g = []

    def gate(ok, name):
        if not ok:
            g.append(name)

    gate(rc == 0 and number(n, "err") == 0, "G_RC")
    gate(issued == done == P.expected_ops(c), "G_OPS")
    gate(n.get("bstat_ok") == "1" and "bstat_identities" not in n
         and number(n, "bstat_ops_done") == done, "G_BSTAT")
    fire = number(n, f"bstat_p1_{direction}_fire", 0) + number(n, f"bstat_p0_{p0_direction}_fire", 0)
    gate(fire == done, "G_FIRE")
    gate(c["ports"] == 1 or n.get("bstat_p0") == "engaged", "G_PORT")
    node = 2 if hdm else (1 if c["path"] in ("P1", "P2") else 0)
    gate(n.get("hugetlb") == "1" and number(n, "node") == node
         and number(n, "target_hdm") == int(hdm) and n.get("d2h_bypass") == "0", "G_PA")
    if held:
        gate(number(n, "src_placed_frac") == 1 and number(n, "src_placed") == c["window_bytes"], "G_PLACE")
        gate(n.get("imc_bracket") in ("work", "per_pass")
             and number(n, "imc_passes") == c["rounds"], "G_IMC")
    if hdm:
        gate(n.get("dev_flush_post") == "ok", "G_FLUSH")
    elif c["op"] in ("rd_shared", "rd_owned", "wr_owned"):
        gate(n.get("host_flush_post") == "ok", "G_FLUSH")
    gate(ready, "G_IDLE")
    # FPGA and host clocks differ slightly; retain the raw ratio rather than
    # rejecting a valid stream for a few ppm or clamping its duty to 1.
    gate(math.isfinite(active) and active > 0 and math.isfinite(wall)
         and wall > 0 and active <= wall * 1.01, "G_FRAME")
    if not held:
        gate(active >= 1, "G_SHORT")

    tx = rx = float("nan")
    if not held:
        vals = D.parse_perf(perf_text)
        pwall = D.perf_wall_s(perf_text)
        v = {k: vals.get(ev) for k, ev in D.CXLCM_EVENTS}
        perf_ok = all(x is not None and math.isfinite(x) for x in v.values())
        # perf column 5 is the enabled percentage. Scaled/multiplexed data
        # cannot pass merely because the counts look plausible.
        percentages = [float(f[4]) for line in perf_text.splitlines()
                       if len(f := line.split(";")) >= 5 and f[2] in vals]
        gate(perf_ok and len(percentages) == 8 and min(percentages, default=0) >= 99.9, "G_PERF")
        if perf_ok:
            gate(pwall > 0 and 1.7e9 <= v["cm_clockticks"] / pwall <= 2.2e9, "G_CLK")
            gate(v["txc_valid"] > 0 and abs(v["txc_valid"] - v["txc_prot"] - v["txc_ctrl"]) <= .01 * v["txc_valid"], "G_FLIT_ID")
            if active > 0:
                tx, rx = v["txc_valid"] / active / D.F_LINK, v["rxc_valid"] / active / D.F_LINK
            if not hdm:
                gate(max(tx, rx) <= 1.02, "G_LINK")

    result = {k: c.get(k, "") for k in P.FIELDS}
    result.update(issued_ops=issued, completed_ops=done, active_s=active, wall_s=wall,
                  achieved_mops=rate, gb_s=rate * .064,
                  duty=active / wall if wall > 0 else float("nan"),
                  p1_stall=number(n, f"bstat_p1_{direction}_stall_frac"),
                  p0_stall=number(n, f"bstat_p0_{p0_direction}_stall_frac"),
                  imc_rd_per_op=number(n, "imc_cas_rd_per_op"),
                  link_util_tx=tx if not hdm else float("nan"),
                  link_util_rx=rx if not hdm else float("nan"),
                  process_link_util_tx=tx, process_link_util_rx=rx,
                  rc=rc, gate="+".join(g), valid=int(not g),
                  source_csv=str(source_csv), source_log=str(source_log))
    return {k: ("NA" if isinstance(v, float) and not math.isfinite(v) else v)
            for k, v in result.items()}


def reduce_run(out):
    with (out / "result.csv").open() as f:
        rows = list(csv.DictReader(f))
    groups = {}
    for r in rows:
        groups.setdefault(tuple(r[k] for k in P.GROUP), []).append(r)
    cols = P.GROUP + ["reps", "valid_reps", "mops_median", "mops_min", "mops_max", "gbs_median", "duty_median"]
    with (out / "summary.csv").open("w") as f:
        w = csv.DictWriter(f, fieldnames=cols)
        w.writeheader()
        for key, rs in groups.items():
            good = [r for r in rs if r["valid"] == "1"]
            d = dict(zip(P.GROUP, key), reps=len(rs), valid_reps=len(good))
            for col in cols[len(P.GROUP) + 2:]:
                d[col] = "NA"
            if good:
                rates = [float(r["achieved_mops"]) for r in good]
                d.update(mops_median=statistics.median(rates), mops_min=min(rates), mops_max=max(rates),
                         gbs_median=statistics.median(rates) * .064,
                         duty_median=statistics.median(float(r["duty"]) for r in good))
            w.writerow(d)
    return {"cells": len(rows), "valid": sum(r["valid"] == "1" for r in rows),
            "groups_with_three_valid_reps": sum(sum(r["valid"] == "1" for r in rs) >= 3 for rs in groups.values())}


def killpg(proc, sig):
    """Signal the actor's group, tolerating a child that has already exited."""
    try:
        os.killpg(proc.pid, sig)
    except ProcessLookupError:
        pass


def run_cell(c, out, bdf):
    base = out / "raw" / c["case_id"]
    csv_path, log_path, perf_path = (Path(str(base) + ext) for ext in (".csv", ".log", ".perf"))
    cmd = P.command(c, csv_path, str(REPO / "bin/bw_run"), bdf)
    if not P.is_holder(c["path"]):
        cmd = D.perf_prefix(str(perf_path)) + cmd
    start = time.monotonic()
    with log_path.open("w") as log:
        proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            rc = proc.wait(timeout=180)
        except BaseException:
            # A child that already exited must not turn into ESRCH and mask
            # the original interruption.
            killpg(proc, signal.SIGTERM)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                killpg(proc, signal.SIGKILL)
                proc.wait()
            raise
    ready = D.dev_ready(bdf)
    elapsed = time.monotonic() - start
    dump(Path(str(base) + ".json"), dict(cell=c, argv=cmd, rc=rc, ready=ready, elapsed_s=elapsed))
    raw = []
    if csv_path.exists():
        with csv_path.open() as f:
            raw = list(csv.DictReader(f))
    r = reduce_cell(c, raw[0] if len(raw) == 1 else {}, rc, ready,
                    perf_path.read_text() if perf_path.exists() else "", csv_path, log_path)
    return r, elapsed


def review_host_issues(bdf, sysfs=Path("/sys")):
    """Inspect metadata only. Never open BARs, MSRs or the rig lock here."""
    issues = []
    pci = sysfs / "bus/pci/devices" / bdf
    for field, expected in (("vendor", "0x8086"), ("device", "0x0ddb"), ("numa_node", "1")):
        path = pci / field
        if not path.is_file() or path.read_text().strip() != expected:
            issues.append(f"PF1 {field} does not match the reference machine")
    if not (pci / "resource2").is_file():
        issues.append("PF1 BAR2 missing")
    for node in (0, 1):
        system = sysfs / "devices/system"
        free = system / f"node/node{node}/hugepages/hugepages-2048kB/free_hugepages"
        if not free.is_file() or int(free.read_text()) < 8:
            issues.append(f"reserve at least eight free 2 MiB huge pages on node {node}")
        for cpu in range(32 * node, 32 * node + 16):
            if not (system / f"cpu/cpu{cpu}/node{node}").is_dir():
                issues.append(f"holder CPU {cpu} missing on node {node}")
                break
    if not Path(D.RIGLOCK).is_file():
        issues.append("shared rig lock not configured")
    if not os.access(REPO / "bin/bw_run", os.X_OK):
        issues.append("build bin/bw_run")
    for tool in ("git", "ipmitool", "numactl", "rdmsr", "wrmsr", "setpci", "lspci"):
        if not shutil.which(tool):
            issues.append(f"missing {tool}")
    return issues


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--phase", choices=("smoke", "paths", "hdm", "review"), default="paths")
    ap.add_argument("--reps", type=int)
    ap.add_argument("--out", type=Path)
    ap.add_argument("--bdf")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--check-review-host", action="store_true",
                    help="inspect review prerequisites without hardware access")
    ap.add_argument("--reduce", type=Path)
    a = ap.parse_args()
    if a.check_review_host and (a.phase != "review" or a.dry_run or a.reduce or not a.bdf):
        ap.error("--check-review-host requires --phase review and --bdf alone")
    if a.reduce:
        print(reduce_run(a.reduce.resolve()))
        return
    review = a.phase == "review"
    if review:
        if a.reps not in (None, 3):
            ap.error("review requires three repetitions")
        if not (a.dry_run or a.check_review_host) and (not a.bdf or not a.out):
            ap.error("review collection requires explicit --bdf and --out")
        if a.bdf and not re.fullmatch(r"[a-fA-F0-9]{4}:[a-fA-F0-9]{2}:[01][a-fA-F0-9]\.1", a.bdf):
            ap.error("review requires the verified full PF1 address")
    a.bdf = a.bdf or D.BDF
    if a.check_review_host:
        issues = review_host_issues(a.bdf)
        print(json.dumps({"issues": issues, "scope": "metadata only"}, indent=2))
        return int(bool(issues))
    reps = a.reps or (1 if a.phase == "smoke" else 3)
    if reps < 1:
        ap.error("--reps must be positive")
    cells = [P.complete_cell(c) for c in P.cells(a.phase, reps)]
    stamp = datetime.now(timezone.utc).strftime("%Y%m%d_%H%M%S")
    out = (a.out or REPO / "log/device_op_saturation" / (stamp + "_" + a.phase)).resolve()
    if a.dry_run:
        matrix = [dict(c, argv=P.command(c, "<out>/raw/" + c["case_id"] + ".csv", bdf=a.bdf))
                  for c in cells]
        print(json.dumps(dict(phase=a.phase, cells=len(cells), matrix=matrix), indent=2))
        return
    if os.geteuid() != 0:
        ap.error("hardware run requires root")
    if not out.is_relative_to((REPO / "log").resolve()):
        ap.error("--out must be under repository log/")
    if review:
        issues = review_host_issues(a.bdf)
        if issues:
            ap.error(", ".join(issues))
    out.mkdir(parents=True, exist_ok=False)
    (out / "raw").mkdir()
    lock = os.open(D.RIGLOCK, os.O_RDWR | os.O_APPEND | (0 if review else os.O_CREAT), 0o644)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(lock)
        raise SystemExit("shared rig lock is held; no hardware touched")
    if D.tenants():
        os.close(lock)
        raise SystemExit("another rig binary is active; no hardware touched")
    os.write(lock, f"codex device_op_saturation {stamp} {out}\n".encode())
    pf = PrefetchBracket()
    saved_uncore = {}
    m = dict(schema=1, phase=a.phase, started_utc=stamp, hostname=socket.gethostname(),
             argv=sys.argv, cells=cells, git_sha=shell(["git", "rev-parse", "HEAD"]),
             binary_sha256=hashlib.sha256((REPO / "bin/bw_run").read_bytes()).hexdigest(),
             spec="doc/specs/2026-09-09-device-op-saturation-ds.zh.md", status="preflight")
    (out / "git.diff").write_text(shell(["git", "diff", "--", "src", "include", "python", "tests"]))
    (out / "git.status").write_text(shell(["git", "status", "--short"]))
    for path in Path(__file__).parent.glob("*.py"):
        (out / path.name).write_bytes(path.read_bytes())
    dump(out / "manifest.json", m)

    def stop(signum, frame):
        raise KeyboardInterrupt(f"signal {signum}")

    def stop_after_cell(signum, frame):
        # Graceful stop: let the running actor finish its own flush, then leave
        # the loop through the normal path so the ledger and the hardware
        # restore stay consistent.
        graceful.append(f"signal {signum}")
        print("stop requested; finishing the current cell", flush=True)

    graceful = []
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGUSR1, stop_after_cell)
    try:
        m["bmc_before"] = shell(["ipmitool", "sel", "list"])
        m["topology"] = shell(["numactl", "-H"])
        pf.read_all()
        m["msr_1a4_before_run"] = pf.summary()
        m["msr_1a4_per_cpu"] = pf.saved
        for cpu in (0, 32):
            saved_uncore[cpu] = shell(["rdmsr", "-p", str(cpu), "0x620"])
        m["msr_620_before_run"] = saved_uncore
        dump(out / "manifest.json", m)
        if review:
            pf.dirty = True  # restore even after a partial arm
        pf.arm()
        for cpu in saved_uncore:
            shell(["wrmsr", "-p", str(cpu), "0x620", "0x1717"])
        # The operator prepares PF1. Review collection must not rewrite COMMAND.
        m["bar_command"] = (shell(["setpci", "-s", a.bdf, "COMMAND"])
                            if review else D.enable_bar(a.bdf))
        m["link"] = D.lnksta(a.bdf)
        if int(m["bar_command"], 16) & 6 != 6:
            raise RuntimeError("BAR not armed")
        if D.unfreeze_uncore() != ["0", "32"] or not D.dev_ready(a.bdf):
            raise RuntimeError("uncore/device preflight failed")
        if a.phase == "hdm":
            with (out / "hdm_smoke.log").open("w") as log:
                subprocess.run(["bash", "scripts/hdm_device_smoke.sh", a.bdf], cwd=REPO,
                               stdout=log, stderr=subprocess.STDOUT, check=True, timeout=180)
            # The legacy smoke reads iMC/CHA; release its global freeze.
            D.unfreeze_uncore()
        m["status"] = "running"
        dump(out / "manifest.json", m)
        with (out / "result.csv").open("w", buffering=1) as f, (out / "report.txt").open("w", buffering=1) as report:
            w = csv.DictWriter(f, fieldnames=P.FIELDS)
            w.writeheader()
            for i, c in enumerate(cells, 1):
                # iMC/CHA ownership in a preceding holder cell may freeze perf.
                released = D.unfreeze_uncore()
                if review and released != ["0", "32"]:
                    raise RuntimeError("uncore counters unavailable")
                r, elapsed = run_cell(c, out, a.bdf)
                w.writerow(r)
                line = f"[{i}/{len(cells)}] {c['case_id']} {r['achieved_mops']} Mops/s duty={r['duty']} gate={r['gate'] or 'PASS'} wall={elapsed:.2f}s"
                print(line, flush=True)
                report.write(line + "\n")
                if not r["valid"]:
                    raise RuntimeError(f"cell failed {c['case_id']}: {r['gate']}; see {r['source_log']}")
                if (out / "STOP").exists():
                    graceful.append(str(out / "STOP"))
                if graceful:
                    m["stopped_after_cell"] = dict(reason=graceful[0], cells_done=i,
                                                   cells_planned=len(cells))
                    report.write(f"stopped after cell {i}/{len(cells)}: {graceful[0]}\n")
                    print(f"stopped after cell {i}/{len(cells)}: {graceful[0]}", flush=True)
                    break
        m["status"] = "complete" if not graceful else "stopped_after_cell"
    except BaseException as exc:
        m["status"] = "stopped"
        m["error"] = repr(exc)
        raise
    finally:
        pf.restore()
        m["prefetch_restore_mismatches"] = pf.verify() if pf.fds else {}
        m["uncore_restore"] = {}
        for cpu, value in saved_uncore.items():
            try:
                shell(["wrmsr", "-p", str(cpu), "0x620", "0x" + value])
                current = shell(["rdmsr", "-p", str(cpu), "0x620"])
                m["uncore_restore"][cpu] = dict(expected=value, current=current, ok=current == value)
            except Exception as exc:
                m["uncore_restore"][cpu] = dict(error=repr(exc))
        try:
            m["bmc_after"] = shell(["ipmitool", "sel", "list"])
            m["bmc_unchanged"] = m["bmc_after"] == m.get("bmc_before")
        except Exception as exc:
            m["bmc_error"] = repr(exc)
        if (out / "result.csv").exists():
            m["reduction"] = reduce_run(out)
        m["finished_utc"] = datetime.now(timezone.utc).isoformat()
        dump(out / "manifest.json", m)
        os.close(lock)
    if review and (m["status"] != "complete" or m["prefetch_restore_mismatches"]
                   or set(m["uncore_restore"]) != {0, 32}
                   or not all(r.get("ok") for r in m["uncore_restore"].values())
                   or not m.get("bmc_unchanged")):
        raise SystemExit("Review stopped or restoration check failed. Operator inspection required.")
    print(f"DONE {out}: {m['reduction']}", flush=True)


if __name__ == "__main__":
    sys.exit(main())
