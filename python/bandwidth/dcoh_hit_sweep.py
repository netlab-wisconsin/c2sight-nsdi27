#!/usr/bin/env python3
"""
dcoh_hit_sweep.py - device-cache (DCOH host cache) HIT bandwidth.

The open-loop bandwidth sweep in bw_sweep.py answers "how fast can the device
stream host memory it has never seen".  This one answers the complementary
question Cohet [arXiv 2511.23011] reports as "HMC hit": how fast can the device
re-read lines it already holds, i.e. what is the service rate when the host
coherence path is out of the loop entirely.

Method, and where it follows / diverges from Cohet
--------------------------------------------------
Cohet's method (their SS V-C-1): configure the LSU to issue a large number of
requests until the bandwidth converges; they observe convergence past 512
requests (32 KB) and report at 2048 requests (128 KB), averaged over 1000 tests.
HMC hits are created "by repeating address sequences".

We follow that shape, with three additions Cohet does not have:

  1. A NEGATIVE CONTROL.  `nc` (RdCurr) never allocates in the DCOH, so it must
     stay flat across the whole window ladder.  If `shared`/`owned` rise at
     small windows while `nc` does not, the rise is device caching and not some
     window-dependent artefact of the harness.

  2. A DRAM WITNESS.  iMC CAS reads per op.  A real device-cache hit never
     reaches a memory controller, so CAS/op must collapse to ~0 inside the
     capacity and return to ~1 outside it.  This is host-side, independent
     evidence that Cohet's device-side counter cannot give.

  3. A RAMP DECOMPOSITION (phase B).  Our generator has no address-wrap mode,
     so one pass over a small window is one TGEN task, and every task pays a
     pipeline fill before it reaches its steady rate.  That inflates the
     apparent per-op cost by ramp/(times x interval) - ~5% at 1024 ops/task.
     Holding total ops fixed and varying the task split gives

         hw_seconds(ntasks) = ntasks * ramp + total_ops * interval

     a straight line whose SLOPE is the per-task ramp and whose INTERCEPT/ops is
     the ramp-free service interval.  Reporting 1/interval separates the device
     from the instrument, which a single converged number cannot do.

Frames: the headline is the HARDWARE frame (`complete_mops`, FPGA 400 MHz cycle
counter, engine-busy only).  Small windows mean small tasks mean a large host
requeue gap, so the WALL-frame GiB/s is depressed by the instrument; `duty`
records how much.  Never quote the wall number for an in-cache window.

Usage:
  sudo python3 python/bandwidth/dcoh_hit_sweep.py --out-dir log/bw_dcoh_hit
"""

import argparse
import csv
import os
import subprocess
import sys
import time

KiB = 1024
MiB = 1024 * 1024
LINE = 64

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
BW_RUN = os.path.join(REPO, "bin", "bw_run")

# The allocation is always 2 MiB of hugetlb: one PA-contiguous chunk, so the
# generator walks a single linear run and the task list does not fragment.
# Only the WINDOW varies - that is the working set the device revisits.
ALLOC_BYTES = 2 * MiB

# Ladder brackets the ~128 KiB DCOH host-cache capacity established in
# doc/opened_issues/dcoh_allocation_rate_and_eviction.md.  32 KiB is Cohet's
# stated convergence point and 128 KiB is their reporting point, so both of
# their configuration points are on our ladder by construction.
WINDOWS = [32 * KiB, 64 * KiB, 96 * KiB, 128 * KiB, 160 * KiB, 192 * KiB,
           256 * KiB, 384 * KiB, 512 * KiB, 1 * MiB, 2 * MiB]

# 'nc' last in the tuple order but present at every point: it is the control.
HINTS = ["shared", "owned", "nc"]

# Ramp decomposition points: well inside capacity, at capacity, well outside.
RAMP_WINDOWS = [64 * KiB, 128 * KiB, 2 * MiB]
RAMP_SPLITS = [1, 2, 4, 8]      # tasks per pass

TARGET_OPS = 16_000_000
MAX_LOOPS = 65536


def human(n):
    if n % MiB == 0:
        return f"{n // MiB}M"
    if n % KiB == 0:
        return f"{n // KiB}K"
    return str(n)


def loops_for(window_bytes):
    lines = window_bytes // LINE
    return max(2, min(MAX_LOOPS, -(-TARGET_OPS // lines)))


def run_cell(args, case, hint, window, *, max_times=0, imc=False, axi=False,
             extra_notes=""):
    lines = window // LINE
    argv = [
        "sudo", "-n", BW_RUN,
        "--bdf", args.bdf,
        "--actor", "device", "--dir", "rd",
        "--hint", hint,
        "--target", f"dram:{args.node}",
        "--ws-bytes", str(ALLOC_BYTES),
        "--window-bytes", str(window),
        "--hp", "2M",
        "--loops", str(loops_for(window)),
        "--setup", "cold",
        "--chain", "queued",
        "--case", case,
        "--csv", args.csv,
    ]
    # 0 means "no split"; bw_run's default 262144 already exceeds any window
    # here, so an explicit value is only needed for the ramp phase.
    if max_times:
        argv += ["--max-times", str(max_times)]
    if imc:
        argv += ["--imc"]
    if axi:
        argv += ["--axi-sample"]
    if extra_notes:
        argv += ["--notes", extra_notes]

    # The `cold` setup issues a DCOH Flush-Host, which fails transiently at a
    # few percent; a failed setup aborts the cell before it writes a row.
    # Retry rather than lose the point - the flush is idempotent.
    t0 = time.time()
    for attempt in range(3):
        p = subprocess.run(argv, capture_output=True, text=True)
        if p.returncode == 0:
            break
        if "bw_setup_state(cold) failed" not in (p.stdout + p.stderr):
            break
        time.sleep(0.2)
    dt = time.time() - t0
    ok = (p.returncode == 0)
    if not ok:
        sys.stderr.write(f"[fail rc={p.returncode}] {case} {hint} "
                         f"win={human(window)}\n{p.stdout[-1500:]}\n{p.stderr[-800:]}\n")
    print(f"  {'ok ' if ok else 'FAIL'}{'*' if attempt else ' '} {case:<30} "
          f"hint={hint:<6} win={human(window):>5} lines={lines:<5} "
          f"split={max_times or lines:<6} {dt:5.2f}s", flush=True)
    return ok


def enable_bar(bdf):
    """A PCIe reset clears COMMAND back to 0, which silently zeroes every later
    cell.  Arm it once at the start."""
    subprocess.run(["sudo", "-n", "setpci", "-s", bdf, "COMMAND=0x006"], check=False)


def summarize(csv_path, out_path):
    rows = []
    with open(csv_path, newline="") as f:
        for r in csv.DictReader(f):
            rows.append(r)

    def note(r, key, cast=float, default=None):
        for kv in (r.get("notes") or "").split(";"):
            if kv.startswith(key + "="):
                try:
                    return cast(kv.split("=", 1)[1])
                except ValueError:
                    return default
        return default

    lines_out = []
    lines_out.append("# DCOH hit-bandwidth sweep — summary\n")
    lines_out.append(f"Source CSV: `{os.path.relpath(csv_path, REPO)}`\n")

    # --- phase A table: median-of-reps hw-frame Mops/s per (hint, window) ---
    lat = {}
    for r in rows:
        if not r["case"].startswith("dcoh_hit.ladder"):
            continue
        key = (r["hint"], int(r["working_set_bytes"]))
        lat.setdefault(key, []).append(
            (float(r["complete_mops"]), note(r, "duty", float, 0.0),
             note(r, "imc_cas_rd", float), float(r["completed_ops"])))

    # LEAST-PERTURBED estimators, not medians.  Ambient load and the occasional
    # slow DCOH flush can only ever make a rate LOWER and a CAS count HIGHER,
    # so the best of the reps is the estimate closest to the truth - the same
    # argument as the min-of-4 used for the serialized latency knee.
    def best_rate(xs):
        return max(xs) if xs else float("nan")

    def best_count(xs):
        return min(xs) if xs else float("nan")

    lines_out.append("\n## Phase A — window ladder "
                     "(hardware frame, best of reps — see estimator note)\n")
    lines_out.append("| window | " + " | ".join(f"{h} Mops/s" for h in HINTS) +
                     " | " + " | ".join(f"{h} duty" for h in HINTS) + " |")
    lines_out.append("|---" * (1 + 2 * len(HINTS)) + "|")
    for w in WINDOWS:
        cells, duties = [], []
        for h in HINTS:
            v = lat.get((h, w), [])
            cells.append(f"{best_rate([x[0] for x in v]):.1f}" if v else "—")
            duties.append(f"{best_rate([x[1] for x in v]):.3f}" if v else "—")
        lines_out.append(f"| {human(w)} | " + " | ".join(cells) + " | " +
                         " | ".join(duties) + " |")

    # --- CAS/op witness ---
    lines_out.append("\n## Phase A — iMC CAS reads per device op (DRAM witness)\n")
    lines_out.append("RAW counts (no idle subtraction), so these carry an ambient "
                     "floor; best-of-reps = min, which minimises it.\n")
    lines_out.append("| window | " + " | ".join(HINTS) + " |")
    lines_out.append("|---" * (1 + len(HINTS)) + "|")
    for w in WINDOWS:
        cells = []
        for h in HINTS:
            v = [x for x in lat.get((h, w), []) if x[2] is not None and x[3] > 0]
            cells.append(f"{best_count([x[2] / x[3] for x in v]):.4f}" if v else "—")
        lines_out.append(f"| {human(w)} | " + " | ".join(cells) + " |")

    # --- phase B: linear fit hw_seconds = ntasks*ramp + ops*interval ---
    lines_out.append("\n## Phase B — ramp decomposition\n")
    lines_out.append("Fit `hw_seconds = ntasks*ramp + ops*interval` over the task "
                     "splits.  `1/interval` is the ramp-free service rate; "
                     "`ramp` is the per-task pipeline fill the instrument adds.\n")
    lines_out.append("| window | hint | n | ramp ns/task | interval ns/op | "
                     "ramp-free Mops/s | raw Mops/s | inflation |")
    lines_out.append("|---|---|---|---|---|---|---|---|")
    for w in RAMP_WINDOWS:
        for h in HINTS:
            # One point per task-split: the FASTEST rep.  A rep that hit a slow
            # DCOH flush is pure additive noise on hw_seconds and would bend
            # the fitted line, and it can only ever be slow, never fast.
            bysplit = {}
            for r in rows:
                if not r["case"].startswith("dcoh_hit.ramp"):
                    continue
                if r["hint"] != h or int(r["working_set_bytes"]) != w:
                    continue
                nt = note(r, "ntasks", int)
                hw = note(r, "hw_s", float)
                ops = float(r["completed_ops"])
                if not (nt and hw and ops):
                    continue
                prev = bysplit.get(nt)
                if prev is None or hw < prev[2]:
                    bysplit[nt] = (nt, ops, hw)
            pts = sorted(bysplit.values())
            if len(pts) < 3:
                continue
            # ordinary least squares on hw = a*ntasks + b*ops
            sxx = sum(p[0] * p[0] for p in pts)
            sxy = sum(p[0] * p[1] for p in pts)
            syy = sum(p[1] * p[1] for p in pts)
            sxz = sum(p[0] * p[2] for p in pts)
            syz = sum(p[1] * p[2] for p in pts)
            den = sxx * syy - sxy * sxy
            if abs(den) < 1e-30:
                continue
            a = (sxz * syy - syz * sxy) / den          # s per task
            b = (syz * sxx - sxz * sxy) / den          # s per op
            raw = max(1e-6 * p[1] / p[2] for p in pts)
            free = 1e-6 / b if b > 0 else float("nan")
            lines_out.append(
                f"| {human(w)} | {h} | {len(pts)} | {a*1e9:.0f} | {b*1e9:.3f} | "
                f"{free:.1f} | {raw:.1f} | {(free/raw - 1)*100:+.1f}% |"
                if b > 0 else
                f"| {human(w)} | {h} | {len(pts)} | {a*1e9:.0f} | (neg) | — | {raw:.1f} | — |")

    # --- AXI backpressure ---
    axi_rows = [r for r in rows if r["case"].startswith("dcoh_hit.axi")]
    if axi_rows:
        lines_out.append("\n## Phase C — AXI duty (is the CXL IP backpressuring?)\n")
        lines_out.append("| window | hint | ar_valid | ar_stall | r_valid | samples |")
        lines_out.append("|---|---|---|---|---|---|")
        for r in axi_rows:
            lines_out.append(
                f"| {human(int(r['working_set_bytes']))} | {r['hint']} | "
                f"{note(r,'axi_ar_valid',float,0):.3f} | "
                f"{note(r,'axi_ar_stall',float,0):.3f} | "
                f"{note(r,'axi_r_valid',float,0):.3f} | "
                f"{note(r,'axi_samples',int,0)} |")

    text = "\n".join(lines_out) + "\n"
    with open(out_path, "w") as f:
        f.write(text)
    print("\n" + text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--node", type=int, default=1,
                    help="host DRAM NUMA node to target (default 1 = device socket)")
    ap.add_argument("--out-dir", default="log/bw_dcoh_hit")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--summary-only", action="store_true",
                    help="re-render summary.md from an existing bw.csv")
    args = ap.parse_args()

    args.out_dir = os.path.join(REPO, args.out_dir) \
        if not os.path.isabs(args.out_dir) else args.out_dir
    os.makedirs(args.out_dir, exist_ok=True)
    args.csv = os.path.join(args.out_dir, "bw.csv")

    if args.summary_only:
        summarize(args.csv, os.path.join(args.out_dir, "summary.md"))
        return 0

    if not os.path.exists(BW_RUN):
        sys.stderr.write(f"missing {BW_RUN} — run `make bw_run`\n")
        return 2
    if os.path.exists(args.csv):
        os.rename(args.csv, args.csv + ".bak")

    enable_bar(args.bdf)
    t0 = time.time()
    fails = 0

    # ---- Phase A: window ladder ------------------------------------------
    # Reps outermost and the hint order alternated per rep, so a slow drift in
    # ambient load cannot be mistaken for a hint effect.
    print("[phase A] window ladder")
    for rep in range(args.reps):
        hints = HINTS if rep % 2 == 0 else list(reversed(HINTS))
        for w in WINDOWS:
            for h in hints:
                ok = run_cell(args, "dcoh_hit.ladder", h, w, imc=True,
                              extra_notes=f"rep={rep}")
                fails += (not ok)

    # ---- Phase B: ramp decomposition -------------------------------------
    print("\n[phase B] ramp decomposition")
    for rep in range(args.reps):
        for w in RAMP_WINDOWS:
            lines = w // LINE
            for h in HINTS:
                for s in RAMP_SPLITS:
                    mt = max(1, lines // s)
                    ok = run_cell(args, "dcoh_hit.ramp", h, w, max_times=mt,
                                  extra_notes=f"rep={rep};split={s}")
                    fails += (not ok)

    # ---- Phase C: AXI backpressure at the headline points -----------------
    # The AXI sampler and the iMC reader both poll; keep them in separate runs.
    print("\n[phase C] AXI duty")
    for w in (64 * KiB, 2 * MiB):
        for h in HINTS:
            ok = run_cell(args, "dcoh_hit.axi", h, w, axi=True)
            fails += (not ok)

    print(f"\n[done] {time.time() - t0:.1f}s, {fails} failed cells -> {args.csv}")
    summarize(args.csv, os.path.join(args.out_dir, "summary.md"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
