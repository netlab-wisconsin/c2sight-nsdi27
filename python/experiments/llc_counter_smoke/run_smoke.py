#!/usr/bin/env python3
"""run_smoke -- llc_counter_smoke's runner (tier 1: 15 rows x 15 groups).

Design: doc/specs/2026-09-11-llc-counter-smoke-ds.zh.md
Execution sheet + amendments A1-A9: doc/specs/2026-09-11-llc-counter-smoke-plan.zh.md
Tables (rows, groups, gates): smoke_plan.py.  Reducer: smoke_read.py.

  python3 run_smoke.py --dry-run                 # every command, no rig, no root
  python3 run_smoke.py --dry-run --bw-dry-run    # + `bw_run --dry-run` per row
  sudo python3 run_smoke.py                      # tier 1, then the repeats
  sudo python3 run_smoke.py --base log/llc_counter_smoke/<id>   # resume
  touch <base>/STOP                              # stop after the current cell

IT OWNS THE RIG FOR ITS WHOLE LIFE (ds s9 item 1).  Every cell reprograms the
PMON of all CHAs on both sockets and most drive the FPGA, so it takes
log/llc_counter_smoke/.script.lock (one copy), then the box-wide flock
log/gdir_bw_lat/.rig.lock (waits while another campaign holds it), then
waits for 60 s with no rig process -- matched by comm (15-char names), by
/proc/<pid>/exe under bin/, and by a python/experiments/*/run_*.py driver.

MACHINE STATE: it reads, changes and restores AS FOUND -- never a constant --
MSR 0x1a4 (prefetchers off, the shared PrefetchBracket), the 2 MiB hugepage
pools of nodes 0/1 (A7), and the PCIe COMMAND of the device (only the
Memory-Space and Bus-Master bits are added).  0x620 is recorded, not changed:
bw_run does not pin the uncore and the smoke converts no cycles to ns.

A FAILED CELL: a device cell gets the reset ladder and one retry; a second
failure, a host failure, or a usage error stops the run with the evidence
left in place.  Nothing is written under result/.
"""
import argparse
import datetime
import fcntl
import hashlib
import json
import os
import pathlib
import re
import signal
import socket
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPO / "python" / "lib"))
import smoke_plan as P  # noqa: E402
import smoke_read as R  # noqa: E402

BW_RUN = str(REPO / "bin" / "bw_run")
PW_PROBE = str(REPO / "bin" / "tgen_pw_probe")
DEV_READY = str(REPO / "scripts" / "dev_ready.py")
TGEN_TEST = str(REPO / "bin" / "tgen_test")
RIGLOCK = REPO / "log" / "gdir_bw_lat" / ".rig.lock"
LOGROOT = REPO / "log" / "llc_counter_smoke"
DS = REPO / "doc" / "specs" / "2026-09-11-llc-counter-smoke-ds.zh.md"
PLAN = REPO / "doc" / "specs" / "2026-09-11-llc-counter-smoke-plan.zh.md"
BDF = "0000:bd:00.1"
HP = "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/%s"
CELL_TIMEOUT_S = 300

# 15-char comm names (TASK_COMM_LEN - 1).  A full name longer than 15 bytes
# matches NOTHING, which is how a quiet-window check once passed a live probe.
TENANT_COMM = re.compile(
    r"^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test"
    r"|tgen_walk_shado|walker_probe|cacheline_state|host_bw_lat_pro"
    r"|host_hdm_bw_lat|sf_evict_ack_pr|sf_knee_lifetim|hitme_s1_batch_"
    r"|hitme_bwlat_pro|cha_imc_bottlen|imc_pa_map_prob|dram_bwlat_prob"
    r"|dram_rw_bwlat_p|rsf_ws_bwlat_pr|osb_upi_bwlat_p|tgen_pw_probe"
    r"|pw_bytes_test|hdm_hb_refresh_)$")
DRIVER = re.compile(r"python/experiments/[^/ ]+/run_[^/ ]+\.py")


def utcnow():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(
        timespec="seconds")


# ---- rig exclusivity ---------------------------------------------------------
def _ancestors():
    pids, p = set(), os.getpid()
    while p > 1 and p not in pids:
        pids.add(p)
        try:
            p = int(open("/proc/%d/stat" % p).read().rsplit(")", 1)[1].split()[1])
        except (OSError, IndexError, ValueError):
            break
    return pids


def tenants():
    mine, hits = _ancestors(), []
    for d in pathlib.Path("/proc").iterdir():
        if not d.name.isdigit() or int(d.name) in mine:
            continue
        try:
            comm = (d / "comm").read_text().strip()
            cmd = (d / "cmdline").read_bytes().replace(b"\0", b" ").decode(
                errors="replace").strip()
        except OSError:
            continue
        try:
            exe = os.readlink(d / "exe")
        except OSError:
            exe = ""
        if (TENANT_COMM.match(comm) or exe.startswith(str(REPO / "bin") + "/")
                or DRIVER.search(cmd)):
            hits.append("%s %s %s" % (d.name, comm, cmd[:140]))
    return hits


def take_locks(run_id):
    LOGROOT.mkdir(parents=True, exist_ok=True)
    sfd = os.open(str(LOGROOT / ".script.lock"),
                  os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    try:
        fcntl.flock(sfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        raise SystemExit("another run_smoke.py holds %s" %
                         (LOGROOT / ".script.lock"))
    RIGLOCK.parent.mkdir(parents=True, exist_ok=True)
    # O_APPEND: the rig lock file is a shared, append-only history.
    rfd = os.open(str(RIGLOCK), os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    said = 0.0
    while True:
        try:
            fcntl.flock(rfd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            break
        except OSError:
            if time.time() - said > 300:
                print("[rig] %s is held by another campaign -- waiting" % RIGLOCK,
                      flush=True)
                said = time.time()
            time.sleep(5)
    hist = RIGLOCK.read_text(errors="replace").strip().splitlines()
    os.write(rfd, ("claude llc_counter_smoke: run=%s pid=%d %s\n"
                   % (run_id, os.getpid(), utcnow())).encode())
    return sfd, rfd, (hist[-1] if hist else "")


def wait_clear(clear_s, max_s=0, poll=5.0):
    clear = waited = 0.0
    while True:
        t = tenants()
        if t:
            if clear:
                print("[rig] busy again after %.0f s clear: %s" % (clear, t[0]),
                      flush=True)
            clear = 0.0
        else:
            clear += poll
            if clear >= clear_s:
                print("[rig] clear for %.0f s -- taking it" % clear, flush=True)
                return
        time.sleep(poll)
        waited += poll
        if int(waited) % 300 == 0:
            print("[rig] still waiting (%.0f s): %s" % (waited, t[:1]), flush=True)
        if max_s and waited >= max_s:
            raise SystemExit("[rig] gave up after %.0f s" % waited)


# ---- machine state -------------------------------------------------------------
def rdmsr(cpu, reg):
    return subprocess.run(["rdmsr", "-p", str(cpu), reg], capture_output=True,
                          text=True).stdout.strip()


def pci_command(bdf):
    out = subprocess.run(["setpci", "-s", bdf, "COMMAND"], capture_output=True,
                         text=True).stdout.strip()
    return int(out, 16) if out else None


def set_pci_command(bdf, v):
    subprocess.run(["setpci", "-s", bdf, "COMMAND=%04x" % v], check=True)


def hp_get(node, what="nr_hugepages"):
    return int(open(HP % (node, what)).read())


def hp_set(node, n):
    with open(HP % (node, "nr_hugepages"), "w") as f:
        f.write(str(n))


def dev_ready(bdf):
    return subprocess.run([sys.executable, DEV_READY, bdf, "--quiet"],
                          capture_output=True).returncode == 0


def pw_probe(bdf):
    """(rc, both banks full64, output).  ds s9 item 3: a leaked byte mask
    turns every full-line write of this smoke into a partial one, silently."""
    p = subprocess.run([PW_PROBE, "--bdf", bdf], capture_output=True, text=True,
                       timeout=60)
    ports = dict(re.findall(r"^port (\d)\s*: wstrb=0x([0-9a-fA-F]{16})",
                            p.stdout, re.M))
    full = len(ports) == 2 and all(v.lower() == "f" * 16 for v in ports.values())
    return p.returncode, full, (p.stdout + p.stderr)


def md5(path):
    return hashlib.md5(open(path, "rb").read()).hexdigest()


def sha256(path):
    try:
        return hashlib.sha256(open(path, "rb").read()).hexdigest()
    except OSError:
        return None


# ---- cells ---------------------------------------------------------------------
def ledger_done(base):
    """Cases the ledger records as rc=0 AND smoke.csv holds (resume)."""
    led = base / "cells_run.csv"
    ok = set()
    if led.exists():
        for line in led.read_text().splitlines()[1:]:
            f = line.split(",")
            if len(f) >= 5 and f[4] == "0":
                ok.add(f[0])
    have = set()
    if (base / "smoke.csv").exists():
        have = {c["case"] for c in R.load_cells(base)[0]}
    return ok & have


def run_cell(base, bdf, row, group, rep):
    case = P.case_name(row, group, rep)
    out = base / "raw" / case
    out.mkdir(parents=True, exist_ok=True)
    argv = P.cell_argv(BW_RUN, bdf, row, group, str(base / "smoke.csv"), rep)
    t0, start = time.time(), utcnow()
    # A12: a clean LS LLC before every measured cell, so this row's own fills
    # evict clean lines only.  No PMON, no iMC, no CSV row.
    sc = P.scrub_argv(BW_RUN, bdf)
    with open(out / "scrub.log", "w") as f:
        f.write("# " + " ".join(sc) + "\n")
        f.flush()
        try:
            src = subprocess.run(sc, stdout=f, stderr=subprocess.STDOUT,
                                 timeout=120).returncode
        except subprocess.TimeoutExpired:
            src = "timeout"
    rc = 0 if src == 0 else "scrub_%s" % src
    with open(out / "stdout.log", "w") as f:
        f.write("# " + " ".join(argv) + "\n")
        f.flush()
        if rc == 0:
            try:
                rc = subprocess.run(argv, stdout=f, stderr=subprocess.STDOUT,
                                    timeout=CELL_TIMEOUT_S).returncode
            except subprocess.TimeoutExpired:
                rc = "timeout"
    led = base / "cells_run.csv"
    if not led.exists():
        led.write_text("case,row,group,rep,rc,seconds,start_utc\n")
    with open(led, "a") as f:
        f.write("%s,%s,%d,%d,%s,%.1f,%s\n" % (case, row, group, rep, rc,
                                               time.time() - t0, start))
    print("  %-10s rc=%s %.1f s" % (case, rc, time.time() - t0), flush=True)
    return rc


class Stop(Exception):
    pass


def run_list(base, bdf, todo, man, save, done):
    """Run (row, group, rep) cells in order; canary gate after each row's
    canaries (ds s4).  Raises Stop on a failure the ds says to stop on."""
    void = man.setdefault("row_void", {})
    for row, group, rep in todo:
        if (base / "STOP").exists():
            raise Stop("STOP file")
        if row in void and group not in P.CANARY_GROUPS:
            continue
        case = P.case_name(row, group, rep)
        if case in done:
            continue
        if P.ALL_ROWS[row].kind == "device":
            cmd = pci_command(bdf)
            if cmd is None or (cmd & 0x6) != 0x6:
                set_pci_command(bdf, (cmd or 0) | 0x6)
                man.setdefault("bar_rearm", []).append(
                    dict(before=case, command_was=cmd, at=utcnow()))
        rc = run_cell(base, bdf, row, group, rep)
        if rc == 2:
            raise Stop("usage error on %s (rc=2): the table is wrong" % case)
        if rc != 0 and P.ALL_ROWS[row].kind == "device":
            # ds s9 item 2 + the rig's reset ladder; one retry only.
            subprocess.run([TGEN_TEST, bdf, "--reset-only"], capture_output=True)
            cmd = pci_command(bdf) or 0
            set_pci_command(bdf, cmd | 0x6)
            man.setdefault("device_retry", []).append(dict(case=case, rc=rc,
                                                           at=utcnow()))
            save()
            if not dev_ready(bdf):
                raise Stop("device not ready after the reset ladder (%s)" % case)
            rc = run_cell(base, bdf, row, group, rep)
        if rc != 0:
            raise Stop("%s failed (rc=%s); evidence in raw/%s" % (case, rc, case))
        done.add(case)
        if rep == 1 and group == P.CANARY_GROUPS[-1] and row in P.CANARY_GATES:
            ok, det = R.canary_gate(R.load_cells(base)[0], row)
            man.setdefault("canary", {})[row] = dict(ok=ok, detail=det)
            if ok is False:
                void[row] = det
                print("  [G1] %s VOID: %s" % (row, det), flush=True)
            save()


# ---- main ----------------------------------------------------------------------
def parse_args(argv):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--tier", type=int, default=1, choices=(1, 2))
    ap.add_argument("--force-tier2", action="store_true",
                    help="run T1/T2 despite A9 (their positives are diluted)")
    ap.add_argument("--rows", help="subset, e.g. W1,W2 (default: all)")
    ap.add_argument("--groups", help="subset, e.g. 3,117 (default: all)")
    ap.add_argument("--base", help="run dir (default log/llc_counter_smoke/<id>)")
    ap.add_argument("--run-id")
    ap.add_argument("--bdf", default=BDF)
    ap.add_argument("--clear-s", type=float, default=60.0)
    ap.add_argument("--wait-max-s", type=float, default=0.0)
    ap.add_argument("--no-repeat", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--bw-dry-run", action="store_true")
    return ap.parse_args(argv)


def main(argv=None):
    a = parse_args(argv)
    probs = P.validate()
    if probs:
        raise SystemExit("smoke_plan tables are inconsistent:\n  " +
                         "\n  ".join(probs))
    if a.tier == 2 and not a.force_tier2:
        raise SystemExit("tier 2 is NOT RUN (amendment A9):\n  " +
                         P.AMENDMENTS[-1])
    rows = a.rows.split(",") if a.rows else None
    groups = [int(x) for x in a.groups.split(",")] if a.groups else None
    table = P.ROWS if a.tier == 1 else P.TIER2_ROWS
    for r in rows or ():
        if r not in table:
            raise SystemExit("unknown row %s" % r)
    for g in groups or ():
        if g not in P.GROUPS:
            raise SystemExit("unknown group %d" % g)
    plan = P.cells(a.tier, rows, groups)
    run_id = a.run_id or datetime.datetime.now(
        datetime.timezone.utc).strftime("%Y%m%d_%H%M")
    base = pathlib.Path(a.base) if a.base else LOGROOT / run_id

    if a.dry_run:
        print("# llc_counter_smoke dry run: %d cells -> %s" % (len(plan), base))
        for r, g in plan:
            print(" ".join(P.cell_argv(BW_RUN, a.bdf, r, g,
                                       str(base / "smoke.csv"))))
        if a.bw_dry_run:
            bad = 0
            for r in dict.fromkeys(x for x, _ in plan):
                argv = P.cell_argv(BW_RUN, a.bdf, r, plan[0][1], "/dev/null")
                p = subprocess.run(argv[:-2] + ["--dry-run"],
                                   capture_output=True, text=True)
                keep = [ln.strip() for ln in p.stdout.splitlines()
                        if re.match(r"\s*(case|working set|setup|device|host|"
                                    r"target|window|\[dry-run\])", ln)]
                print("## %s rc=%d\n   %s" % (r, p.returncode, "\n   ".join(keep)))
                if p.returncode != 0:
                    bad += 1
                    print(p.stderr.strip())
            return 1 if bad else 0
        return 0

    if os.geteuid() != 0:
        raise SystemExit("needs root: sudo python3 %s" % " ".join(sys.argv))
    os.chdir(REPO)
    base.mkdir(parents=True, exist_ok=True)
    sfd, rfd, lock_last = take_locks(run_id)
    wait_clear(a.clear_s, a.wait_max_s)

    from prefetch_msr import PrefetchBracket
    man = dict(run_id=run_id, base=str(base), argv=sys.argv, tier=a.tier,
               hostname=socket.gethostname(), start_utc=utcnow(),
               boot_id=pathlib.Path("/proc/sys/kernel/random/boot_id")
               .read_text().strip(),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"],
                                      capture_output=True, text=True)
               .stdout.strip(),
               git_status=subprocess.run(
                   ["git", "status", "--porcelain", "--", "src/bandwidth",
                    "include/bandwidth", "include/platform",
                    "python/experiments/llc_counter_smoke"],
                   capture_output=True, text=True).stdout.splitlines(),
               bw_run_md5=md5(BW_RUN), ds_sha256=sha256(DS),
               plan_sha256=sha256(PLAN), amendments=list(P.AMENDMENTS),
               rows=[dict(id=r, name=P.ALL_ROWS[r].name,
                          argv=P.cell_argv(BW_RUN, a.bdf, r, 0, "<csv>")[3:-6])
                     for r in dict.fromkeys(x for x, _ in plan)],
               groups=[dict(id=g, name=P.group_name(g),
                            slots=[s.name for s in P.slots_of(g)])
                       for g in dict.fromkeys(g for _, g in plan)],
               cells_planned=len(plan), rig_lock_last_line=lock_last)

    # A second invocation on the same base (a resume) must not erase the first
    # one's record of the machine state it found: keep it as manifest.<k>.json.
    old = base / "manifest.json"
    if old.exists():
        k = 1
        while (base / ("manifest.%d.json" % k)).exists():
            k += 1
        old.rename(base / ("manifest.%d.json" % k))
        man["previous_manifest"] = "manifest.%d.json" % k

    def save():
        (base / "manifest.json").write_text(json.dumps(man, indent=1) + "\n")

    def _term(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, _term)

    pf = PrefetchBracket()
    saved = pf.read_all()
    man["msr_1a4_before_run"] = pf.summary()
    if any(v & 0x0F for v in saved.values()):
        save()
        raise SystemExit("REFUSED: MSR 0x1a4 has a classic prefetcher bit set "
                         "on some cpu (%s) -- a killed run leaked 0x2f.  "
                         "Restore this host's 0x20 first." % pf.summary())
    man["msr_620_before_run"] = {"cpu0": rdmsr(0, "0x620"),
                                 "cpu32": rdmsr(32, "0x620")}
    need = P.hugepages_needed(dict.fromkeys(x for x, _ in plan))
    hp_found = {n: hp_get(n) for n in need}
    cmd_found = pci_command(a.bdf)
    man.update(hugepages=dict(as_found=hp_found, need=need),
               pci_command_before=("0x%04x" % cmd_found) if cmd_found is not None
               else None)
    save()
    need_dev = any(P.ALL_ROWS[r].kind == "device" for r, _ in plan)
    stop = None
    try:
        pf.arm()
        man["msr_1a4_armed"] = sorted({"0x%x" % (v | 0x2F)
                                       for v in saved.values()})
        for n, k in need.items():
            if k and hp_found[n] < k:
                hp_set(n, k)
        man["hugepages"]["set"] = {n: hp_get(n) for n in need}
        man["hugepages"]["free"] = {n: hp_get(n, "free_hugepages") for n in need}
        for n, k in need.items():
            if man["hugepages"]["free"][n] < k - 16:
                raise Stop("node %d has %d free 2 MiB pages, need %d" %
                           (n, man["hugepages"]["free"][n], k - 16))
        if need_dev:
            set_pci_command(a.bdf, (cmd_found or 0) | 0x6)
            man["pci_command_armed"] = "0x%04x" % pci_command(a.bdf)
            if not dev_ready(a.bdf):
                raise Stop("device not ready (scripts/dev_ready.py)")
            rc, full, txt = pw_probe(a.bdf)
            man.update(tgen_pw_probe_rc=rc, tgen_pw_probe_full64=full,
                       tgen_pw_probe_out=txt.splitlines())
            save()
            if rc != 0 or not full:
                raise Stop("G0: tgen_pw_probe rc=%d full64=%s -- a partial "
                           "mask or an old image" % (rc, full))
        save()
        done = ledger_done(base)
        todo = [(r, g, 1) for r, g in plan]
        print("[run] %d cells (%d already done) -> %s" %
              (len(todo), len(done), base), flush=True)
        run_list(base, a.bdf, todo, man, save, done)
        if not a.no_repeat:
            s = R.reduce(base)
            rep = [(d["row"], d["group"], k) for d in s["repeat"]
                   for k in P.REPEATS]
            man["repeat_cells"] = s["repeat"]
            man["repeat_truncated"] = s["repeat_truncated"]
            save()
            print("[run] %d repeat cells" % len(rep), flush=True)
            run_list(base, a.bdf, rep, man, save, done)
    except Stop as e:
        stop = str(e)
        print("[STOP] " + stop, flush=True)
    except KeyboardInterrupt:
        stop = "interrupted"
        print("[STOP] interrupted", flush=True)
    finally:
        man["stopped"] = stop
        if need_dev:
            try:
                rc, full, txt = pw_probe(a.bdf)
                man.update(tgen_pw_probe_after_rc=rc,
                           tgen_pw_probe_after_full64=full)
            except Exception as e:           # noqa: BLE001 - record, go on
                man["tgen_pw_probe_after_err"] = str(e)
        pf.restore()
        man["msr_1a4_restore_bad"] = {str(k): v for k, v in pf.verify().items()}
        man["msr_1a4_after_run"] = sorted({"0x%x" % v for v in (
            int.from_bytes(os.pread(fd, 8, 0x1A4), "little")
            for fd in pf.fds.values())})
        for n, k in hp_found.items():
            try:
                hp_set(n, k)
            except OSError as e:
                man.setdefault("hugepages_restore_err", {})[n] = str(e)
        man["hugepages"]["restored"] = {n: hp_get(n) for n in hp_found}
        if cmd_found is not None and need_dev:
            set_pci_command(a.bdf, cmd_found)
        man["pci_command_after"] = "0x%04x" % (pci_command(a.bdf) or 0)
        man["msr_620_after_run"] = {"cpu0": rdmsr(0, "0x620"),
                                    "cpu32": rdmsr(32, "0x620")}
        man["end_utc"] = utcnow()
        save()
        os.close(rfd)
        os.close(sfd)
    s = R.reduce(base)
    man["summary"] = {k: s[k] for k in ("cells", "gated", "void", "judged",
                                        "counts")}
    save()
    print(json.dumps(man["summary"], indent=1))
    return 1 if stop else 0


if __name__ == "__main__":
    sys.exit(main())
