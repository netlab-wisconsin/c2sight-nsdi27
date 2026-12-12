# llc_breakdown_counters

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**For every bar of the two latency-breakdown figures (28 host-DRAM bars) and
every HDM Host-Bias corner (28 corners), what do the LLC-side CHA counters say
the operation did to the LLC** — did it write or install a line, miss, evict,
push to memory — in the same cells, constructions and gates as the published
breakdown runs?

Until now every bar's PMON evidence was TOR / directory / snoop / HitMe only.
The LLC side was either never programmed or recorded and never reduced. Which
counters may be added is **not decided here**: only a counter that the
[llc_counter_smoke](../llc_counter_smoke/README.md) judged `alive`, with the
same encoding, enters a pass (gate G-L0, checked by `run_llc.py` against the
smoke's `verdict.csv`).

**This experiment adds no binary.** It appends LLC passes to the two existing
pass tables and reruns the two parent campaigns unchanged:

| block | binary / runner | new passes live in |
|---|---|---|
| **H** host DRAM, 31 cells × 3 reps | `bin/cacheline_state_latency` via [`breakdown_tor_residency/run_v1.py`](../../../python/experiments/breakdown_tor_residency/run_v1.py) | [`../cacheline_latency/pmon_figs.c`](../cacheline_latency/pmon_figs.c) (`PASS_S`…) |
| **D** HDM Host Bias, phases A/B/C | `bin/hdm_hb_refresh_probe` via [`hdm_host_bias_breakdown_refresh/run_refresh.py`](../../../python/experiments/hdm_host_bias_breakdown_refresh/run_refresh.py) | [`../cxl_corner_pmon_refresh/ccr_pmon.c`](../cxl_corner_pmon_refresh/ccr_pmon.c) (`CCR_PASS_LLC_*`) |
| **H63** 63 B `NC`/`NCP` vs 64 B, host-DRAM Path 1–4 (ds §12) | the same H binary with `--wstrb lo63|full64 --pmon-dump`, via [`run_partial_llc.py`](../../../python/experiments/llc_breakdown_counters/run_partial_llc.py) | no new pass; `--pmon-dump` (in [`../cacheline_latency/pmon_figs.c`](../cacheline_latency/pmon_figs.c)) exports every WORK/IDLE pair signed |

The pass tables' Python mirror, the canary constants and the gates are in
[`python/experiments/llc_breakdown_counters/`](../../../python/experiments/llc_breakdown_counters/README.md).

## How to run it

```bash
make bin/cacheline_state_latency bin/hdm_hb_refresh_probe
python3 python/experiments/llc_breakdown_counters/run_llc.py --dry-run      # G-L0 + both plans, no rig
sudo python3 python/experiments/llc_breakdown_counters/run_llc.py --run-id <id>   # H, then D, then reduce
python3 python/experiments/llc_breakdown_counters/reduce_llc.py log/llc_breakdown_counters/<id>
```

Each child runner takes the box-wide rig flock and restores the machine state
it read; the wrapper takes no lock of its own.

H63 (63 B partial writes; check `sudo bin/tgen_pw_probe` first — the strobe
bank is sticky):

```bash
make bin/cacheline_state_latency bin/tgen_pw_probe bin/pw_bytes_test
python3 python/experiments/llc_breakdown_counters/run_partial_llc.py --stage pilot --dry-run   # 6 calls
python3 python/experiments/llc_breakdown_counters/run_partial_llc.py --stage full --dry-run    # 72 calls
sudo python3 python/experiments/llc_breakdown_counters/run_partial_llc.py --stage pilot --run-id <id>_pilot --stderr-sink null --wait
sudo python3 python/experiments/llc_breakdown_counters/run_partial_llc.py --stage full --run-id <id> --pilot <id>_pilot --stderr-sink null --wait
python3 python/experiments/llc_breakdown_counters/reduce_partial_llc.py log/llc_breakdown_counters/<id>
```

`run_partial_llc.py` takes the rig flock itself (`--wait` queues on it), runs
the byte gate, reads `tgen_pw_probe` around every call and stops the stage on
the first failed gate. Its output is `log/llc_breakdown_counters/<id>/H63/`.

## Known blind spots

1. **An LLC column proves the construction, not the cost.** `llc_m ≈ 1/op`
   says where the line is; it can attribute a segment of a bar, never give it
   a length.
2. **`LLC_LOOKUP` counts lookups, not lines** — 2/op is one request looked up
   twice. A write-class lookup is not an LLC data write, and `llc_wr_local` /
   `llc_wr_manual_local` are one lookup class under two filters: never add
   them (ds §12.4).
3. **The bucket never evicts** (16 lines; gate G-L3), so `LLC_VICTIMS` and
   `SF_EVICTION` can only guard the construction here, never be a bar's
   segment.
4. **Device corners carry a background of order 1 lookup/op.** In
   `20260911_llc_v1` the S0 CHA of Path-1 device corners — a socket the
   protocol never reaches — read 0.2–2.8 lookups/op; the duration-matched idle
   does not remove it. No device row of the H block answers a 0-or-1 question.
5. **The device MMIO thread runs on the construction core.** `run_v1` passes
   no `--op-cpu` for a device cell: S1 cpu 34 on Path 1, S0 cpu 2 on Paths 2–4.
   H63 keeps that binding on purpose (the parent's settings), so it keeps the
   confound.
6. **One pinned CHA (C15), one run.** Same limit as the parent experiment.
7. **HDM rows are quotable on the LS socket only** (G-L5): an HDM line has no
   home CHA on the RS.
8. **`work` / `idle` / `net` are empty on H rows** (DA3): the parent binary
   prints only the per-op trimmed mean of the pinned CHA, with each rep's
   negative difference clipped to 0. H63 rows carry them, signed, from
   `raw_pmon.csv`.
9. **H63 normalises a 63 B write as one op** and never scales by 63/64; the
   iMC figures are socket sums over all channels, not the line's own channel.
10. **A device call's stderr must not go through the runner's pipe.** The
    `tgen` library prints ~22 `DEBUG()` lines per device op (`plat_log.h`,
    `DEBUG_EFFORT` 1 unless `NDEBUG`) inside the counted WORK window; through
    a pipe this was the device-row background (H63 pilot A/B, ds §12.5 I12).
    H63 runs with `--stderr-sink null`. The H and D blocks of
    `20260911_llc_v1` did not, and neither did the parent runs.
