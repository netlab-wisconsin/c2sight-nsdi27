#!/usr/bin/env python3
"""Host-only saturation rerun with bounded media captures. See the tap DS."""
import argparse
import csv
import datetime
import hashlib
import itertools
import json
import mmap
import os
from pathlib import Path
import random
import shutil
import signal
import struct
import subprocess
import sys
import time

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "python"))
from experiments.hdm_host_bias_saturation import run_hb_saturation as rig
from experiments.hdm_host_bias_saturation import hb_plan as plan
from lib.prefetch_msr import PrefetchBracket


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--phase", choices=["smoke", "main", "twins", "samples", "baseline", "idle"], required=True)
    ap.add_argument("--readers", default="7,8,16")
    ap.add_argument("--states", default="I,E,M")
    ap.add_argument("--offsets", default="524288")
    ap.add_argument("--tap-lines", type=int, default=1)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--rounds", type=int, default=50)
    ap.add_argument("--warmup-ms", type=int, default=3000)
    ap.add_argument("--out-dir")
    a = ap.parse_args()
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d_%H%M%S")
    out = Path(a.out_dir or REPO / "log/hdm_host_bias_saturation" / ("tap_" + stamp + "_" + a.phase)).resolve()
    if not out.is_relative_to((REPO / "log").resolve()):
        ap.error("output must be below log/")
    if os.geteuid():
        ap.error("needs root")
    rig.take_rig_lock(str(out))
    tenants = rig.tenants()
    tenants += [s for s in rig.sh(["ps", "-eo", "pid,comm"]).stdout.splitlines()
                if s.split()[-1:] == ["hb_tap_probe"]]
    if tenants:
        raise RuntimeError("active rig tenants: " + str(tenants))
    out.mkdir(parents=True, exist_ok=False)
    ready = rig.sh([sys.executable, "scripts/dev_ready.py"], cwd=REPO)
    (out / "device_before.txt").write_text(ready.stdout + ready.stderr)
    if ready.returncode:
        raise RuntimeError("device not ready")
    if int(rig.sh(["setpci", "-s", rig.BDF, "COMMAND"]).stdout.strip(), 16) & 6 != 6:
        raise RuntimeError("BAR is not enabled")
    with open(f"/sys/bus/pci/devices/{rig.BDF}/resource2", "rb", buffering=0) as f:
        with mmap.mmap(f.fileno(), 4096, flags=mmap.MAP_SHARED, prot=mmap.PROT_READ) as mm:
            # TIMESTAMP_OFFSET in include/device/avmm.h.
            tag = struct.unpack_from("<Q", mm, 0x10)[0]
    binaries = {}
    for name in ["hb_tap_probe", "bw_run"]:
        src = REPO / "bin" / name
        binaries[name] = hashlib.sha256(src.read_bytes()).hexdigest()
        shutil.copy2(src, out / name)
    bracket = PrefetchBracket(arm_all=True)
    saved = bracket.read_all()
    meta = dict(argv=sys.argv, options=vars(a), git=rig.git_state(), topology=rig.topology(),
                uncore_before=rig.uncore_clock(), fpga_tag=hex(tag), binary_sha256=binaries,
                prefetch_as_found=saved, started=stamp, cells=[])
    def save():
        (out / "manifest.json").write_text(json.dumps(meta, indent=2) + "\n")
    def interrupted(signum, frame):
        raise KeyboardInterrupt(f"signal {signum}")
    signal.signal(signal.SIGTERM, interrupted)
    signal.signal(signal.SIGINT, interrupted)
    child = None
    save()
    print("RUN_DIR=" + str(out), flush=True)
    try:
        bracket.arm()
        counts = [int(n) for n in a.readers.split(",")]
        offsets = [int(n) for n in a.offsets.split(",")]
        summary = []
        for rep in range(1, a.reps + 1):
            cells = list(itertools.product(a.states.split(","), counts, offsets,
                         [False, True] if a.phase == "twins" else [False]))
            random.Random(908 + rep).shuffle(cells)
            for state, readers, offset, no_tap in cells:
                label = f"{state}.t{readers}.off{offset}.tap{int(not no_tap)}.p{rep}"
                cell_dir = out / label
                if a.phase == "baseline":
                    c = plan.cell("host", "HDM", "RS", state, threads=readers, cold=int(state == "I"))
                    cmd = plan.build_cmd(c, str(out / "baseline.csv"), rig.BDF,
                        binary=str(out / "bw_run"), rounds=a.rounds, warmup_ms=a.warmup_ms)
                else:
                    cmd = [str(out / "hb_tap_probe"), "--state", state, "--readers", str(readers),
                           "--rounds", str(a.rounds), "--warmup-ms", str(a.warmup_ms),
                           "--tap-lines", str(a.tap_lines),
                           "--tap-offset", str(offset), "--out-dir", str(cell_dir)]
                    if no_tap:
                        cmd.append("--no-tap")
                    if a.phase == "idle":
                        cmd.append("--idle-control")
                record = dict(label=label, argv=cmd, started=time.time())
                meta["cells"].append(record)
                save()
                print("START " + label, flush=True)
                with open(out / (label + ".log"), "w") as f:
                    child = subprocess.Popen(cmd, cwd=REPO, stdout=f, stderr=subprocess.STDOUT)
                    rc = child.wait(timeout=180)
                    child = None
                record.update(rc=rc, ended=time.time())
                save()
                if rc:
                    raise RuntimeError(f"cell failed: {label}, rc={rc}")
                if a.phase != "baseline":
                    cm = json.loads((cell_dir / "manifest.json").read_text())
                    if not cm.get("valid"):
                        raise RuntimeError("invalid manifest: " + label)
                    passes = list(csv.DictReader((cell_dir / "result.csv").open()))
                    if not no_tap and (len(passes) != a.rounds or any(p["valid"] != "1" for p in passes)):
                        raise RuntimeError("invalid pass count: " + label)
                    row = dict(label=label, state=state, readers=readers, offset=offset, rep=rep,
                               tap=int(not no_tap), active_bw_gb_s=cm["active_bw_gb_s"],
                               ar_stride=cm.get("ar_stride", ""))
                    for key in ["ar", "aw", "r", "b", "events", "cap_lost"]:
                        row[key + "_sum"] = sum(int(p[key]) for p in passes) if passes else ""
                    row["rounds"] = cm["rounds"]
                    row["captured_rounds"] = len(passes)
                    summary.append(row)
                    with (out / "summary.csv").open("w") as f:
                        w = csv.DictWriter(f, fieldnames=list(row))
                        w.writeheader()
                        w.writerows(summary)
                    print("DONE " + label + " " + json.dumps(row), flush=True)
                else:
                    print("DONE " + label, flush=True)
        meta["complete"] = True
    except BaseException as exc:
        meta["error"] = repr(exc)
        raise
    finally:
        if child is not None:
            child.terminate()
            try:
                child.wait(timeout=10)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait(timeout=5)
        bracket.restore()
        meta["prefetch_restore_mismatch"] = bracket.verify()
        meta["uncore_after"] = rig.uncore_clock()
        ready = rig.sh([sys.executable, "scripts/dev_ready.py"], cwd=REPO)
        (out / "device_after.txt").write_text(ready.stdout + ready.stderr)
        meta["device_ready_after"] = ready.returncode == 0
        save()
        print("RESTORED " + json.dumps(meta["prefetch_restore_mismatch"]), flush=True)


if __name__ == "__main__":
    main()
