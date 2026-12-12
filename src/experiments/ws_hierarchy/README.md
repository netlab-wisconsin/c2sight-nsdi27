# `ws_hierarchy` — latency and bandwidth against working-set size, per requester

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

When a requester's working set grows, which level of the hierarchy serves a
hot re-read, what does that level cost in **unloaded latency**, and what is
the **most bandwidth** it can deliver? Four requester × target pairs, all
without a holder: `IntraC` (one S0 core → node-0 DRAM), `InterC` (one S0
core → node-1 DRAM), `InterD` (the device → node-1 DRAM over CXL.cache),
`InterC/D` (the device → node-0 DRAM). The result is the paper's §4 opener:
a two-panel figure, latency left, bandwidth right, one x axis.

Four arms. Only the first needs a binary from this directory:

| arm | requester | instrument |
|---|---|---|
| `host_lat` | one pinned S0 core | `bin/ws_lat_probe`: a single-cycle random pointer ring (Sattolo) of exactly `ws` bytes, timed in 16 brackets of 1M dependent hops, iMC read-CAS witness per rep |
| `device_lat` | the device, one AXI port | `bin/bw_run --actor device --serialize --hint shared`: one outstanding request, so ops per second is the reciprocal of latency |
| `host_bw` | all 32 physical cores of S0 | `bin/bw_run --actor host --threads 32`, with `--share-window` (every thread walks the whole window) up to the LLC capacity and private per-thread slices beyond it |
| `device_bw` | the device, two AXI ports | the frozen `dualport_rerun` F3 ladder, reused unchanged |

## How to run it

Needs root (hugetlb, `/dev/cpu/*/msr`, perf uncore); the device arm also
needs the FPGA and an idle rig.

```bash
make bw_run ws_lat_probe

# no hardware: the ladder, the labels, the option table
./bin/ws_lat_probe --dry-run --target dram_s1 --out-dir /tmp/wsl_dry

# one arm by hand (IntraC, 3 reps, the default 24-rung ladder)
sudo ./bin/ws_lat_probe --target dram_s0 --out-dir log/ws_hierarchy/<ts>/host_lat_dram_s0

# the whole experiment: host_lat -> host_bw -> device_lat, 0x1a4 bracketed
sudo python3 python/experiments/ws_hierarchy/run_ws_hierarchy.py
sudo python3 python/experiments/ws_hierarchy/run_ws_hierarchy.py --arms host_lat,host_bw   # host only
```

The runner reads MSR 0x1a4 on every cpu, records it, writes `0x2f`, and
restores each cpu's own value at the end (also on Ctrl-C). It refuses to
start while another `*_probe` / `bw_run` / `coh_runner` is running.

## Known blind spots

Copied from the design spec §10; the figure caption copies from here.

1. **The two panels have different requester counts.** Latency is one core
   (a serial chase can only be one requester); bandwidth is 32 cores. They
   share x (per-requester working set) and the level, not the concurrency.
2. **The device chase is sequential.** The generator has no random address
   mode, so `device_lat` is "serialized sequential reads" while `host_lat` is
   a random chase. Neither the DCOH nor the host prefetches for device
   requests; a witness of ~1 past the HMC edge is the proof that every op
   left the device.
3. **`host_bw` changes mode at the LLC edge.** ≤ 64M the 32 cores share one
   copy; ≥ 96M each core streams its own. The 64M rung is a mixed point.
4. **In share mode the LLC level is "on-die", not only the LLC array.** A
   line another core touched moments ago may be forwarded from that core's
   L2 instead of read from the LLC. Both are on-die and both leave the
   witness at ~0.
5. **The host DRAM tail is a scan-resistance mixture** (witness < 1). Quote
   those points as "hot re-read settles at", never as DRAM bandwidth.
6. **The device hit plateau is a generator lower bound** (two ports, one
   request per cycle each) — inherited from `ws_residency`.
7. **The capacity edges are documented geometry**, drawn as guides. What is
   measured is where the rate / latency changes.
8. **Two time frames.** Host TSC vs the FPGA's 400 MHz clock (2.5 ns
   quantum). Side by side, never subtracted.
9. **Below the HMC capacity the device's first pass is a miss pass.** Loops
   are set so it is < 1 % of the ops, not 0.
10. **The private-slice rungs above 128M need a bigger hugetlb pool.** 256M
    and 512M take 8 / 16 GiB per node (32 private copies); the runner's pool
    gate skips them on the default 2848-page pool, so raise `nr_hugepages` to
    8192 for those two rungs and put it back afterwards.
11. **Serialized device latency includes each task's start-up.** The
    smallest window is one 64-op task; `ntasks` and `duty` bound the share.
12. **`InterC` inside the resident range is only a name.** The data is in
    S0's own caches and node-1 DRAM is never read there; coinciding with
    `IntraC` is construction, not a finding.
