# cxl_corner_pmon_refresh — device-demand and device-flush PMON census

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

For every one of the 84 device-demand host-DRAM corners
(`2 home × (2 holder × 3 state[M/E/S] + 1 state[I]) × 6 opcode`):

1. During the request, **how many reads and writes does the target M2M / iMC
   box actually see**, and is that number above the matched background?
2. Which socket's CHA shows SF / directory / snoop / TOR activity, and is that
   activity consistent with cache supply, DRAM service or dirty writeback?
3. Which implementation conjectures can be written as fact, which get only a
   counting upper bound, and which still need `\peichen{}`?

The first target is Path 1 `⟨LS,LS,E⟩` and `⟨LS,LS,S⟩` under `RdCurr` /
`RdShared` / `RdOwn`. **"There is a raw memory read", "there is extra memory
traffic after background subtraction" and "DRAM is the data source" are three
different conclusions.** This program answers the first two; the third needs
the controls in ds §5.3 as well.

Phase F adds the three device flushes (single line, `FH`, `FD`) over host DRAM
and HDM **Host Bias**, as a separate 26-cell matrix with its own denominator:
one completed flush command, never inserts per line.

## How to run it

```bash
# the whole campaign, phase by phase, under the box-wide rig lock
sudo python3 python/experiments/cxl_corner_pmon_refresh/run_refresh.py \
     --phases A,B --blocks 5 --pairs 30

# one phase by hand
sudo bin/cxl_corner_refresh_probe --phase B --passes mem,dir,sf \
     --blocks 5 --pairs 30 --out-dir log/cxl_corner_pmon_refresh/<run>/phaseB

# no hardware at all: writes matrix.csv (84 + 26 rows) and stops
bin/cxl_corner_refresh_probe --dry-run --out-dir /tmp/x
```

Output under `--out-dir`: `manifest.json`, `matrix.csv`, `pools.csv`,
`windows.csv`, `boundaries.csv`, `tasks.csv`, `state_witness.csv` (demand phases),
`latency.csv`, `flush_cells.csv`, and after
`python/experiments/cxl_corner_pmon_refresh/reduce.py`, `summary.csv` and
`evidence.csv`. Schema version 3; a column or measurement-semantics change
bumps the version. Snapshots are read only with both shutters closed.
`--tail-us 0` writes `op`; a nonzero tail writes `total`, in a separate run.
`boundaries.csv` records each socket's shutter brackets and timing uncertainty,
operation/drain/snapshot durations, and thread fault/context-switch deltas.
The LS MSR fd uses `--cpu-s1-op`; LS opens last and closes first.

A diagnostic rerun of the LS M/E/S/I read controls:

```bash
sudo python3 python/experiments/cxl_corner_pmon_refresh/run_refresh.py \
     --phases A,B --cells D001,D007,D013,D037 --passes mem,tor_prq \
     --read-actor walk --pool-box 2 --blocks 5 --pairs 30 --tail-us 0
```

`--read-actor walk` requires one verified sixteen-line address family. Reset,
configuration and walker programming precede the counted interval; one serial
task reads each line once. The default `tasks` keeps the separate task per
line for comparison. Writes keep their fenced actor. `tasks.csv` holds the
aggregate FPGA task time and post-window checks of issued/completed operations,
walker count, last address and digest. It does not create per-line latency
samples from an aggregate. The actor is recorded in `construction_id`.

Each selected demand cell gets a same-pool `NULL_<cell_id>` control. A failed
null, mismatched duration, uncertain boundary, I/O failure or incomplete task
makes the corresponding summary non-quotable; signed samples remain saved.

**Phase Z (Device Bias) is not implemented.** `--device-bias` exists only to
refuse. There is no software bias management on this rig, host access to HDM
concurrent with device-bias access is a known server-crash condition, and the
user's constraint is that Z comes after all other rig work — from a boot that
excludes the HDM from System RAM — and may be skipped permanently.

## Known blind spots

- **A memory-side request count is not a wire-level source tag.** A read may be
  data, directory/metadata, or speculative. The counts plus the latency support
  a path inference; they are not a trace.
- **"Not detected" is a resolution-bounded upper bound**, not "there is never
  any DRAM access". Every bounded cell publishes its 95% bound.
- **The per-box localisation removes other controllers, not the background on
  the same controller**, and it produces no per-address PMON.
- **`two_core` S does not expose the F owner.** This experiment cannot separate
  a private-F supply from an LLC supply using `SF_S`.
- **A construction label is not a read-out MESIF/directory state.** The witness
  is a sacrificial store-timing discriminator; the directory witness is a
  counter, not a state dump.
- **The multi-pass PMON, the TOR residency and the device trace are not one
  synchronous trace of one transaction**, so they cannot time hidden steps.
- **A write's completion window may contain no write and still be followed by
  one.** Compare independently rebuilt `op` and `total` runs. Their difference
  is not a directly observed tail of the same transaction.
- **The 84-row matrix covers full-line, host-DRAM, DCOH-miss demand only.**
  Partial writes, H2D snoop encodings, error paths and Device Bias get no
  evidence from it.
- **Only the pool's target iMC box and the named CHA slices get their own CSV
  row**; the rest of each socket is written once as a leak control. Writing all
  64 CHAs per arm per segment would be tens of gigabytes for the same fact.
- **The `tasks` actor still includes BAR setup in its counted interval.**
  The `walk` actor moves configuration outside, requires an affine address
  family, and verifies its actual traversal after completion. The old claim that the entire long
  interval was 99% MMIO was not supported: calibration included snapshot
  costs. `--batch` repeats independently rebuilt windows; its benefit must be
  measured and must not be assumed to follow square-root scaling under bursts.
- **Residual bursts remain in matched nulls.** See the result owner's
  `memory_noise_audit.md`. Background subtraction removes an estimated local
  mean, not a burst that lands in only one arm. The current repaired pilot
  does not establish an E/S memory source.
