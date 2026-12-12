# sf_cliff_two_sided — the host and the device pushing on each other

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Executes `doc/specs/2026-08-13-sf-cliff-two-sided-pressure-experiment-plan.md`.

## 1. What question does this answer?

**Do the host and the CXL device compete for the same coherence-tracking
capacity?** Goal 3 of `doc/project_goals.md` asks whether CXL.cache gives the
device extra useful cache or just spends a finite host-side budget. That is a
two-sided question, so it gets two reciprocal experiments:

| | who pushes | who is measured | tool |
|---|---|---|---|
| **A** | the device: TGEN active-set pressure over host DRAM | the host's private-cache residency ladder | `bin/sf_cliff_probe --mode hmc-pressure` (C, `src/experiments/host_directory/`) |
| **B** | the host: all 32 physical cores of the device's socket, hot in their own L2s | the device's CXL.cache bandwidth and serialized latency | `dev_victim_sweep.py` (here) |

The two directions have very different leverage, and saying so up front is part
of reading the results. The device can hold at most **4096** host-memory lines
(2 slices × 512 sets × 4 ways, IP User Guide p14) — **0.4 %** of the ~1 Mi
lines 32 host cores can hold — so **A is under-powered by construction** and a
null there is close to arithmetic. **B is not**: the host side is the big one,
and B's x axis crosses the device's own 256 KiB capacity edge, so it measures
the device exactly where host-caused back-invalidation would have to show.

## Historical campaign references

`doc/closed_issues/sf_cliff_two_sided/README.md`.

The 32-core, one-thread-per-core unpaced host-WS variant has its own
results record and
design spec.

Neighbouring results this one leans on and must stay consistent with:

- `doc/opened_issues/host_sf_capacity.md`
  — the host-only ladder: 32 cores cannot overflow the local SF at all, and the
  only per-core knee is the 2 MiB L2.
- `doc/closed_issues/sf_rsf_shared_structure.md`
  — the Remote SF does not share a capacity pool with the local SF.

## 3. How do I run it?

Preconditions, in this order, stopping at the first failure:

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006     # a PCIe reset clears this
ps -ef | grep -E 'bw_run|coh_runner|cacheline_state_latency|tgen_|sf_cliff'
make tests && make check
sudo ./bin/tgen_bstat_smoke
sudo ./bin/tgen_pressure_smoke
sudo python3 scripts/dev_ready.py 0000:bd:00.1
```

Experiment A — one process owns both the host ladder and the pressure window:

```bash
OUT=log/sf_cliff_two_sided/$(date +%Y%m%d_%H%M%S)
FPS=1M,1536K,1792K,1920K,1984K,2M,2112K,2304K,2560K,3M,4M

sudo bin/sf_cliff_probe --socket 1 --node 1 --cpus 32-63 --page 2M \
  --footprints $FPS --victims-per-core 256 --reps 9 --label base32 \
  --out-dir $OUT/A_host_only_32                        # the device-free baseline

sudo bin/sf_cliff_probe --socket 1 --node 1 --cpus 45 --page 2M \
  --footprints $FPS --victims-per-core 256 --reps 9 --label onecore \
  --out-dir $OUT/A_host_only_1                         # the L2-vs-SF control

sudo bin/sf_cliff_probe --mode hmc-pressure --socket 1 --node 1 --cpus 32-63 \
  --page 2M --footprints $FPS --victims-per-core 256 --reps 9 \
  --device-arms rd_shared:256K,rd_shared:4M,rd_owned:4M,rd_nc:4M \
  --device-alloc 67108864 --warmup-ms 400 --label dev_pressure \
  --out-dir $OUT/A_dev_pressure
```

Experiment B:

```bash
sudo python3 python/experiments/sf_cliff_two_sided/dev_victim_sweep.py \
  --reps 2 --out-dir $OUT/B_dev_victim
```

Figures — **as a normal user, not `sudo`** (matplotlib is a `--user` install,
so a root run ends in `ModuleNotFoundError`):

```bash
python3 python/experiments/sf_cliff_two_sided/plot_fig1_sf_cliff.py  $OUT
python3 python/experiments/sf_cliff_two_sided/plot_fig2_dev_victim.py $OUT/B_dev_victim
```

Both sweepers self-test with no hardware and no root:

```bash
python3 python/experiments/sf_cliff_two_sided/dev_victim_sweep.py --selftest
```

For the schema-3 32c1t variant, the driver holds the rig lock, pins the
controller to socket 0, and restores the hardware state it found on entry:

```bash
make host_ws_knee_probe
sudo python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_32c1t.py --smoke
sudo python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_32c1t.py --cha-pass
# Use the campaign directory printed by the driver; run analysis as your user.
python3 python/experiments/sf_cliff_two_sided/report_host_ws_knee_32c1t.py "$OUT"
python3 python/experiments/sf_cliff_two_sided/plot_host_ws_knee.py \
  --csv "$OUT/main/result.csv" --manifest "$OUT/main/manifest.json"
python3 python/experiments/sf_cliff_two_sided/sf_pair_occupancy.py "$OUT/main" \
  --max-ws 8388608
```

The 17-point main pass uses five repetitions; `--cha-pass` appends a
six-point, three-repetition CHA pass in the same probe process and allocation.
The original CSV preserves `*_cha` arm names; `cha_witness/result.csv` is a
derived subset with those suffixes stripped. The report keeps serialized and
concurrent cell counters separate and uses measured-window host/H2D rates.
The four-panel plot has a supplementary `device_latency_modes.png/pdf`.

## 4. Known blind spots

For the 32c1t variant, host load BW includes cache hits and is not DRAM BW.
H2D/op is a witness proxy, not a direct HMC miss counter. A corrected exact-prefix
walker reads and counts every 64 B line once; historical host rates used a
different, incorrect counting/coverage rule and cannot serve as matched-load
controls. See the variant's spec for this audit and its measurement gates.

1. **Neither experiment targets snoop-filter SETS.** Both sides use ordinary
   contiguous buffers, so the pressure is spread over every set rather than
   aimed at the sets the victim occupies. A null here does not exclude targeted
   same-set interference — that needs a PA→CHA→set map this rig does not have.
2. **Latency cannot separate an SF back-invalidation from an L2 capacity
   eviction.** Only the core-count control can, which is why the one-core arm
   is not optional in A.
3. **A device stream is three kinds of pressure at once** — request rate, host
   LLC occupancy (a device eviction lands in the host LLC of the device's own
   socket), and SF tracking. The `rd_nc` arm separates the
   first from the other two, because `RdCurr` never allocates and so never
   takes an SF entry. It does **not** separate LLC occupancy from SF tracking.
4. **Experiment A's ceiling is 4096 device-held lines.** No configuration of
   this device can put more than that into the host's tracking structures, so
   the experiment can only ever bound the effect at ~0.4 % of host capacity.
   Read a null as "bounded below the instrument's resolution", never as "no
   mechanism exists".
5. **Experiment B's absolute rates below ~256 KiB carry a requeue artifact.**
   One pass over a 128 KiB window is ~330 ns of engine work against a ~10 µs
   host requeue, so `duty` is low and the wall-frame rate is not a memory rate.
   The **ratio** co/solo is the instrument there; both arms carry the same
   artifact and it divides out. Absolute Mops/s below the edge is an
   engine-busy-frame number and is labelled as one.
6. **Experiment A's phases are ordered `base → co → recov`, not interleaved.**
   Cells warm up over their first few reps, so the ordering leaves a monotone
   trend that the base/recov bracket removes only to first order. `--drop-reps`
   in the plot script exists for this and its value is printed on the figure;
   the residual `recov − base` is reported per cell so the reader can see how
   much detrending was needed.
7. **B's host antagonist is hot, not cold.** It measures private-cache and
   snoop-filter pressure, deliberately not memory-bandwidth pressure. The iMC
   side of the question is `bw_contention.py` pair C1, and it is a different
   experiment with a different answer.
