# `wowrinvf_breakdown` — where the device write's time goes, by opcode and holder

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer?

A device `WOWrInvF` against a line a same-socket core holds Modified costs
~150 ns more than an `ItoMWr` to the same line, ~30 ns more with no holder and
~15 ns more with a far holder. Which events are in those numbers? Three
instruments per corner, one `bin/cacheline_state_latency` run each:

1. the device write's **TOR residency at the home CHA**
   (`TOR_OCCUPANCY.PRQ_NON_IOSF / TOR_INSERTS.PRQ_NON_IOSF`, `pmon_figs.c`
   PASS_N) plus the PRQ reject counters (PASS_O), uncore pinned so cycles
   convert to ns;
2. the write's **own AW→B** from the TGEN trace frame (`--trace`), which also
   times the barrier task by itself;
3. the June instrument, the **fenced median** (`SERIALIZE|FENCE_WRITES`).

`run_v1.sh <run_dir> <pmon_reps> <tests> <corners>` drives the corners
(`S1:E:nc` = start node S1, state E, write hint `nc`); `analyze_v1.py <run_dir>
[uncore_GHz]` reduces them to `summary.csv`.

## How to run it

Needs root, the FPGA BAR armed, `msr-tools`, and an idle rig (`ps | rg _probe`).

```bash
python/experiments/wowrinvf_breakdown/run_v1.sh log/wowrinvf_breakdown/<run_id> 30 16 \
    "S0:I:nc,S0:I:nc_push,S0:I:owned,S1:E:nc,S1:E:nc_push,S1:E:owned,S1:M:nc,S1:M:nc_push,S1:M:owned"
python3 python/experiments/wowrinvf_breakdown/analyze_v1.py log/wowrinvf_breakdown/<run_id> 2.3
```

The driver pins the uncore (MSR `0x620`, min = max ratio) and restores the
as-found value on exit; `rig.txt` records both plus the `0x1a4` state before and
after. The `2.3` is the pinned uncore GHz (ratio 0x17); pass what `rig.txt` says.

## Known blind spots

- **`TOR_OCCUPANCY.PRQ_NON_IOSF` is an umask the manual lists and the repo
  validated only by measurement** (inserts = 1.00/op, and device latency minus
  residency is one constant per opcode across holder states). The absolute
  residency rests on it covering the whole TOR lifetime.
- **Local-holder windows carry ~0.8 DRAM reads and ~0.5 extra iMC writes per op**
  of unpinned origin. PRQ inserts are exactly 1.00, so the residency is clean;
  the DRAM-witness columns of local corners are not.
- **The trace's write-alone number comes from the per-op phase** (one write
  task, one barrier task, an MMIO round trip between), the fenced median from
  the batched phase. They differ by the barrier's own AW→B (27.5 ns) plus a few
  ns of issue gap; that is the measurement, not an inconsistency.
- One run, 30 PMON reps, 64 traced ops per corner; the S0-home family is not
  covered.
