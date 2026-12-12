# `hdm_host_bias_saturation` — device vs. host, reading the same held HDM lines

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

This experiment writes **no C actor of its own**. It drives `bin/bw_run`
(`src/bandwidth/`) and wraps it in the run-artifact set that binary does not
have.

## What question does this answer

One set of host cores holds a block of HDM lines in its private caches. Two
consumers then read those lines exactly once:

* a **host** reader on the other socket, and
* the **CXL device**, through the CXL 2.0 **host-bias** path.

The question is what each of them can sustain, in GB/s, and how that changes
when the held copy is **dirty (M)** rather than **clean (E)** or **absent (I)**.

The motivation is a known per-line fact: on this platform a device read of an
HDM line that a host core holds dirty puts a media **write** in front of its
media **read** (`results/hdm_device_rw_flow_20260630/`). What that fact does
*not* say is whether the dependency limits **throughput**. Many lines can be in
flight at once, and a serialized cost per line can be entirely hidden by
pipelining. This campaign is the measurement that separates the two.

Its DRAM twin is the control: the identical holder, window, reader and round
structure with the home moved to socket-1 DRAM. What survives that swap is a
property of *cache-to-cache transfer*; what does not is a property of the
*HDM path*.

## Outputs

This supporting campaign has no standalone figure in the [paper registry](../../../artifact/docs/figures.md).

Raw runs land in `log/hdm_host_bias_saturation/<stamp>/` and stay there.
Nothing here writes `result/` or `results/`.

## How to run it

```bash
# ALWAYS first, and with an operator present: the guarded 1-op -> 64-line ->
# 4 KiB -> 8 MiB ladder that would wedge with one outstanding request rather
# than sixty million.
sudo bash scripts/hdm_device_smoke.sh 0000:bd:00.1

# three cells, three rounds each -- proves the plumbing, costs ten seconds
sudo python3 python/experiments/hdm_host_bias_saturation/run_hb_saturation.py \
     --phase smoke --reps 1 --rounds 3 --warmup-ms 500

# the headline matrix, then the supporting phases
sudo python3 python/experiments/hdm_host_bias_saturation/run_hb_saturation.py \
     --phase main --reps 3
sudo python3 python/experiments/hdm_host_bias_saturation/run_hb_saturation.py \
     --phase holder_socket,ladder,hints,etwin,robust --reps 3

# what the campaign would do, with no hardware touched at all
python3 python/experiments/hdm_host_bias_saturation/run_hb_saturation.py \
     --phase all --dry-run
```

The runner takes the box-wide `log/gdir_bw_lat/.rig.lock` (an **flock** — the
file's *content* is history, not a holder), refuses to start beside another rig
binary, brackets MSR `0x1a4` globally and restores the **as-found** value, and
writes `manifest.json`, `bw.csv`, `raw/`, `summary.csv`, `witness.csv` and
`report.txt` under `log/hdm_host_bias_saturation/<stamp>/`.

Three files, three jobs: `hb_plan.py` is the matrix and the command lines and
is pure (`tests/unit/test_hb_saturation.py` runs it under `make check`),
`run_hb_saturation.py` owns the machine, `reduce_hb_saturation.py` owns the
frozen schema and the gates.

## Known blind spots

* **The limiter is not identified, and the report says so.** The HDM media's
  own AR/AW/R/B counters, the home PRQ occupancy, the reject rate and the link
  utilisation are all out of reach here: `bw_run` has no HDM-media instrument,
  and `--repeat-with-setup` refuses `--pmon-group`, `--imc-queue`,
  `--trace-window` and `--axi-sample` because re-establishing the state between
  passes is real traffic inside any window that spans them. Those columns are
  `NA`. A plateau in this data says **where** the rate stopped, never **what**
  stopped it.
* **This is repeated *initial-state* throughput, not a workload.** Each round
  rebuilds the state and consumes it exactly once, because a cross-agent read
  destroys the state it measures — an M line read by someone else is left S or
  I. It is not a continuous producer/consumer stream, and it does not become
  one by running more rounds.
* **`wall_bw_gb_s` includes the rebuild, so it is not comparable across
  sources.** The `I` control's rebuild is a CLFLUSH of the whole window plus a
  DCOH purge, which costs far more than the pass it precedes; its wall rate and
  duty are dominated by the harness and must not be plotted beside a holder
  cell's. Compare `active_bw_gb_s` across sources, and read `duty` as the cost
  of the construction.
* **The single-line witness and the throughput run are different runs.** The
  AW→AR ordering evidence comes from a low-rate trace that cannot share a
  process with a saturating stream. So a write-before-read seen at low rate
  does not, by itself, explain a ceiling seen at high rate.
* **AW→AR is an interface fact, not a DRAM one.** The media tap sees the order
  in which requests were *accepted*. It cannot say the DRAM array had to commit
  the write before the read was issued, and no number here can.
* **The device's active frame is the FPGA's 400 MHz counter; the host's is its
  timed passes.** Two clocks. Their rates may be compared; their seconds may
  not be subtracted.
* **Nothing here measures a CXL.cache direct-data alternative**, because no
  such path exists to measure on this platform. The campaign quantifies the
  cost of the path that does exist.
