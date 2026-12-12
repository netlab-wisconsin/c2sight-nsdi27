# device_flush (python side) — the bulk DCOH flush walks

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Driver and figures for `bin/flush_walk_probe`.
The C probe owns one row end-to-end; these two scripts build its argv, merge the rows, and draw the run.

| script | what it does |
|---|---|
| `flush_walk_sweep.py` | runs `bin/flush_walk_probe` once per **row** (one `home` + one bulk-flush op), streams each child to `raw/<home>_<op>/run.log` and to stdout, merges every row's `result.csv` and `raw/samples.csv` into one `result.csv` / `samples.csv` at the run root, then calls the plotter |
| `plot_flush_walk.py` | draws `bar_flush_walk_<op>.png` (the ladder as bars, on the repo-wide fixed y scale), `line_flush_walk_<op>.png` (latency vs N with a least-squares **ns/line** slope per series — the serial-vs-pipelined figure), and `bar_flush_cross.png` (the cross-partition negative controls beside their empty walk) |

## 1. What question does this answer?

Two of the IP's three flush operations have never been measured here (IP UG §2.2.2.2, p18–19):

* **FH** — Flush Entire DCOH Host Cache (`awuser 0x5`), the 256 KiB / 4096-line host-memory partition;
* **FD** — Flush Entire DCOH Device Cache (`awuser 0x6`), the 64 KiB / 1024-line direct-mapped HDM cache.

Each row is a ladder: seed N lines in one device state, issue the **timed** bulk flush, then issue a second one whose latency is the empty-walk floor.
The slope in ns/line is the verdict — ~410 ns/line means the walk evicts serially (one host round trip per line), ~310 ns/line means the flush path *is* the capacity-eviction path, 10–30 ns/line means it pipelines.

Two of the five default rows are **cross-partition negative controls**: FH issued with only HDM$ lines resident, and FD issued with only host-cache lines resident.
Per p18–19 the two partitions are disjoint, so both must land exactly on the empty walk.
If either rises with N, no slope in the run means anything.

## 3. How to run it

Before anything: check `ps` for another TGEN user (the FPGA is a singleton — two drivers cost a power cycle), then `sudo python3 scripts/dev_ready.py`.

```bash
# the three real ladders only (no HDM-homed row, so no target_hdm anywhere)
sudo python3 python/experiments/device_flush/flush_walk_sweep.py \
    --bdf 0000:bd:00.1 --reps 16 --imc --rows s1:FH,s0:FH

# the full default set: 3 ladders + the 2 cross-partition controls
sudo python3 python/experiments/device_flush/flush_walk_sweep.py \
    --bdf 0000:bd:00.1 --reps 16 --imc --allow-device-hdm

# see the exact child argv without touching the device
python3 python/experiments/device_flush/flush_walk_sweep.py --dry-run
python3 python/experiments/device_flush/flush_walk_sweep.py --selftest   # no root, no FPGA

# re-draw an existing run (as a normal user: matplotlib is a --user install)
python3 python/experiments/device_flush/plot_flush_walk.py \
    log/device_flush_walk_20260810_120000 --xscale log
```

Output: `log/device_flush_walk_<YYYYmmdd_HHMMSS>/` with `result.csv`, `samples.csv`, `run_meta.json`, `raw/<home>_<op>/`, `plots/`.

Flags worth knowing:

| flag | why |
|---|---|
| `--rows` | `home:op` list; also accepts the flat `s1,FH,hdm,FD` form. Default `s1:FH,s0:FH,hdm:FD,hdm:FH,s1:FD` |
| `--allow-device-hdm` | required for any HDM-homed row. Seeding HDM lines puts device requests at HDM PAs, which need `target_hdm=1`; misdriving that bit wedges the DCOH MSHR until a power cycle. The probe refuses a second time on its own |
| `--occ-lines` | overrides the ladder. The default follows the **seeded** lines' home: `0,1,64,256,1024,2048,4096` for host memory, `0,1,64,256,512,1024` for HDM (the HDM$ is 1024 lines; above that occupancy is unreachable) |
| `--window-bytes` / `--page` | the walked window, default 2 MiB / `2M` pages. The allocation is not shrunk with it — below 2 MiB the allocator drops to 4 KiB pages and the PA scatters |
| `--imc` | adds the iMC CAS witness per cell (the `DirtyEvict` write burst) |
| `--ymax auto` (plotter) | drops the fixed repo-wide y scale. The plotter switches to auto by itself, with a stderr note, whenever the data would be clipped |

A non-zero child rc **aborts the sweep** and prints the recovery ladder; the generator may be wedged, and a second driver on a wedged FSM is how this box lost a night.

## 4. Known blind spots

* **Device frame only.** These latencies come from the TGEN task timer on the 400 MHz PLD clock. There is no host `T_floor` and no `T_req` — never mix them with TSC-frame numbers except as corner-vs-corner deltas.
* **B-complete ≠ data durable.** A `DirtyEvict`'s completion can fire with the writeback still in flight, so the M arm *understates* total system cost.
* **The bulk flush drains all outstanding AXI requests first**, so the intercept is only the walk floor on an idle generator.
* **The slope is a fit, not a mechanism.** It says serial or pipelined; it does not say the flush path and the capacity-eviction path are the same engine — that needs the CLST/PMON witnesses from the test plan's §4.
* **The empty-walk floor is per row**, measured as the second flush. Comparing a row's median against another row's floor mixes two different drains.
* **Never derive a bandwidth claim from any of these numbers** (standing project rule).
