# host_queueing — host TOR residency under CXL device pressure

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

At matched host achieved bandwidth, does a full-issue CXL device stream
(`hint=nc`, every op to DRAM) increase the **host** mean TOR residency
(`TOR_OCCUPANCY.IA / TOR_INSERTS.IA`, uncore cycles per request)? The matrix is
host_target × device_target ∈ {dram:0, dram:1}², host socket 1, thread ladder
1..32, so each of the four target combinations gets its own answer.

**Milestone 1 (plan §11):** the TORQ witness only — host TOR residency
inflation at matched bandwidth. **Version 2 (plan §3.2/§3.4 + §3.1 optional):**
the localization instruments — iMC RPQ/WPQ occupancy+inserts (`--imc-queue`),
worker-core pending/stall counters (`--core-pmon`), and the home-side
RRQ/IPQ/WBQ group (`--pmon-group 6`, `torq_remote`). v2 runs 2026-08-14/15 in
`log/host_queueing_v2_20260814_225535/` and `log/host_queueing_rrq_20260814_233432/`.

## How to run it

```bash
make coh_runner                # or plain make; bin/bw_run carries the torq group
sudo python3 python/experiments/host_queueing/host_device_queueing.py --dry-run
sudo python3 python/experiments/host_queueing/host_device_queueing.py
python3 python/experiments/host_queueing/analyze_host_device_queueing.py \
    --csv log/host_queueing_<ts>/host_device_queueing_raw.csv \
    --manifest log/host_queueing_<ts>/manifest.json \
    --out-dir log/host_queueing_<ts>/analysis
```

The sweeper runs 3 arms per cell — `host_solo`, `device_solo`,
`host_with_device` — with the `BW_PMON_TORQ` group (IA/IO occupancy+inserts) on
the foreground, WORK−IDLE net, **16 reps per cell** (the plots take the MEAN
over reps; the per-rep rows stay in the raw CSV). The device background is
sized to outlive `WARMUP_S` + the foreground's work *and* matched idle window,
is never killed mid-task, and each co arm records its `overlap_fraction` in the
manifest (rows < 0.98 are excluded from the main conclusions). It pins the
uncore clock (MSR 0x620) around the sweep and records the before/after ratios.

## Known blind spots

- **No localization.** The plan's version 2 (iMC RPQ/WPQ, core-side stalls,
  M2M/directory) is not collected; a TOR-IA inflation here cannot yet be
  attributed to iMC queues vs CHA/coherence/mesh vs core backpressure.
- **Device traffic identity.** Verified on 2026-08-14 (sanity run): device
  CXL.cache traffic lands in TOR as **PRQ_NON_IOSF** (umask 0x20), not the
  PCIe-IOSF `IO` queue (0x04) — `TOR_INSERTS.IO` counts none of it while
  `TOR_OCCUPANCY.IO` counts all of it. The torq group's inserts slot uses
  0x20 and the §8.1 checks pass: host-only → IA>0, PRQ_NON_IOSF=0;
  device-only → PRQ_NON_IOSF=1.00/op.
- **Occupancy is socket-summed** over both sockets' CHAs, not the single home
  CHA of the stream; fine for a spread stream, coarse for localization.
- **Host prefetchers are on** (the plan's prefetcher-off first pass is not yet
  implemented), so the demand-read request shape includes prefetch traffic.
- **The IDLE window subtracts the device's indirect effect on host counters**
  only through the same-ambient logic — the idle window has no host requests,
  so IA nets are not diluted, but the subtraction assumes stationarity.
