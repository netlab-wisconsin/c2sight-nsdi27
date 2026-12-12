# device_admission — how much concurrency the device gets, who pays for it, and what a victim costs

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Two experiments share this name and this results owner. They are separate
questions with separate actors, and the CSV tells them apart with
`experiment=window` / `experiment=replacement`.

| experiment | question | actor |
|---|---|---|
| `window` | when the device is allowed more concurrency, does throughput keep rising? | `bin/bw_run --actor device` under the RTL window limiter |
| `replacement` | the same target batch into an empty vs a prefilled DCOH — does picking a victim cost anything? | `bin/device_admission_probe` |

The window limiter itself is RTL —
`fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/common/traffic_monitor/traffic_generator_window.sv`
— plus its L1 driver API in `include/device/traffic_generator.h`
(`tgen_window_probe` / `tgen_window_set` / `tgen_window_status`).

---

# A. `--experiment window`

## What question does this answer

**When the device is allowed more concurrency, does throughput keep rising, or
does the extra concurrency only turn into more outstanding requests, more host
tracking occupancy, and more waiting?**

Reviewer point 3 needs three things kept apart, and one number cannot do it:

| candidate | what would have to be true |
|---|---|
| the device was never given enough concurrency | throughput rises with the cap; at small caps the generator is blocked by the cap, and the IP is not refusing anything |
| something in the device IP is the limit | throughput flattens, the host's own queues do not grow with it, and the device side waits more |
| the host's coherence tracking is the limit | throughput flattens **and** host TOR entries / residency / PRQ rejects rise with the load |

So every cell carries all three at once: the achieved rate, the host CHA TOR
occupancy pair on the CXL.cache queue, and the device's own per-port AXI
valid / stall / fire counters.

**The trap this experiment exists to avoid**: a window cap HIDES IP stall. If
the limiter refuses to let the engine offer, the AXI VALID never goes up, and
the IP's backpressure reads zero — which looks exactly like "the device has no
bottleneck". Throughput, mean outstanding and window-blocked have to be read
together or not at all. That is why the RTL counts the address channel's
cycles into five exhaustive buckets whose sum is the cycle count.

## How to run it

```bash
make bw_run                                     # the actor

# no hardware, no root -- both must be green before a campaign
python3 python/experiments/device_admission/run_window.py --selftest
python3 python/experiments/device_admission/reduce_window.py --selftest
python3 python/experiments/device_admission/run_window.py --dry-run

# the RTL gate for the limiter (needs verilator 5.x, no Quartus)
fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/hardware_test_design/sim/traffic_generator/run_verilator.sh

# the campaign
sudo python3 python/experiments/device_admission/run_window.py \
     --axis offered --rows s1dram,s0dram --ws main --reps 5
python3 python/experiments/device_admission/reduce_window.py \
     --run log/device_admission/<run_id>
```

`--axis window` is the design spec's axis and needs a bitstream with the
limiter. On an image without it the runner **refuses** rather than running
unbounded cells under capped names; `--axis offered` is what the 2026-08-22
image can do.

The runner takes the shared rig lock (`log/gdir_bw_lat/.rig.lock`), waits for a
clear `ps`, enables the BAR, clears the uncore freeze bit (MSR 0x2ff0), records
MSR 0x1a4 and 0x620 without writing either, and then walks the matrix. **Do not
compile while it runs** — a `make` perturbs the cell in flight and can touch the
BAR.

## Known blind spots

1. **The window is an AXI outstanding cap, not a DCOH knob.** It bounds
   requests accepted on an address channel and not yet completed. One AXI
   request can become a demand plus an eviction downstream, so it is neither
   the IP's MSHR count nor the number of transactions on the CXL link.
2. **Configured N, mean O and max O are three different numbers.** At small N
   the limiter's next-cycle credit return costs a PLD cycle per request, and
   that bubble is part of the measured rate — not device latency.
3. **A zero IP stall does not mean there is no downstream bottleneck.** See the
   trap above. `window_blocked` is the counter that tells them apart, and it
   exists only on a bitstream with the limiter; on the offered axis it is a
   measured zero because there is no limiter to block anything.
4. **Host TOR occupancy counts entries in service, not a wait queue.** The
   `PRQ_NON_IOSF` pair also mixes evictions in with demand reads, and no opcode
   filter separates them (the admission-split record has the detail). Residency
   from it is not a demand-read latency.
5. **A small working set changes where the data comes from.** 64 KiB fits the
   DCOH host cache and 1 MiB fits the host LLC, so a curve at those sizes is
   not DRAM-served. Every cell carries an iMC reads-per-op witness and a
   `host_source` label; a curve without one may not be called a pure miss.
6. **The offered axis is not the window axis.** `--axis offered` caps requests
   presented per second; concurrency is the response, measured in panel (d).
   A figure from it is labelled by offered load and never as a window sweep.
7. **A small working set is a train of bursts, not a steady state.** One task
   walks one pass of the window, so a 64 KiB window is thousands of short tasks
   and the host cannot re-queue them fast enough to keep the device busy —
   measured duty 0.047 at 64 KiB against 0.998 at 1 GiB. Every quantity here is
   normalised by the **hardware frame** (engine busy time), which is both what
   throughput uses and where the occupancy numerators actually accrue, so the
   numbers are correct burst averages. What a low duty changes is what the cell
   *is*: the device gets a long idle after every short burst, so the DCOH and
   the host queues drain in between and the cell must not be read as a
   saturation point. `G_FRAME:burst_duty` marks those rows and
   `boundary_overhead_frac` carries the number. The fix is an actor that wraps
   a small active set inside ONE task (`pressure_wrap`); `bw_run` has no such
   mode today.
8. **Writes complete on B, which is not persistence.** GB/s here is 64 B user
   ops per second, not wire bytes and not bytes landed in DRAM.
9. **Multi-pass counters are not simultaneous.** Where a figure needs two
   counter groups they come from two runs of the same cell; differences across
   groups are not a per-request decomposition.

---

# B. `--experiment replacement`

The C in this directory (`device_admission_probe.c`, `da_addr.c`,
`da_metrics.c`) is this half.

## What question does this answer

**The same target lines, fetched twice. Once into an empty device cache, once
into one whose buckets are already full. Does the second one cost more?**

An allocating device miss is several things at once: a demand fetch on the CXL
link, an install into the DCOH host cache, and — if that bucket is full — the
choice and eviction of a victim. Changing `RdShared` to `RdCurr` changes all
three at the same time, plus the host's tracking of the line, so it cannot
isolate any one of them. This experiment holds the target addresses, the
opcode, the batch size, the two ports and the host source fixed, and changes
exactly one thing: whether the buckets those targets land in start empty or
start full.

Two arms over one target set `T`:

| regime | before the measured pass |
|---|---|
| `empty_fill` | the whole DCOH host cache is flushed; `T` fits, so no install needs a victim |
| `prefilled_replace` | flushed, then a disjoint prefill set `P` fills every target bucket to `W` ways; every install must evict |

`T` is spread evenly over all 1024 buckets (`B/1024` targets each, at most `W`);
`P` uses the same buckets with different tags. One separator PA bit is 0 for
every `T` line and 1 for every `P` line, so the two sets are disjoint by
construction and the disjointness check is a bit test, not a search. The two
AXI ports split on the highest bucket bit, so each engine owns half the
buckets and the per-bucket way budget is a per-port property.

## How to run it

The bucket map is an **input**. Take it from a verified `dcoh_geometry` run and
never extrapolate it onto a PA bit that run did not classify.

```bash
make device_admission_probe da_addr_test da_metrics_test

# the whole Path-2 (LS-homed) matrix: 3 ops x 3 batch sizes x 3 seeds x 5 blocks
sudo python3 python/experiments/device_admission/run_replacement.py --paths path2
# Path 4 (RS-homed) after Path 2 has been reviewed
sudo python3 python/experiments/device_admission/run_replacement.py --paths path4

# what the matrix would be, with no hardware touched
python3 python/experiments/device_admission/run_replacement.py --dry-run

# the destructive state witnesses (ds section 3 step 4): flushed target misses,
# prefill line hits, target still misses after the prefill
sudo python3 python/experiments/device_admission/run_replacement.py \
     --calibrate --batches 4096 --seeds 1 --reps 1

python3 python/experiments/device_admission/reduce_replacement.py \
        log/device_admission/<stamp> --out doc/writing/plots/_archive/path2/admission/data
python3 doc/writing/plots/_archive/path2/admission/plot_replacement.py
```

`--max-outstanding` is wired to the same limiter API as the window half: `0` is
unbounded and runs everywhere, a nonzero value needs the capability and is
refused with `REFUSED (G_VERSION)` on an image without it.

## Known blind spots

1. **A finite batch is not a steady state.** Every trial walks `T` exactly once
   and then stops. The whole-batch rate includes the start-up and drain of a
   few-microsecond batch; it is not the sustained capacity of an endless
   allocating stream, and it cannot be, because after one pass the cache is
   full and the state is gone.
2. **`B` fitting in total is not `B` fitting per bucket.** The construction
   holds only while the measured bucket map holds. A transient allocation from
   anything else on the link, or a map that differs from the artifact, breaks
   the "no replacement" claim for some buckets and reports nothing.
3. **The prefill changes the host too.** `P` is 4096 lines the host now tracks
   as device-held, and its eviction traffic is host traffic. The paired
   difference is therefore *not* pure device installation time; it is the cost
   of the whole difference between the two start states.
4. **A host SF eviction is not a device HMC eviction.** They are different
   structures and different events. `hmc_installs` / `hmc_evictions` stay empty
   in the CSV: no instrument on this bitstream counts them at the offered rate,
   and a host-side eviction counter may not stand in for them. R_EVICT is
   carried by the address construction plus the `--calibrate` state witnesses
   instead (ds section 11.3).
5. **The host PMON envelope is much wider than the batch.** A 4096-line pass is
   microseconds; two CHA snapshots around it are tens of microseconds. So
   `host_tor_mean_entries` — an entry *count*, which needs a known window
   length — is left NA with `gate_flags=host_frame_limited`, and the host story
   is carried by `host_tor_residency_ns` and `host_prq_inserts_per_op`, which
   are ratios and need no window length. Never divide the wide envelope's
   occupancy by the short device time.
6. **Only clean read-prefill.** `P` is installed with a read hint, so a victim
   is clean. Dirty write-back victims, device HDM and Device Bias are outside
   what any of these numbers can say.
7. **Every published row so far is unbounded.** `max_outstanding=0` and
   `gate_flags` carries `unbounded_window`. Whether a difference between the
   arms survives at a small window is a question for a run with the limiter
   bitstream loaded, not for this data.
