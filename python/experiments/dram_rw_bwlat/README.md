# `dram_rw_bwlat` Python orchestration

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

> **rev 2, 2026-09-01 — two direction axes.** `traffic_dir` is gone. It named
> the PRESSURE's direction while also naming the figure, and rev 2 needed both
> meanings separately:
>
> | flag | axis | decides |
> |---|---|---|
> | `--probe-dirs` | `probe_dir` — the one TIMED access | what **y** is |
> | `--pressure-dirs` | `pressure_dir` — the BACKGROUND traffic | what **x** means |
>
> `--traffic-dirs` is **not aliased**: a script that still passes it gets a hard
> error rather than a silently halved matrix.
>
> Two more flags a formal run needs:
>
> - `--passes base,queue_read,queue_write,deep` — the four physical PMON passes
>   per logical cell, run back to back so `G_PMON_PASS_MATCH` compares one
>   measurement rather than how far the machine drifted between them.
>   `--deep-rungs` names the pre-registered rungs `deep` runs on.
> - `--opcode-observed` — the Phase-0 capture's answer. **Not optional for a
>   formal run and deliberately not defaulted**: left empty, `G_PROBE_OPCODE`
>   fails every cell, because an opcode nobody watched go out may not be named
>   in a figure. Defaulting it to the requested value would make the gate
>   compare a string with itself and pass unconditionally.
>
> The reducer accepts `experiment == dram_rw_bwlat.p24.v4` with
> `rw_schema_version >= 5`, and both join keys carry BOTH directions — without
> that, the read-probe and write-probe rows of one panel would collapse into one
> logical cell and `G_CHA_MATCH` would compare the `same` arm of one panel
> against the `diff` arm of another.

| script | owns |
|---|---|
| `run_dram_rw_bwlat.py` | the rig: the shared `flock`, the tenant-clear wait (`comm` is 15 bytes, so every name in its pattern is truncated to 15), the MSR `0x1a4` before/after witness, the BAR enable, the run id, and the frozen construction flags. It does NOT own the matrix — the C probe runs Phase 1 and Phase 2 in one invocation, because both need the same pools, the same pinned probe core and the same pressure pool. |
| `reduce_dram_rw_bwlat.py` | the identity refusal, the two gates a single cell cannot judge (`G_CHA_MATCH` joins the `same` and `diff` arms' measured CHA vectors; `G_PASS_MATCH` joins a cell's counter passes), the per-line median and IQR over repetitions, `analysis/{result.csv,gates.csv,points.csv,summary.txt}`, and the figure — exactly four lines per panel. |
| `test_reduce_dram_rw_bwlat.py` | the reducer end to end on a synthetic `result.csv`, with its header read out of `rw_plan.h` so the two cannot drift, plus the must-fail fixtures of ds §5.4. |

```bash
sudo python3 python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py --phase 0                  # smoke
sudo python3 python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py --phase 2 --figure path2   # formal
sudo python3 python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py --phase 2 --figure path4
python3 python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py --run log/dram_rw_bwlat/<run_id>
```

Both scripts answer `--selftest` with no root and no hardware, and `make check`
runs both. `run_dram_rw_bwlat.py --phase 2 --dry-run` prints the exact probe
command line without touching anything.

## What the runner freezes

`--phase 0` is the construction smoke: `parked` and `unpaced` only, one
repetition, no ceiling calibration. Read its gates before spending the machine
on `--phase 2`, which sweeps the seven-rung ladder
(`parked,0.10,0.25,0.50,0.70,0.85,0.95`) with three repetitions and measures the
ceilings it bins against.

`unpaced` is **never** a formal rung. It is the Phase-1 ceiling measurement, and
its two arms land on different bandwidths, so a figure containing it has no
common x axis.

**One invocation per figure.** A figure's two probe paths (`IntraC`+`InterD`, or
`InterC`+`InterCD`) must be measured on one mapping epoch, one pool and one
absolute ladder, or their two lines are not drawn against the same x. Both
`traffic_dir` values may share an invocation, because the C probe calibrates a
separate ceiling per direction.

The pacing token (`--press-group`) is frozen for the whole campaign and recorded
in the manifest. Both panels must use one value: the token size is a first-order
term near saturation, so a read panel and a write panel paced differently would
compare the pacer instead of the memory.

The runner does **not** own the PA → `(CHA, IMC)` mapping artifact. That is
per boot; the probe refuses on a `mapping_epoch` mismatch, and
`python/experiments/imc_pa_mapping/fit_imc_map.py` must be re-run after a
reboot.

## What the reducer refuses

`reduce_dram_rw_bwlat.py` accepts a `result.csv` only when

- column 1 `experiment` is the literal `dram_rw_bwlat.p24.v3`, and
- column 2 `rw_schema_version` is at least `3`.

The withdrawn 2026-08-31 design's CSVs (ds §11: five lines per figure, HDM rows,
device pressure, `mixed` arms, soft x) carry **neither column**, so they fail on
absence rather than on a version comparison they could win. Those runs stay in
`log/dram_rw_bwlat/` as provenance; none of their numbers may enter a new
conclusion or a new caption.

Do not confuse `rw_schema_version` with the `schema_version` column in the
middle of the row: that one is `db_plan`'s own 89-column block version. Two
numbers, two meanings, and the reducer checks them separately.

## What comes out

```text
log/dram_rw_bwlat/<run_id>/
  manifest.json
  result.csv              <- the run ROOT, not raw_data/
  report.txt
  raw/{imc_vectors,cha_census,pool_windows,pool_lines}.csv, pmon_events.txt
  analysis/result.csv     one row per admitted (figure, dir, path, rel, rung)
  analysis/gates.csv      one row per INPUT cell, with all three gate masks
  analysis/points.csv     the points that enter the figures
  analysis/summary.txt
```

**`gates.csv` keeps every cell**, admitted or not, including the `warmup` and
`calib` phases — `phase` lives in `pass_id` as `"<phase>.<pass>"`, and only
`ladder` rows are plotted. A discarded cell that leaves no trace is a silent
sample filter; only `analysis/result.csv`, `points.csv` and the figure are
filtered, and the summary says how many cells each phase lost and to which gate.

The three gate masks are the C probe's `gate_mask`, the reducer's own two bits,
and their union. `G_CHA_MATCH` (`0x010`) and `G_PASS_MATCH` (`0x080`) are
**always clear on the C side** — they compare two different cells — so a C-written
mask is never final.

The x axis is verified media bandwidth: the net `CAS_COUNT.RD` (read panel) or
`CAS_COUNT.WR` (write panel) on the arm's own target controller, times 64 B, over
the window. `x_witness` records which counter it came from, and `opposite_gbps`
publishes the same arithmetic for the other direction. The y axis is
`delta_latency_ns` — added **cold-read** latency, in the write panel too. The
host and device lines are different estimator frames (a TSC-timed chase and an
FPGA-timed `RdCurr`), so they may be compared on where the knee falls and never
on absolute y.
