# sf_replacement — a replacement-policy model for the SPR local snoop filter

Pure modelling. **No hardware, no FPGA, no root.** Everything it consumes is
already frozen in `log/`; everything it produces goes back into `log/`.

## 1. What question does this answer?

Which replacement policy does the Sapphire Rapids **local snoop filter /
directory slice** use, and does the measured device-vs-host asymmetry need a
device-specific term at all?

Four measurements constrain it, and no one had tried to explain them with one
mechanism:

1. a never-re-touched entry appears to die 82–128× faster than a
   continuously re-touched one at the same nominal pressure — which, taken at
   face value, excludes random replacement;
2. a **device**-held victim leaves exactly **0 survivors of 4096** at 2.75 and
   3.00 MiB/CHA, while a **host**-core-held victim under byte-identical
   pressure leaves **776–1507** alive;
3. the victim's coherence state is irrelevant on both sides (S≈E on the
   device, E≈M on the host);
4. the closed-loop hit-loop knee sits at 3.5 MiB/CHA and the one-shot cliff at
   2.85, and a model has to reproduce **both** from one parameter set.

The model simulates one CHA directory set under the measured pressure, folds
it against the measured physical-address geometry, and scores every candidate
policy against all of that at once — plus two hardware counters the plan did
not use, `SF_EVICTION` and `LLC_LOOKUP.SF_E`, which sit in the *same CSV row*
as the drop and therefore carry none of the cross-run layout caveat.

## 2. Which doc owns the results?

`doc/opened_issues/sf_replacement_policy_model.md`
— the plan this executes, and where the verdict is written back.

Neighbours it leans on and must stay consistent with:

- `doc/opened_issues/local_sf_capacity_cross_rig.md`
  — the parent. §3 (capacity = 24 × 2048 × 64 = 3.00 MB/CHA), §4.1 (the two
  detectors), §4.4.1 (recency), §4.4.2 (device-vs-host), §4.5 (the PA-layout
  trap), §6.3/§6.5/§6.6 (the data).
- `doc/opened_issues/sf_ed_td_discrimination.md`
  — the hardware sibling. This model's ED/TD arm is a prediction for it, not a
  substitute.
- `doc/closed_issues/rsf_apparent_ways_revisit.md`
  — the **remote** SF, fitted to `p = 1 − e^(−K/N)`, i.e. random replacement.
  Whether the two structures differ in policy is the point of contrast.
- [`src/experiments/sf_cliff_two_sided/README.md`](../../../src/experiments/sf_cliff_two_sided/README.md)
  — the probe that produced every number here.

## 3. How do I run it?

Normal user, no `sudo` (matplotlib is a `--user` install, so `sudo` ends in
`ModuleNotFoundError`).

```bash
# re-extract the measurement targets from log/ (deterministic, stdlib only)
python3 python/models/sf_replacement/data/extract_targets.py \
        --repo-root . --out python/models/sf_replacement/data/validation_targets.json

# the model: writes log/sf_replacement/<UTC stamp>/
python3 python/models/sf_replacement/run_model.py

# a ~3 minute smoke of the same code path
python3 python/models/sf_replacement/run_model.py --quick

# offline tests; also collected by `make check`
python3 -m pytest python/models/sf_replacement -q
```

Useful flags: `--jobs N` (worker processes, default `cpu_count/4`),
`--n-sets` and `--rate-window-s` (ensemble size and simulated window — the
whole runtime knob), `--seed`, `--out-dir`, `--no-plots`.

The run directory holds `manifest.json` (git sha, argv, **every resolved
parameter and the RNG seed**), `result.csv` (one row per model cell),
`report.txt` (the run log verbatim), `verdict.json`, `summary.md`,
`recency_counterfactual.json`, and five PNGs.

```bash
# the per-policy recency counterfactual, into an existing run directory
python3 python/models/sf_replacement/recency_check.py log/sf_replacement/<stamp>

# regenerate the verdict from a run's manifest after a scoring/wording fix
python3 python/models/sf_replacement/reverdict.py log/sf_replacement/<stamp>
```

Layout:

| file | what it is |
|---|---|
| `sfsim/geometry.py` | how many pressure lines land on one (CHA, set), from the real PAs |
| `sfsim/policies.py` | LRU, FIFO, random, NRU, SRRIP/BRRIP/DRRIP, age-biased random, segmented LRU, and a per-agent priority wrapper — all vectorised over an ensemble of sets |
| `sfsim/setsim.py` | the set simulator: one directory set, single-level or ED/TD |
| `sfsim/model.py` | a measured pressure rung, and the detector transfer functions |
| `sfsim/fit.py` | the per-k tables and the scoring |
| `sfsim/targets.py` | frozen measurements → model inputs and targets |
| `data/extract_targets.py` | the only thing that reads `log/` run directories |
| `run_model.py` | the driver: stages A, A2, B, B2, C, D, E |
| `plots.py` | the five analysis figures |
| `recency_check.py` | the recency counterfactual per policy — stage E runs it only under the stage-A winner, which is vacuous when that winner ignores hits |
| `reverdict.py` | rebuild `verdict.json` / `summary.md` from a run's `manifest.json`, so correcting a verdict does not mean re-running for hours |

## 4. Known blind spots

0. **Part of this model's input was retracted on the day it ran.** The sibling
   hardware plan found that with the HW prefetchers enabled — the state of
   every frozen run this model consumes — the host-side probe's DRAM reference
   returns at 36 ns, so **every sub-capacity host-arm drop here is a lower
   bound of unknown tightness**. The device-side probe is a TGEN read over CXL
   and is immune. The same run measured ED/TD directly and found a large clean
   separation, which this model's ED/TD arm does **not** reproduce; §7.4 of the
   owning document records why (the arm treats ED and TD as two levels of one
   structure fed by one insertion stream, so they overflow together). Results
   resting on the hardware counters — `SF_EVICTION`, `LLC_LOOKUP.SF_E`,
   `LLC_VICTIMS` — are unaffected. Read
   the owning document's §7.0
   before quoting anything from a run directory.

1. **A fit is not a mechanism, and this model's durable output is its
   *exclusions*, not its best-fit parameters.** Read stage A2 and stage C
   before quoting anything from stage A.

2. **The PA→CHA hash is not reversed**, so `hash_dispersion` is doing real
   work: it interpolates between a perfectly balancing hash (`0`) and an
   independent uniform draw per line (`1`, which reproduces the plan's
   Binomial prior). The parent's §4.5 layout term — worth 0.29–0.42 MiB/CHA
   of apparent capacity — lives entirely inside this one number. Nothing in
   the frozen runs measures the per-CHA distribution: `raw/cha_per_cha.csv`
   post-dates them, so the "per set" normalisation (÷ 32 × 2048) assumes an
   even spread and is an upper bound on occupancy if that is wrong.

3. **`rho` is the model's only free physical parameter and it is not
   independently measured.** It is the probability that a silent clean L2
   victim releases its directory entry. `LLC_LOOKUP.SF_E` bounds it from
   above and `LLC_VICTIMS/accesses` estimates it from below; the model reports
   both next to the fitted value rather than hiding the gap.

4. **Drop is a latency threshold, not a state query.** On the host arm a
   victim demoted into the LLC scores as *dropped* (threshold ≈54 ns against a
   ≈36 ns private hit); on the device arm anything outside the DCOH scores as
   dropped. Neither equals "the directory entry is gone". `host_m` is probed
   with a load, so a line written back but left valid-clean reads as a hit and
   that arm's drop is a lower bound. The one mitigating measurement: probe1 at
   3.00 MiB/CHA is cleanly bimodal with **0–1 lines** in the 52–95 ns LLC
   band, so on this rig a killed host victim really does leave the hierarchy.

5. **The host detector has a 2.5–4.0 % false-drop floor; the device detector
   has ~0.03 %.** Measured from each cell's own `probe2` pass against its own
   threshold. At the 2.25 rung more than half the host drop is detector noise.
   The model is scored against uncorrected drops, so its low-rung host
   residual is partly this.

6. **Two of the four frozen one-shot runs did not pass
   `--host-contiguous-range`.** Run A (`20260818_042150_states_contig`) did;
   run B (`20260818_041305_states`) and `20260818_034554` did not, and
   `20260818_035121_lowrungs` is contiguous by allocator luck rather than by
   flag. Every fit here is anchored on run A and every cross-run statement
   names its runs.

7. **The closed-loop run is a different probe with a different pressure
   kernel.** `host_ws_knee_probe` uses an AVX2 body that touches each line
   twice per lap while its counter increments once, so its `host_gib_s` and
   the `t_cycle` derived from it are distorted; it also drives 32 pressure
   cores where the one-shot probe drives 31, and it does not record its
   pressure buffer's chunking at all. Cross-detector statements in stage D are
   therefore anchored on the `SF_EVICTION` rate, not on the MiB/CHA label.

8. **`h2d_per_op` at 2.75 MiB/CHA rests on 4 raw counter increments** across
   5 reps, against a background that produced 1–2 counts at rungs with no
   pressure at all. The "82×" recency ratio inherits that. 3.00 MiB/CHA (65
   counts) is the first rung whose denominator is usable, and there the
   one-shot arm is already saturated, so it yields only a floor.

9. **There is no zero-pressure control in any frozen run.** The probe supports
   a `W = 0` rung and no run used one; the `probe2` floor in blind spot 5 is a
   substitute for it, not the control.

10. **The pressure is modelled as k independent periodic streams at a common
    period with fixed random phases**, which is what 31 cores scanning private
    ranges produce at one set. `--access-model` alternatives (`shuffled`,
    `uniform`) are run as a sensitivity arm in stage E because the plan is
    right that cyclic-vs-random is the single most consequential modelling
    choice. The HW prefetchers were **not** disabled for the frozen runs, and
    the model does not represent a prefetcher at all.

11. **ED/TD is modelled as a hypothesis, not as an established structure.**
    The arm uses `[Y19]`'s Skylake-X shape (ED conflict migrates, TD conflict
    kills) with SPR's arithmetic (24 directory ways − 15 LLC ways = 9 ED
    ways). Which of the two levels the `SF_EVICTION` counter actually counts
    is unknown, and the model cannot settle it — that is what the sibling
    hardware plan is for.
