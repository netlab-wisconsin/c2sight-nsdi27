# dualport_bw — is the TGEN's second AXI port real?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**Is the traffic generator's second AXI-MM port a real second request port, or is
it nominally dual while the hardware behind it accepts only one request per PLD
cycle in total?**

The question exists because every device bandwidth number this project has ever
published is *generator-limited, not device-limited*. The single-port `nc`
(RdCurr) plateau of ~398 Mops/s is 1.0008 PLD cycles per op — the AXI handshake
maximum with zero backpressure. One engine alone saturates a 1-request-per-cycle
interface, so no single-port measurement can see what is behind it. Starting the
second engine is the first chance this platform has had to look.

**A rate alone cannot answer it.** A flat dual-port aggregate is consistent with
four different mechanisms, and they have opposite design consequences:

| | signature |
|---|---|
| the ports share one issue slot | `sum(ar_fire)/cyc ≈ 1`, **both** ports stall heavily |
| both issue, the fabric drains one | `sum(ar_fire)/cyc ≈ 2` but `BAT_OPS_DONE` lags |
| port 0 was never configured | `p0 ar_valid ≈ 0` — a host bug, not a result |
| the second port is real | `sum(ar_fire)/cyc ≈ 2`, both stall fractions ≈ 0 |

So the program reads the verdict off the per-port BSTAT `ar_valid` / `ar_stall` /
`ar_fire` counters and reports which cell it landed in. `TGEN_DBG_AXI_CHAN`
cannot substitute: it is a live **port-1** host-poll snapshot whose bits are
independently 2FF-synced (fpga_spec §4.8), so it cannot answer a port-0 question
even in principle. BSTAT is the only instrument that can.

## How to run it

Needs root, the BAR armed, 2 MiB hugepages on the target node, and — this one is
not optional, see §4 — the uncore clock pinned.

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006          # PCIe reset/reprogram clears it
sudo modprobe msr
echo 256 | sudo tee /sys/devices/system/node/node1/hugepages/hugepages-2048kB/nr_hugepages

for c in 0 32; do sudo wrmsr -p $c 0x620 0x1717; done   # pin uncore to 2.3 GHz
sudo ./bin/dualport_bw --bdf 0000:bd:00.1 --node 1 --ws-bytes $((64*1024*1024)) --reps 5
for c in 0 32; do sudo wrmsr -p $c 0x620 0x817;  done   # RESTORE
```

Options: `--hint nc|shared|owned` (default `nc`), `--ws-bytes`, `--reps`,
`--node`, `--bdf`. Run `bin/tgen_bstat_smoke` first — it is the single-port
BSTAT gate and costs one second.

## Known blind spots

1. **The uncore clock decides the answer, and gets it wrong by 2.5x.** On an idle
   package this measures 318 Mops/s single-port with **14 % `ar_stall`**, and the
   dual-port arm reads a perfectly flat 318 with **56 % stall on both ports** —
   a textbook "nominally dual" signature that is entirely an artifact. Pinned, the
   same binary reads 398 / 790 with **zero stall**. This is the same known trap
   reaching the device side: a slow host uncore backpressures the CXL IP's AR
   channel, and the device honestly reports being refused. **`ar_stall > 0` on the
   `nc` ruler means the host was the limiter — the row is about the host, not the
   port.** The capped arms are immune (they never approach the limit), which is
   what makes them the tell.
2. **This does NOT measure the link or DCOH ceiling.** At 2 x 400 Mops/s both
   ports still fire with `ar_stall = 0`, so the fabric never pushed back. 50.5 GB/s
   is another *generator* ceiling, just 2x higher. The device-side limit is at or
   above it and remains unmeasured.
3. **No miss witness.** A device bandwidth number without
   `imc_cas_rd/op` beside it is under-determined. `nc`/RdCurr never allocates in
   the DCOH, so there is no hit regime to leave and the *ratio* is safe — but the
   absolute GB/s is not corroborated as DRAM traffic here.
4. **The walk is one 2 MiB physically-contiguous chunk.** The generator walks
   `base + i*stride` in PA space, so the walk cannot cross a chunk boundary; two
   huge pages are not guaranteed adjacent, so `--ws-bytes 64M` still measures
   2 MiB. That is 32768 ops ≈ 82 us, of which ~200 cycles are ramp and drain. The
   task-frame rate is exact; the bstat-frame rate reads low because `BAT_CYCLES`
   keeps advancing until the shutter lands.
5. **Only reads, only host-attached memory, only one hint at a time.** Writes,
   HDM targets and the allocating hints are unexplored here. `shared`/`owned`
   would be hidden behind the DCOH's ~127 Mops/s allocation clamp, which is why
   `nc` is the default and the only ruler the verdict logic is calibrated for.
6. **Even/odd interleave is not tested against a disjoint split.** The two ports
   walk interleaved lines of one region. Address-level contention between them is
   not ruled out by construction — though the observed `ar_stall = 0` and x1.98
   scaling leave it no room to matter here.
