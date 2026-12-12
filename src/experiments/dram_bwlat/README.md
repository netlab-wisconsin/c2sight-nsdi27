# `dram_bwlat`

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

When one memory controller's verified read bandwidth rises, how much latency
does a cold read pay — and does the same probe still slow down when the
bandwidth goes to a **different** controller?

Four requester paths (`IntraC`, `InterC`, `InterD`, `InterCD`) × two IMC
relations (`same`, `different`) × a common absolute bandwidth ladder. Both arms
draw their pressure from **one** common home-CHA set with **one** uniform
weight template and one worker sharding; the only thing that moves between them
is which controller the pressure targets. That is the whole reason this
experiment is separate from
[`../cha_imc_bottleneck/`](../cha_imc_bottleneck/README.md), which deliberately
concentrates pressure on a single home CHA to answer a different question. A
common CHA set of size 1 is **refused** here, not run.

## How to run it

```bash
make dram_bwlat_probe
./bin/dram_bwlat_probe --selftest                     # no root, no FPGA
./bin/dram_bwlat_probe --dry-run --out-dir /tmp/dbw   # option table + manifest

# Phase 0, the construction smoke. Read its gates before spending the machine.
sudo python3 python/experiments/dram_bwlat/run_dram_bwlat.py --phase 0

# Phase 1 (per-controller ceilings) and Phase 2 (the ladder) are one invocation.
sudo python3 python/experiments/dram_bwlat/run_dram_bwlat.py --phase 2
python3 python/experiments/dram_bwlat/reduce_dram_bwlat.py --run log/dram_bwlat/<run_id>
```

The Python runner owns the rig lock, the tenant wait, the MSR 0x1a4 bracket and
the BAR enable; the C probe owns the matrix, the gates and the CSV. Driving the
probe by hand is fine for a one-off, but then the rig discipline is yours.

### The files

| file | holds |
|---|---|
| `db_plan.{h,c}` | PURE: the vocabulary, the common CHA set, the common ladder, the gates, the frozen CSV schema, the cell order. `tests/unit/db_plan_test.c` links this file and nothing else. |
| `db_pool.{h,c}` | the uniform pool: one arena per home socket, three line lists laid out **round-robin** over C so every contiguous slice is exactly uniform. |
| `db_dev.{h,c}` | the serialized device `RdCurr` probe on TGEN port 1, its BSTAT witness, its no-allocation oracle and its cleanup ladder. |
| `dram_bwlat_probe.c` | the runner: phases, the five-window cell, the metrics, the row. |

`gd_map`, `gd_press`, `gd_probe` and `gd_pmon` are **linked** from
`../cha_imc_bottleneck/`, not copied — see this directory's `module.mk` for the
reason on each line.

## Known blind spots

1. **Pressure is a home-local host actor.** It loads the home CHA → M2M → iMC →
   DRAM segment. The experiment therefore measures memory-side sensitivity; it
   does not load the probe's own ingress, so it says nothing about what happens
   when the CXL link or the UPI link is itself busy.
2. **The paced mechanism cannot reach the last 6 % of the bandwidth axis.** The
   unpaced ceiling on a 16-CHA set is ~32 GB/s and the token bucket tops out at
   ~30.3 GB/s no matter the worker count (16 and 24 measured identically). The
   region between them is exactly where the latency rises fivefold, and it is
   sampled only by the Phase-1 unpaced calibration point.
3. **The pacing token size is a first-order term near saturation.** At 8 lines
   the pacer could not reach the top rung at all; at 32 it reached 30.26 GB/s
   for +117 ns; at 64 it reached the same bandwidth for +173 ns. 32 is frozen
   for the whole ladder, and a curve drawn at a different token is a different
   curve.
4. **The per-op witnesses are ambient-limited on a shared machine.** The probe
   issues ~10 M ops/s (host) or ~25 k ops/s (device); other users' traffic on
   the same CHA set ran at a median 0.14 M and a peak 10.3 M lookups/s. An
   ambient bracket on each side of the cell removes the mean, and when what is
   left would still swamp the ratio the cell records `witness_blind = 1` and the
   ratios are not judged. The path is then proven by the latency floor alone.
5. **GDIR lookup and DRAM service share one path.** A cold read pays both, so
   the curve's height is not a directory-lookup latency.
6. **One (M, D) pair.** On this rig CHA 0–15 reach imc boxes {0, 2} and CHA
   16–31 reach {4, 6}, so a (M, D) pair must come from one half and C is that
   half. Other controllers, channels and ranks need replication.
7. **The host and device estimators are different frames.** A TSC-timed core
   load and an FPGA-timed `RdCurr` quantised to 2.5 ns are not comparable as
   absolute latencies. Compare panels on where the knee falls.
8. **`RdCurr` only.** The device arm is a non-allocating read; nothing here
   extrapolates to `RdShared` or `RdOwn`.
