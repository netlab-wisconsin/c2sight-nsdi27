# `python/experiments/fwd_hitme_breakdown` — driver and reducer

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

None of its own. It drives `bin/cacheline_state_latency --m-construct {dram,fwd}`
through the 12-cell matrix of the design spec and reduces the cell directories
into `result.csv`, `report.txt` (expectations E1–E5) and `analysis/segments.csv`.
The question is in `doc/specs/2026-08-28-fwd-hitme-breakdown-ds.zh.md` §1.

## How to run it

    sudo python3 python/experiments/fwd_hitme_breakdown/run_fwd_hitme.py --smoke   # cells 1-4
    sudo python3 python/experiments/fwd_hitme_breakdown/run_fwd_hitme.py           # 12 cells x 3 reps
    python3 python/experiments/fwd_hitme_breakdown/reduce_fwd_hitme.py log/fwd_hitme_breakdown/<run_id>
    python3 python/experiments/fwd_hitme_breakdown/run_fwd_hitme.py --dry-run     # no root, no rig

It refuses to start while any known probe is alive or a rig lock is held, refuses
a leaked `0x2f` in MSR `0x1a4`, re-arms the PCIe BAR, pins governors + uncore
and restores them on exit. `python3 -m pytest python/experiments/fwd_hitme_breakdown`
runs the synthetic-data tests (`make check` includes them).

## Known blind spots

1. `m_construct` names a construction; the regime is the reducer's
   `hitme_verdict`, read from the pinned home CHA's per-op counters. A cell
   whose verdict is `ambiguous` carries gate bit G2 and is not a bar.
2. The bucket only covers the PMON replay: latency medians are averaged over
   every CHA, counters come from CHA X. Two executions of one construction.
3. `bimodal=1` rows compare regimes inside one mode (`mode_lo_ns`); their
   `median_ns` measures the mode mix, not the path.
4. It does not retry a failed cell (a device hang runs the reset ladder and the
   run continues); `rc` and the gate bits say which rows to discard.
