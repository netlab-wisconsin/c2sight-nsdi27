# `rsf_ws_bwlat` — runner and reducer

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

- Blind spots: [`../../../src/experiments/rsf_ws_bwlat/README.md`](../../../src/experiments/rsf_ws_bwlat/README.md)

| file | owns |
|---|---|
| `run_rsf_ws_bwlat.py` | the rig lock, the `ps` clear-window wait, the MSR 0x1a4 witness, one phase per invocation, handing the artifacts back to the invoking user |
| `reduce.py` | gates, the pass join, the ds §4.3 `lowrate` selection, and the H1–H8/H0 evidence table |
| `test_reduce.py` | the eight reducer properties ds §7 requires, the runner's own selftest, ds rev 2's admission matrix, and the queue-load patch's reducer regressions (6, 7, 9, 10) |
| `discriminate.py` | ds rev 2 §4.5's shard-vs-CPU verdict, with the rule written above the data |
| `signal_smoke.sh` | the SIGINT unwind, including a worker parked on the epoch-lead credit |
| `plot_rsf_ws_bwlat.py` | the ds §10.2 figures (the 2×2 and the offered-load figure), drawn into the run's own `analysis/`. It **skips** `B-relative` rows: their x is a fraction of each row's own ceiling and does not belong on an absolute bandwidth axis |
| `plot_relative_queue.py` | the queue-load patch §7 figure — throughput plateau, tail inflation, p50 and the non-blind IPQ residency, all against `target_fraction`. `reduce.py` calls it for a BR run |

```bash
python3 python/experiments/rsf_ws_bwlat/plot_rsf_ws_bwlat.py \
    --read log/rsf_ws_bwlat/<AC read run> [--write log/rsf_ws_bwlat/<AC write run>]
```

The plot script writes **only under `log/`**. `doc/writing/plots/path2/rsf_ws_lat/`
still holds the **predecessor** study's frozen figure (renamed from
`a5_remote_hdm_cap`, data of 2026-08-15); promoting a run's figure over it is a
separate, human step, and the ds forbids doing it automatically.

## The frozen phase order (ds §4.4)

```
Phase 0  →  B/read  →  select lowrate/read  →  D/read  →  A+C/read  →  review
         →  B/write →  select lowrate/write →  A+C/write →  optional sequential control
```

```bash
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase 0  --op read
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase B  --op read

# ds rev 2 §4.5 -- the shard-vs-CPU discriminator. It publishes nothing and it
# is a GATE: a FOLLOWS_CPU verdict means stop and audit the cores instead.
sudo python3 .../run_rsf_ws_bwlat.py --phase D --op read --arm d_shard \
     --extra --sampling off --fixed-window --shard-rotate-per-rep
sudo python3 .../run_rsf_ws_bwlat.py --phase D --op read --arm d_seed \
     --extra --sampling off
python3 python/experiments/rsf_ws_bwlat/discriminate.py \
     --d-shard log/rsf_ws_bwlat/<d_shard run> --d-seed log/rsf_ws_bwlat/<d_seed run>

# A+C now runs THREE cells per (rep, ws): lowrate, balanced_unpaced (the
# published bandwidth) and unpaced (the split diagnostic). The epoch-lead
# credit is frozen by Phase 0 and passed explicitly.
sudo python3 .../run_rsf_ws_bwlat.py --phase AC --op read \
     --from-b log/rsf_ws_bwlat/<the B run> \
     --extra --epoch-group 32 --epoch-lead-max 1
```

## The second queue arm, `BR` (2026-08-29 queue-load patch)

`BR` is **not** part of the chain above. It selects no `lowrate`, is not a
prerequisite of `--phase AC`, and never writes a `lowrate_selection.json`.
What it does is load each of the six queue rows against **its own** calibrated
ceiling, which is the only way to ask H4-relative at all: on the `B-common`
absolute ladder, `s0_hdm@12MB` runs at 2.2 % of its own ceiling, so "12 MB does
not inflate" is true by the ladder's construction rather than by the machine.

```bash
sudo python3 .../run_rsf_ws_bwlat.py --phase BR --op read \
     --extra --epoch-group 32 --epoch-lead-max 1
```

Stage 1 runs 5 `balanced_unpaced` calibration cells per row and takes the
median of the `uniform_perf_admitted` ones. **Fewer than 3 admitted, or
`IQR/median > 0.05`, and the run refuses before the ladder starts.** Stage 2
walks each row's ten fractions plus its own unpaced endpoint, in a seeded
per-rep permutation, with the sampler rotating as
`(rep + queue_row + rung) mod worker_count`.

`reduce.py` then writes, into the run's own `analysis/`:
`own_ceilings.csv`, `relative_queue.csv`, `relative_queue_summary.md` and
`fig_relative_queue{,_controls}.{png,pdf}`.

Two things the numbers may not be called. `achieved / own ceiling` is not an
offered RSF request rate — the same fraction on two rows is not the same
uncore arrival composition. And `s0_tor_ipq_per_s` is an arrival
**consequence**: only occupancy/inserts may be called a residency, and no axis
carrying it may drop the word IPQ.

## The fixed-rate rerun, `F0` and `F` (2026-09-11)

```bash
# F0: the same-boot ceilings, s0_hdm@32 (c_min) and s0_s0dram@32 (c_ctl), 5 reps
sudo python3 .../run_rsf_ws_bwlat.py --phase F0 --op read --label ceiling
# F: one absolute offered rate for all four paths, with a balanced_unpaced twin
sudo python3 .../run_rsf_ws_bwlat.py --phase F --op read \
     --from-f0 log/rsf_ws_bwlat/<the F0 run> --fixed-ops-s 128e6 --fixed-role A
sudo python3 .../run_rsf_ws_bwlat.py --phase F --op read \
     --from-f0 log/rsf_ws_bwlat/<the F0 run> --fixed-ops-s 512e6 --fixed-role B
```

Both phases pass the Phase-0 frozen epoch-lead credit, `--epoch-group 32
--epoch-lead-max 1`, from `PHASE_ARGS` itself (the probe's defaults are 4 / 2,
and the rev-2 AC formal run used 32 / 1), so no `--extra` is needed for it.

`--phase F` REFUSES without `--fixed-ops-s`, `--from-f0` and `--fixed-role`,
and refuses a rate that fails its role's rule against F0's
`analysis/own_ceilings.csv` (role A: `R <= 0.60 c_min`; role B:
`1.50 c_min <= R <= 0.20 c_ctl`; a ceiling with IQR/median > 0.05 counts as
missing). It never lowers the rate. The certificate (`fixed_admission`) and
`phase` are merged into the run's `manifest.json` after the probe exits.
An F run is named `sweepF_<op>_<stamp>_r<R in Mops>` unless `--label` says
otherwise.

`reduce.py` on an F run classifies every `fixed` cell against the SAME run's
`balanced_unpaced` ceiling at the same `(path, ws)` (admitted / saturated /
rejected, spec §5.2), writes `analysis/fixed_rate_table.csv`, adds the three
verdict columns to `gates.csv`, and appends E6–E9 and E0 to `summary.md`. On
an F0 run it writes `analysis/own_ceilings.csv` from the `balanced_unpaced`
cells.

`schema_version = 4` rows may not be merged with schema 1/2/3 rows, and
schema 6 (the `fixed` mode) may not be merged with either. `reduce.py` reads
3, 4 or 6 — there is no `result.csv` schema 5 — and **refuses a file
containing more than one**.

`--phase AC` **refuses** without `--from-b`, and `reduce.py` **refuses** to name
the lowest target `lowrate` when no target is queue-free. Both refusals exist
for the same reason: sweep A's whole claim is that its rate is one at which
queueing is absent, and a hand-picked rate cannot carry that claim.

```bash
python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --selftest   # no root
python3 -m pytest python/experiments/rsf_ws_bwlat -q
```
