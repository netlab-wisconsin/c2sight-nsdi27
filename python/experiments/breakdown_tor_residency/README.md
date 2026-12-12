# python/experiments/breakdown_tor_residency

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

The driver and the reducer for the TOR-residency rerun of the two
latency-breakdown figures. The full four-section README — what the experiment
asks, and its blind spots — is
[`src/experiments/breakdown_tor_residency/README.md`](../../../src/experiments/breakdown_tor_residency/README.md);
this file is the operating manual for these two scripts.

## What question does this answer

How long each of the 28 breakdown-figure bars sits in a CHA TOR entry, measured
in ONE campaign on ONE pinned CHA at ONE pinned uncore frequency — and, for the
far-home (Path 4) bars, how the requester's entry and the far home's entry nest.

## How to run it

| file | role |
|---|---|
| `run_v1.py` | the driver: rig gate, governor + uncore pin, 31 cells × 3 reps, one `bin/cacheline_state_latency` per cell, then the reducer |
| `reduce_v1.py` | `result.csv` (one row per corner per rep, frozen schema) + `summary.csv` (median over reps, gates ANDed, `quotable`) + `report.txt` |

```bash
python3 run_v1.py --dry-run          # the plan and every command; touches nothing, no root
sudo python3 run_v1.py --pilot       # ds §4.2 Phase 1: cells 1 / 22 / 27, 1 rep, ~1 min
sudo python3 run_v1.py               # ds §4.2 Phase 2: the matrix, ~15 min
sudo python3 run_v1.py --cells 1-14 --reps 1        # a slice
python3 reduce_v1.py log/breakdown_tor_residency/<run_id>   # reduce an existing run
```

Useful flags: `--pmon-raw` (no IDLE arm — the ds §4.2 Phase 1 branch for the
diagonal corners), `--force` (re-run cells that already have a `DONE` report),
`--no-reduce`, `--cha-pin` / `--cha-bucket`, `--pmon-reps`.

Output lands in `log/breakdown_tor_residency/<YYYYmmdd_HHMM>/`:
`manifest.json`, `raw/<corner>/r<k>/{result.rpt,latencies.csv,run.log,markers.txt}`,
`result.csv`, `summary.csv`, `report.txt`.

## Known blind spots

The full list is section 4 of the
[`src/` README](../../../src/experiments/breakdown_tor_residency/README.md).
The three that bite hardest when reading `result.csv`:

- a residency is the **mean lifetime of every entry of that class in the
  window**, equal to one op's entry only while `ins_req ≈ 1` — read the
  `quotable_*` columns, never the raw `R_*_ns`;
- a device cell has **no IDLE arm**, so its `IA` / `RRQ` / `IPQ` columns carry
  ambient traffic and only `PRQ_NON_IOSF` is clean;
- `e2e` and `R` are measured on **different lines** (random pages vs the
  16-line CHA bucket), so `e2e − R` is not a per-op subtraction.
