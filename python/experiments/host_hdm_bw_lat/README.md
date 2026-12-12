# host_hdm_bw_lat plot pipeline

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Turns the raw cells of `log/host_hdm_bw_lat/<timestamp>/` into the paper
figure set: does loaded host→HDM read bandwidth bend serialized HDM read
latency, and at what achieved bandwidth. The x axis must always be
`achieved_bw_gib_s` (measured), never `target_bw_gib_s` (commanded).

## How to run it

Done 2026-08-14: the plan section-11 prompt produced
`doc/writing/plots/_archive/host_hdm_bw_lat_queue/` with
`plot_host_hdm_bw_lat_queue.py`, `data/summary.csv`, `data/provenance.json`,
the curve/delta/witness figures, `caption.md` and `log.md`.
That directory was archived on 2026-08-17: its curve now lives merged with the
host-DRAM curve in `doc/writing/plots/host_bw_lat_curve_merged/`, and the delta
and `hdm_witness` panels were retired with it. This directory then holds only this README (the plot script's home
is `doc/writing/plots/`, matching every other figure in the repo).

## Known blind spots

- Only valid cells may be plotted: `valid == 1`, `overlap_frac >= 0.98`,
  `achieved_bw_cov <= 0.03`, no `recovery_open`, no `victim_shallow_hdm`, no
  `hdm_witness_unavailable` / `hdm_witness_implausible` in notes.
- The HDM media witness (solo flush-pass **AR** beats per hop — R beats lag
  their ARs by ~86 ms in this pattern, see the probe README) is the only
  location proof; never draw iMC CAS as an HDM witness.
- `hdm_rd_gib_s` is −1 in V1 (ring overflow, host-side drain impossible) —
  the witness figure must not invent a co-run media rate.
- The knee label is bandwidth + delta only; a queue name requires the plan
  section-8 controls, which the coarse H-LS pass does not include.
- Repeats merge by achieved-BW bin into median + p25/p75; the raw CSV is
  never copied into `data/` unprocessed.
