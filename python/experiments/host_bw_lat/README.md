# host_bw_lat runners, reducers and plot pipeline

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Reads one or more `log/host_bw_lat/<timestamp>/` run directories (the CSV
contract of `bin/host_bw_lat_probe`, schema in
`src/experiments/host_bw_lat/README.md`) and produces the paper figures.

## The three campaigns in this directory

| campaign | ladder | runner | reducer |
|---|---|---|---|
| self-load THREAD ladder (2026-09-03; rev 2 2026-09-04, current) | `--threads --stripe-split pool`: N pressure threads flat out over a pool re-split among them at every rung (no LLC re-hits; `cas_rd`/op gated) | `run_selfload_ladder.py` | `reduce_selfload_ladder.py` |
| write self-load, paced (2026-09-02/03) | `--targets`: nine paced rungs | `run_wr_ladder.py` | `reduce_wr_selfload.py` |
| Path 4 decomposition (E2) | `--targets` | — (by hand) | `reduce_decomp_path4.py` |

**New data goes through the thread ladder.** Its design spec is
`doc/specs/2026-09-03-host-selfload-threads-ds.zh.md`; the paced runners stay
so every earlier run reproduces byte for byte, and they take no new data. The
reason is in that spec's section 1: a paced rung below the ceiling is half a
period at full rate and half a period idle, so its probe p50 measures the
probability of landing inside a burst rather than the depth of a queue.

```bash
sudo python3 python/experiments/host_bw_lat/run_selfload_ladder.py --phase0
sudo python3 python/experiments/host_bw_lat/run_selfload_ladder.py
python3 python/experiments/host_bw_lat/reduce_selfload_ladder.py \
    --arm s1mem --stamp <stamp>
```

`run_selfload_ladder.py --selftest` and `--dry-run` need neither root nor the
rig; `tests/unit/test_selfload_ladder.py` pins the run list, both frozen CSV
schemas and the reducer's arithmetic, and runs inside `make check`.

### ntw_nail (2026-09-05)

`run_ntw_nail.py` / `reduce_ntw_nail.py` -- the unloaded rung only, 69 cells:
the peer toucher (`--peer-touch`, hold / stale), the `snoop` / `dir` counter
groups and the `upi_flits` set, to nail the legs of the two host `NT W`
breakdown bars.  ds `doc/specs/2026-09-05-ntw-nail-ds.zh.md`; results
`doc/opened_issues/ntw_breakdown.md` section 9.  Waits for the shared rig
lock, records and restores MSR 0x1a4 / 0x620 around the campaign.

## Deliverables

Per plan section 11, the committed figures live in
`doc/writing/plots/_archive/host_bw_lat_queue/` (archived 2026-08-17 — the
paper's live figure is `doc/writing/plots/host_bw_lat_curve_merged/`, which
merges this curve with the device-HDM one; the delta and witness panels were
not merged):

- `plot_host_bw_lat_queue.py` — the committed script (the only copy; this
  README documents it, it does not duplicate it).
- `host_bw_lat_curve` — x = achieved GiB/s, y = p50/p95 latency, solo
  baseline, knee marked with bandwidth + delta only.
- `host_bw_lat_delta` — x = achieved GiB/s, y = co − matched solo p50 (ns).
  The knee-evidence figure.
- `queue_witness` — the delta curve aligned with the TOR-occupancy witness
  on a secondary axis (iMC CAS rate is in `data/summary.csv`, not drawn).
- `data/summary.csv` — plot-ready, valid cells only, achieved-binned medians
  with p25/p75 error columns.
- `data/provenance.json` — source runs + their raw CSV sha256, git state,
  every filter, the knee rule, and each dropped row with its reason.
- `caption.md` / `log.md` — the paper caption draft and the run narrative.

## Filtering (plan section 11.3)

A row is dropped unless: `valid == 1`, `overlap_frac >= 0.98`,
`achieved_bw_cov <= 0.03` (when achieved > 0.5 GiB/s), the notes carry no
`recovery_open`, and the notes carry no `victim_shallow`. The x axis is
`achieved_bw_gib_s` only; repeats in the same achieved bin (5 GiB/s wide)
are merged to median with p25/p75 error columns.

Knee rule (section 11.5): the first achieved bin where delta p50 at least
doubles from the previous bin (previous >= 5 ns floor); fallback half-max.
The label carries only bandwidth + delta, never a queue name.

## Running

```bash
python3 doc/writing/plots/_archive/host_bw_lat_queue/plot_host_bw_lat_queue.py \
    log/host_bw_lat/coarse2 log/host_bw_lat/refine1
```

Style is fixed by `doc/writing/plots/paperstyle.py` (`apply_paper_rc`,
`frame_axes`, `LEGEND_KW`, design canvas 6.6 x 3.55 in) — never hand-roll
rcParams. The series palette (#0072B2, #56B4E9, #D55E00, #52514e) passes
`validate_palette.js` light / --pairs all (same verified family as
Figures 1-2).
