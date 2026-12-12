# dualport_rerun — the 800 Mops/s rerun

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**Which of this project's device bandwidth numbers were the DEVICE, and which
were the GENERATOR?**

One TGEN AXI port saturates a one-request-per-PLD-cycle interface at ~398
Mops/s. Every device bandwidth plateau this project published before
2026-08-13 sat at or below that, so none of them could see past it. The second
port raises the ceiling to ~800 Mops/s
(`dualport_issue_rate.md`),
which makes the question live again on every corner.

The unit of measurement here is a **pair**: the same corner at `--ports 1` and
`--ports 2`, differing in nothing else. The verdict is the ratio.

- ratio ≈ 2 → the old number was the generator; the real limit is higher.
- ratio ≈ 1 with `ar_stall` high on both ports → a shared resource behind the
  ports (this is what the DCOH allocation clamp looks like).
- ratio ≈ 1 with `ar_stall` = 0 → a drain limit downstream of the ports.

Phases E1–E7 come from
`dualport_800mops_rerun_plan.md`
§3.

## How to run it

```bash
# 0. THE GATE. Nothing below means anything until this passes.
sudo scripts/dualport_rerun_gate.sh

# 1..N. One phase at a time; each pins MSR 0x620 itself and restores it.
sudo python3 python/experiments/dualport_rerun/dualport_sweep.py --phase E1,E2
sudo python3 python/experiments/dualport_rerun/dualport_sweep.py --phase E3
sudo python3 python/experiments/dualport_rerun/dualport_sweep.py --phase E4,E5
sudo python3 python/experiments/dualport_rerun/dualport_sweep.py --phase E7

# E6 touches the device's own HDM. Run the per-hint smoke ladder FIRST.
sudo scripts/hdm_device_smoke.sh
sudo python3 python/experiments/dualport_rerun/dualport_sweep.py \
     --phase E6 --allow-device-hdm

# offline, no root, no hardware
python3 python/experiments/dualport_rerun/dualport_sweep.py --selftest
python3 python/experiments/dualport_rerun/dualport_sweep.py --phase all --dry-run
```

Output goes to `log/dualport_rerun/<phase>_<timestamp>/`: `dualport.csv` (the
bw_run rows), `report.txt` (the pair table), `pairs.json`, `raw/<cell>.log`,
`run_manifest.json`.

## Known blind spots

- **The two-port ceiling is still a GENERATOR ceiling.** At 2 × 400 Mops/s
  `ar_stall` is zero on both ports, so the CXL IP never pushed back. 50.5 GB/s
  is ~79 % of CXL ×16 Gen5 raw, which bounds how far above it the truth can be
  — but "cannot be far above" is not a measurement. A ratio of 2 means "not the
  device"; it never means "this is the device's limit".

- **The uncore pin is load-bearing and it is a HOST state, not a device one.**
  Unpinned, the same binary reads x1.00 with 56 % stall on both ports, stably.
  The sweeper pins MSR 0x620 = 0x1717 and restores 0x817, but it cannot detect
  another process changing it mid-run. `bstat_p*_ar_stall_frac` on an `nc` row
  is the per-row tell; a nonzero value there means the row is about the host.

- **`ar_stall` is only a ruler on `nc`.** RdCurr at one AR per cycle is the AXI
  handshake maximum, so a healthy `nc` row stalls 0 by construction. An
  allocating hint stalls ~82 % on a perfectly healthy row — the DCOH allocator
  is meant to be the limiter there. Do not read a stall fraction as a fault
  outside the `nc` ruler.

- **E3's duty is structurally low and that is not a defect.** A window ladder
  walks a few KiB per pass, so the host requeue gap dwarfs the device time and
  wall-frame duty falls to ~0.05 at the small end. `complete_mops` (hardware
  frame, engine-busy cycles only) is the number; `equiv_gibs` on those rows is
  a wall-frame figure and means nothing. Same reason `plot_bw.py` draws the
  window-bend family hardware-frame only.

- **The pair is a rate comparison, not a placement comparison.** Both arms walk
  the identical lines, but a source setup (`host_llc_split`, `dcoh_warm`) is
  re-established per cell and a clean-L3 placement decays with exposure. E7's
  `src_placed_frac` and per-row CAS witness are what say whether the two arms
  of a pair really saw the same source; a pair whose two arms differ in
  placement is not a port measurement.

- **No CLST trace is possible on a two-port row.** The RTL refuses a two-port
  start while the unified trace is running, because the ring accepts one beat
  per cycle and two engines are two beat sources. So per-op latency
  distributions exist for the single-port arm only, and `bw_run` refuses the
  combination rather than letting every cell come back REFUSED.

- **Device Bias is not covered.** `--device-bias` has never been exercised on
  hardware on this platform at all; `bw_run` refuses it together with
  `--ports 2` so that a first Device-Bias measurement is not also a first
  two-port one. Every row here is **Host Bias**.

- **The `max` over repeats is a choice.** The pair table reports the fastest
  clean repeat per arm, because interference on this rig is one-sided —
  ambient traffic and a cold clock can only slow a run down. Every repeat is in
  `dualport.csv`, so the spread is auditable; if a corner's repeats disagree by
  more than a few percent, the max is hiding something and the CSV is where to
  look.
