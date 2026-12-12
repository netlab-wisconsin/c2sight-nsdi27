# device_bw_ceiling

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

**This directory holds no C.** The actor is `bin/bw_run --actor device`
(`src/bandwidth/`); the campaign and its analysis are the two Python programs
in `python/experiments/device_bw_ceiling/`. The README lives here anyway,
because `src/experiments/<name>/README.md` is where this repo looks for an
experiment's four answers.

## What question does this answer

How much CXL.cache bandwidth can the device push at **host memory** in each
direction, and **which layer stops it**. Four sub-questions, one per arm of the
matrix:

1. **Read.** At the read ceiling, how full is the CXL link? If the link is
   essentially full, the interface and the link cap together and a faster
   traffic generator buys nothing. If the link has room, the ceiling is ours.
2. **Write, two ports.** Is the two-port write ceiling the AXI interface
   (~51.2 GB/s) or something inside the CXL IP's write path?
3. **Allocating hints.** `RdShared`, `RdOwn`, `RdOwnNoData` each allocate in
   the DCOH. Where does each one's replace clamp sit?
4. **Both directions at once.** One engine reading and one writing: does either
   direction cost the other anything?

The instruments that separate the layers are two, and they are independent:

| witness | reads | says |
|---|---|---|
| per-port BSTAT `stall_frac` | inside the device, from the RTL's own counters | `~0` at a ceiling = the generator ran out of issue slots. `>0.05` = something downstream refused. |
| `uncore_cxlcm` TxC/RxC flit counters | the host's CXL link layer | `link_util ~ 1` = the link is full. Well under 1 at a ceiling = the limit is above the link. |

## How to run it

```bash
make bw_run                       # the actor
make check                        # the gate (includes this campaign's schema test)

# the whole campaign: 222 cells, ~20 min
sudo python3 python/experiments/device_bw_ceiling/run_device_bw_ceiling.py

# one row, one rep -- the construction smoke
sudo python3 python/experiments/device_bw_ceiling/run_device_bw_ceiling.py \
     --rows s1dram --reps 1 --label pilot

python3 python/experiments/device_bw_ceiling/run_device_bw_ceiling.py --dry-run
python3 python/experiments/device_bw_ceiling/run_device_bw_ceiling.py --selftest
python3 python/experiments/device_bw_ceiling/reduce_device_bw_ceiling.py \
     --run log/device_bw_ceiling/<id>
```

The runner takes the **shared** rig lock (`log/gdir_bw_lat/.rig.lock`), waits
for a clear `ps`, enables the BAR, clears the uncore freeze bit (MSR 0x2ff0),
takes an idle link baseline, then walks the matrix. It records MSR 0x1a4 and
never writes it — this is a device-only campaign and the host prefetchers are
irrelevant to it.

**Do not compile while it runs.** A `make` perturbs the cell in flight and can
touch the BAR.

## Known blind spots

1. **An op whose ceiling is at the interface can only be reported as a lower
   bound.** When every paced rung is served, the ladder never saturated and the
   number is `kind=bound`, not a ceiling. `link_util` is the only thing that
   narrows it further, and only outside the 0.85–0.93 band; inside that band
   the instrument genuinely cannot say.
2. **`F_link` is theoretical.** 926.7 M flit/s from 68 B flits at 32 GT/s x16
   with 128b/130b, not corrected for SKP ordered sets or link-layer control
   flits (both under ~1 %). It is a denominator, not a measurement, which is
   why `G_LINK_SANE` allows `link_util` up to 1.02.
3. **The mixed row measures interference, not a two-direction total.** The
   generator issues one request per port per PLD cycle and the direction is a
   property of the task, so read+write can never exceed 51.2 GB/s here however
   independent the IP's two paths are. The IP itself claims 2 reads + 2 writes
   per cycle; this campaign cannot test that.
4. **The mixed row's batch barrier.** A batch retires only when BOTH engines
   finish their half, so a port that ends early idles and its per-port rate
   falls with `stall_frac` still 0. A shortfall is only called interference
   when the stall fraction is up too. Never read a mixed per-port rate without
   its stall fraction.
5. **DRAM sources only.** No HDM row, and no host-cache-resident source; those
   live in `c2c_bandwidth.md`.
6. **No latency and no device-side occupancy.** `bw_run` reports neither
   `rd_inflight` per op nor a per-op latency here. Queueing questions go to
   `device_bw_lat_probe`.
7. **The CM box counts every flit the host port sees**, not only this
   campaign's. The idle baseline in `manifest.json` (measured ~2e3 flits/s) is
   the evidence for the assumption; there is no second witness during a cell.
8. **The perf window is not the hardware window.** perf brackets the whole
   process (~5.3 s) around a ~3.0 s stream, so `link_util` divides by `hw_s`.
   On a cell whose stream died early that difference is no longer negligible,
   which is what `G_SHORT` marks.
9. **A write's "completion" is the B response to the generator**, not data
   landing in DRAM. No iMC counter runs in this campaign.
