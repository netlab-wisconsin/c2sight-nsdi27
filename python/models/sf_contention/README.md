# sf_contention — one eviction hazard, two detectors, and the device's share

Pure modelling. **No hardware, no FPGA, no root.** Everything it reads is
already frozen under `log/`; everything it writes goes to `log/sf_contention/`.

## What question does this answer?

Two experiments in this project measure "at what host working set does the host
directory start dropping the lines it tracks", and they disagree by ~0.5 MB/CHA:

- `doc/writing/plots/_archive/re_appendix/a1_local_sf_capacity_knee/` — a **passive**
  victim, seeded once and checked after 5 s. Cliff at ~3.25 MB/CHA.
- `doc/writing/plots/mod_sf/knee/` — the device's **self-repairing** hit loop.
  Latency does not move until ~3.5 and does not wall out until ~3.9.

This model shows the two readings are one physical curve seen through two
transfer functions, and it answers the follow-on question the disagreement
raises: **is the device actually competing with the host for the structure, or
is it just a bystander whose damage keeps getting repaired?**

Three outputs, in decreasing order of how much they can be trusted:

1. **Detector sensitivity (no free parameters).** Each detector needs a
   different per-entry eviction hazard before its needle moves at all: the
   passive one fires at 0.139 /s, the device's latency moves at ~86 /s, its wall
   is at ~1000 /s. The integration windows differ by 10 173x (5 s vs 492 us).
2. **The two inversions land on one curve.** Inverting each detector's own
   reading through its own transfer function and comparing where each says the
   hazard reached a given value: they agree to **+0.021 / 0.000 MB/CHA** on the
   two well-counted points — under 1 % of the cliff position, across two
   instruments, two runs, 29 vs 32 pressure cores, prefetchers off vs on, and
   different pressure-buffer layouts.
3. **The contest is not a contest** (this needs the random-replacement
   assumption). The device holds 128 of 49152 entries per CHA = **0.26 %**, and
   its re-fetches never exceed **0.26 %** of the allocation stream. It cannot
   defend its own occupancy and cannot meaningfully pressure the host. The
   flattening of its miss curve is the **repair time constant**, not
   competition. Occupancy share is linear in device footprint: 1 % of the
   socket's directory would take ~1.0 MB of device cache, 10 % ~9.6 MB.

## Which doc owns the results?

`doc/opened_issues/local_sf_capacity_cross_rig.md`
§4.1 — the 3-vs-3.8 question. §4.1.0 is the plain-language version and cites
this model's figure.

Neighbours it must stay consistent with:

- `sf_replacement_policy_model.md`
  §7.5 — why a device-cache **hit** never reaches the directory. That is what
  makes "the device's allocation rate == its miss rate" correct here, and it is
  why the earlier "recency protection" reading was retracted.
- `sf_ed_td_discrimination.md`
  §9 — why the passive input must come from a prefetchers-off run.
- `ed_td_two_trackers.md` §6.1 —
  the residence census showing both figures' victims are SF/ED-tracked, which is
  the precondition for treating them as reading one hazard.

### Two kinds of model live here, and confusing them wastes a day

| file | kind | needs measured evictions? | x coverage |
|---|---|---|---|
| `contention.py` / `simulate_loop.py` | **transfer function** — hand it an eviction hazard, it returns what the repair loop turns that into | **yes**, that is its input | only where some experiment resolves the hazard |
| `mechanistic.py` | **contention model** — two agents issuing into one 3 MB structure; it *produces* the hazard | **no** | the whole ladder |

`simulate_loop.py`'s curve is short **because its input is short, not because
the simulation is**. If what you want is "host issues at rate A, device holds a
working set, both contend for 3 MB, sweep the host's working set" — that is
`mechanistic.py`, it is pure software, and it needs no hardware and no measured
hazard.

`mechanistic.py` is assembled from `python/models/sf_replacement/`
(`sfsim.setsim` simulates one directory set with a cyclic pressure stream, a
replacement policy, the silent-clean-victim release process and a victim entry;
`sfsim.geometry` turns a working set into the per-(CHA, set) line-count
distribution) rather than reimplementing any of it. Its inputs are the two
agents' issue behaviour (per-core working set, achieved bandwidth, the measured
L2 miss ratio `q`) plus the structure geometry, and one fitted number `rho`.
Diagnostic plot: `plot_mechanistic.py` -> `mechanistic_vs_measured.png` in the
run dir. It is **not** a paper figure and must not become one while the model
is excluded.

**Its known problem is in `sf_replacement_policy_model.md` §7.3**: a
single-level 24-way capacity model fitted to the eviction ladder needs a
directory miss ratio ~39x above what `LLC_LOOKUP.SF_E` measures in the same CSV
row. Run it to see *where* it departs from the measured miss rate; do not quote
it as a prediction.

## How to run it

```bash
python3 python/models/sf_contention/run.py                 # -> log/sf_contention/<ts>/
python3 python/models/sf_contention/run.py --out-dir DIR
python3 python/models/sf_contention/test_contention.py      # math self-check

# the paper-figure overlay: discrete-event simulation of the hit loop itself
python3 python/models/sf_contention/simulate_loop.py --drive h2d \
    --out doc/writing/plots/mod_sf/knee/data/model_loop.csv
python3 python/models/sf_contention/simulate_loop.py --drive passive \
    --out doc/writing/plots/mod_sf/knee/data/model_loop_passive.csv
```

`simulate_loop.py` is the same physics as `contention.py`'s fixed point, run as
a lap-by-lap Monte Carlo (the driver asserts they agree), packaged so the
`host_ws_knee` figure can overlay a model line: `--drive passive` predicts the miss rate
from the one-shot experiment (true cross-experiment prediction, coverage ends
at the one-shot's saturation, ~3.38 MB/core) and is the line the figure DRAWS
(v7b, on the miss-rate scale); `--drive h2d` reproduces the figure's whole
latency staircase from its own H2D counts (tests the repair arithmetic; miss
rate is its input, so never compare that back) and is reported in the caption,
not drawn. The figure's `log.md` v7/v7b entries document both.

Output: `manifest.json` (git sha, argv, every resolved parameter, both input
runs' provenance), `result.csv` (both detectors' readings and the hazard each
implies), `report.txt`, `sf_contention.png/pdf`.

Optional knobs, all recorded in the manifest: `--device-lines`, `--t-hit-ns`,
`--dt-miss-ns`. Changing them changes the self-healing transfer function and
nothing else.

## Known blind spots

- **The hazard is inferred, never measured directly.** Both inversions assume
  the drop process is memoryless in time at a fixed working set, i.e. that
  `P(survive t) = exp(-e t)`. A burstier process with the same mean would move
  both readings. It would **not** move their ratio, so output 1 survives and
  outputs 2–3 do not.
- **Output 3 assumes random replacement**, only where it turns a hazard into an
  allocation rate (`e = Lambda / C`). Outputs 1 and 2 do not use it. Random
  replacement is not excluded for the local SF, but it is not established
  either (`sf_replacement_policy_model.md` §7.2: the eviction counter cannot
  discriminate policies at all).
- **The two input runs differ in pressure-buffer layout**, worth ~0.4 MB/CHA on
  its own (parent §4.5). Output 2's agreement is therefore *better* than the
  layout term alone would predict, and this model offers no explanation for
  that. Do not read the agreement as evidence that layout does not matter.
- **Both detectors are gated, and the gates are judgement calls.** The passive
  side drops any rung whose baseline-corrected drop is below the probe's own
  W = 0 floor (0.35 %); the device side drops any rung with fewer than 50 raw
  H2D increments. The figure draws the excluded points hollow rather than
  hiding them, and the report prints the weakest count each comparison leans
  on — a `dx` resting on 65 counts is not the evidence a `dx` resting on
  375 000 is.
- **`C = 24 ways x 2048 sets` is used only as an entry count.** The 3.0 MB/CHA
  of tracked data is measured three ways (parent §3); the 24-way decomposition
  is inherited from `[Y19]` on Skylake-X (`ed_td_two_trackers.md` §7). Output 3
  needs only the 3.0 MB and the 64 B line, so it does not inherit that.
- **`t_hit` = 120 ns and `dt_miss` = 417 ns are single-configuration constants**
  taken from the closed-loop run's own solo reference. At the top rungs the
  measured per-miss cost grows (congestion), which this model does not carry;
  that is why the wall threshold is quoted as ~1000 /s rather than fitted.
- **Nothing here says what sets the hazard.** `e(W)` is empirical throughout.
  The model explains why two instruments disagree about where it crosses a
  threshold; it does not explain its shape.
