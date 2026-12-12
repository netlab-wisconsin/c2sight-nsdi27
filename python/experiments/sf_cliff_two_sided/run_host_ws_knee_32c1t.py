#!/usr/bin/env python3
"""Run the unpaced 32-core/1-thread host working-set campaign.

The probe owns a complete ladder.  This driver owns only campaign-level
locking, the fixed schema-3 ladder, the smoke subset, and reduction.
"""
import argparse
import csv
import fcntl
import hashlib
import json
import os
import subprocess
import sys
import time
import shutil
import signal
from pathlib import Path
from datetime import datetime, timezone
from run_host_ws_knee_paced import tenants, chown_tree

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
PROBE = os.path.join(REPO, "bin", "host_ws_knee_probe")
PLOT = os.path.join(HERE, "plot_host_ws_knee.py")
LOCK = os.path.join(REPO, "log", "gdir_bw_lat", ".rig.lock")
LADDER = ("1M,1.25M,1.5M,1.75M,2M,2.25M,2.5M,2.75M,3M,3.25M,"
          "3.5M,3.75M,4M,4.5M,5M,6M,8M")
SMOKE = "1M,4M,8M"


def write_json(path, data):
    tmp = str(path) + ".tmp"
    Path(tmp).write_text(json.dumps(data, indent=2) + "\n")
    os.replace(tmp, path)


def msr(cpu, reg, value=None):
    fd = os.open("/dev/cpu/%d/msr" % cpu, os.O_RDWR if value is not None else os.O_RDONLY)
    try:
        if value is not None:
            os.pwrite(fd, int(value).to_bytes(8, "little"), reg)
        return int.from_bytes(os.pread(fd, 8, reg), "little")
    finally:
        os.close(fd)


def state_snapshot():
    cpus = sorted(int(p.name[3:]) for p in Path("/sys/devices/system/cpu").glob("cpu[0-9]*")
                  if not (p / "online").exists() or (p / "online").read_text().strip() == "1")
    return {"prefetch": {str(c): msr(c, 0x1a4) for c in cpus},
            "uncore": {str(c): msr(c, 0x620) for c in (0, 32)},
            "hugepages": {str(p): p.read_text().strip() for p in
                Path("/sys/devices/system/node").glob("node*/hugepages/hugepages-2048kB/nr_hugepages")}}


def restore_state(before):
    for name, reg in (("prefetch", 0x1a4), ("uncore", 0x620)):
        for cpu, value in before[name].items():
            if msr(int(cpu), reg) != value:
                msr(int(cpu), reg, value)
    for filename, value in before["hugepages"].items():
        p = Path(filename)
        if p.read_text().strip() != value:
            p.write_text(value + "\n")
    return state_snapshot()


def provenance(root):
    dest = Path(root) / "provenance"
    dest.mkdir()
    paths = ["src/experiments/sf_cliff_two_sided", "python/experiments/sf_cliff_two_sided",
             "tests/unit/hwk_walk_test.c", "tests/unit/test_hwk_walk.py",
             "doc/specs/2026-09-12-host-ws-32c1t-unpaced-ds.zh.md"]
    patch = subprocess.check_output(["git", "diff", "--binary", "--", *paths], cwd=REPO)
    (dest / "source.patch").write_bytes(patch)
    hashes = {}
    for rel in paths:
        src = Path(REPO) / rel
        files = sorted(src.rglob("*")) if src.is_dir() else [src]
        for f in files:
            if not f.is_file() or "__pycache__" in f.parts: continue
            name = f.relative_to(REPO)
            target = dest / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(f, target)
            hashes[str(name)] = hashlib.sha256(f.read_bytes()).hexdigest()
    binary = Path(PROBE).read_bytes()
    (dest / "host_ws_knee_probe").write_bytes(binary)
    return {"git_sha": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=REPO, text=True).strip(),
            "source_patch_sha256": hashlib.sha256(patch).hexdigest(), "source_sha256": hashes,
            "binary_sha256": hashlib.sha256(binary).hexdigest(),
            "boot_id": Path("/proc/sys/kernel/random/boot_id").read_text().strip()}


def run_logged(cmd, root):
    with open(Path(root) / "console.log", "a") as f:
        p = subprocess.Popen(cmd, cwd=REPO, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True)
        try:
            for line in p.stdout:
                print(line, end="", flush=True)
                f.write(line)
                f.flush()
            return p.wait()
        finally:
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
                p.wait(timeout=30)


def split_witness(main_dir, root):
    with open(Path(main_dir) / "result.csv") as f:
        reader = csv.DictReader(f)
        columns, rows = reader.fieldnames, list(reader)
    witness = [dict(r, arm=r["arm"].removesuffix("_cha"))
               for r in rows if r["arm"].endswith("_cha")]
    if not witness: return
    dest = Path(root) / "cha_witness"
    dest.mkdir(exist_ok=True)
    with open(dest / "result.csv", "w") as f:
        w = csv.DictWriter(f, fieldnames=columns)
        w.writeheader()
        w.writerows(witness)
    m = json.loads((Path(main_dir) / "manifest.json").read_text())
    ws = sorted({int(r["host_ws_bytes"]) for r in witness if r["arm"] == "co"})
    m.update(derived_from=str(Path(main_dir) / "result.csv"), cha_pmon=True,
             reps=len({r["rep"] for r in witness}),
             host_ws_start_bytes=min(ws), host_ws_end_bytes=max(ws),
             host_ws_list_resolved=",".join(str(w) for w in ws),
             arm_transform="strip _cha suffix; raw snapshots stay under main/raw")
    write_json(dest / "manifest.json", m)


def probe_argv(a, out_dir, ws, reps, cha=False):
    out = [PROBE, "--bdf", a.bdf, "--host-socket", "1", "--host-node", "1",
           "--host-threads-per-core", "1", "--host-ws-list", ws,
           "--host-max-ws-per-core", "8M", "--host-rate-gib-s", "-1",
           "--host-prefetch", "off", "--host-page", "4k",
           "--host-page-seed", str(a.host_page_seed), "--reps", str(reps),
           "--out-dir", out_dir]
    if cha:
        out.append("--cha-pmon")
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--stamp", default=None)
    ap.add_argument("--host-page-seed", type=int, default=1)
    ap.add_argument("--smoke", action="store_true",
                    help="run W=1,4,8 MiB once; otherwise run the 17-point main pass")
    ap.add_argument("--cha-pass", action="store_true",
                    help="run the six-point CHA witness pass after the main pass")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()
    ws, reps = (SMOKE, 1) if a.smoke else (LADDER, 5)
    stamp = a.stamp or time.strftime("%Y%m%d_%H%M%S")
    root = os.path.join(REPO, "log", "sf_cliff_two_sided",
                        "%s_32c1t_unpaced" % stamp)
    main_dir = os.path.join(root, "main")
    cmds = [probe_argv(a, main_dir, ws, reps)]
    if a.cha_pass and not a.smoke:
        cmds[0].append("--cha-witness-pass")
    if a.dry_run:
        print("[dry-run] 32 physical cores x 1 thread, unpaced")
        print("[dry-run] %d W points: %s" % (len(ws.split(",")), ws))
        for cmd in cmds:
            print("[dry-run] " + " ".join(cmd))
        return 0
    if os.geteuid() != 0:
        raise SystemExit("REFUSED: this campaign needs root for MSR/MMIO/pagemap")
    if not os.path.exists(PROBE):
        raise SystemExit("REFUSED: build bin/host_ws_knee_probe first")
    os.makedirs(os.path.dirname(LOCK), exist_ok=True)
    fd = os.open(LOCK, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o664)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise SystemExit("REFUSED: rig lock is held: %s" % LOCK)
    before = None
    campaign = {}
    try:
        busy = tenants()
        if busy:
            raise RuntimeError("rig is in use: " + repr(busy))
        os.makedirs(root, exist_ok=False)
        os.write(fd, (datetime.now(timezone.utc).isoformat() +
                     " host_ws_knee_32c1t pid=%d\n" % os.getpid()).encode())
        os.sched_setaffinity(0, {0})
        campaign = {"schema_version": 3, "spec":
                    "doc/specs/2026-09-12-host-ws-32c1t-unpaced-ds.zh.md",
                    "started_utc": datetime.now(timezone.utc).isoformat(),
                    "argv": sys.argv, "ladder": ws.split(","), "commands": cmds,
                    "controller_cpu": 0, "rig_tenants": busy, "rc": None,
                    "provenance": provenance(root)}
        before = state_snapshot()
        campaign["state_before"] = before
        write_json(Path(root) / "campaign.json", campaign)
        ready = subprocess.run([sys.executable, str(Path(REPO) / "scripts/dev_ready.py")],
                               capture_output=True, text=True)
        campaign["device_ready"] = {"rc": ready.returncode, "stdout": ready.stdout, "stderr": ready.stderr}
        if ready.returncode:
            raise RuntimeError("device readiness check failed: " + ready.stdout + ready.stderr)
        for cmd in cmds:
            rc = run_logged(cmd, root)
            if rc:
                campaign["rc"] = rc
                break
        else:
            campaign["rc"] = 0
            split_witness(main_dir, root)
            # Reproduce the capture exactly even after this dirty workspace
            # changes again. Probe manifest links back to the campaign copy.
            mp = Path(main_dir) / "manifest.json"
            manifest = json.loads(mp.read_text())
            manifest.update(campaign_provenance="../campaign.json", controller_cpu=0,
                            binary_sha256=campaign["provenance"]["binary_sha256"])
            write_json(mp, manifest)
            subprocess.run([sys.executable, PLOT, "--csv",
                            os.path.join(main_dir, "result.csv"), "--manifest",
                            os.path.join(main_dir, "manifest.json")], check=False)
        return campaign["rc"]
    except BaseException as exc:
        campaign.update(rc=2, error=repr(exc))
        raise
    finally:
        if before is not None:
            campaign["state_after_probe"] = state_snapshot()
            campaign["state_restored"] = restore_state(before)
            campaign["restore_ok"] = campaign["state_restored"] == before
        if campaign and Path(root).exists():
            campaign["finished_utc"] = datetime.now(timezone.utc).isoformat()
            write_json(Path(root) / "campaign.json", campaign)
            chown_tree(root)
        os.close(fd)


if __name__ == "__main__":
    raise SystemExit(main())
