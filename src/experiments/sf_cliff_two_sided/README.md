# src/experiments/sf_cliff_two_sided — the host-SF-pressure experiments

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Two probes live here.  Both test the same mechanism from opposite sides:

- the **host victim** arm (`bin/sf_cliff_probe --mode hmc-pressure`): the
  device holds the DCOH host cache full while host footprint varies;
- the **device victim** arm (`bin/host_ws_knee_probe`): the host walks a
  per-core working-set ladder while the device's 256 KiB `RdShared` hit-loop
  is the victim.

## host_ws_knee_probe — the per-physical-core host WS knee vs a device hit-loop

### What question does this answer

Which host-side quantity sets the H2D back-invalidation rate, and at what
per-core working set does the device's cache-hit latency/bandwidth start to
move?  The ladder is **per physical core** (both SMT siblings share the same
prefix via even/odd 64 B line phases), 1 MiB → 4 MiB in 256 KiB steps, with a
never-reallocated 4 MiB per-core range, so the x axis carries the 2 MiB L2
edge and the host SF pressure on one ruler.

This is the deciding experiment named in
`doc/closed_issues/sf_cliff_two_sided/why_the_host_invalidates.md`: the
coarse 2026-08-13 data peaks at 4 MiB/core and is non-monotone; this probe
resolves the ladder at 256 KiB resolution and carries the H2D request-channel
count (`bw_h2d`) as the direct witness.

### Which doc owns the results

`doc/closed_issues/sf_cliff_two_sided/host_ws_knee_device_hit_loop_plan.zh.md`
is the authoritative plan (CLI contract, result.csv column names, rep state
machine, knee rules, sanity checks — this binary implements it).  Results go
in `doc/closed_issues/sf_cliff_two_sided/host_ws_knee.md`.

### How to run it

```bash
make tests
sudo bin/host_ws_knee_probe --bdf 0000:bd:00.1 \
    --host-socket 1 --host-ws-start 1M --host-ws-end 4M --host-ws-step 256K \
    --host-max-ws-per-core 4M \
    --host-range-policy per_core_shared_by_smt_even_odd_lines \
    --host-warmup-s 7 \
    --device-target dram:1 --device-hint shared --device-window 256K \
    --m-lat 512 --m-bw 16384 --reps 5 --pin-uncore --h2d-witness auto \
    --host-rate-gib-s -1 --host-prefetch on \
    --out-dir log/sf_cliff_two_sided/<ts>/D_host_ws_knee
```

`--host-rate-gib-s` is **required** since schema 2 (2026-09-11): `-1` with
`--host-prefetch on` is the 2026-08-14 construction; a positive value paces
the antagonist (next section).  The full sweep is ~8 min (150 cells + 455 s
of warmup; the 2026-08-14 run took 8 min 12 s).  It refuses to run
while any other device process is alive (one TGEN FSM per box),
refuses a node that is not 32 physical cores × 2 SMT, and proves the host and
device PA ranges are disjoint before the first cell.

Analysis: `python/experiments/sf_cliff_two_sided/plot_host_ws_knee.py`
produces `summary.csv`, `figure_host_ws_knee.png/pdf`, the knee text and the
plan's 8 sanity checks from `result.csv`.

### 32c1t unpaced variant (schema 3)

`doc/specs/2026-09-12-host-ws-32c1t-unpaced-ds.zh.md` owns this variant.  It
uses one verified sibling from each of 32 physical cores, scattered 4 KiB
pages, an exact-prefix walker, and the 17-point `1M…4M,4.5M,5M,6M,8M` ladder.
The worker reads every 64 B line exactly once per lap, including an unroll
tail; schema-3 `host_load_gib_s` and H2D fields use a post-warm measured
window.

```bash
make host_ws_knee_probe
python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_32c1t.py --dry-run
sudo python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_32c1t.py --smoke
sudo python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_32c1t.py --cha-pass
```

The campaign takes `log/gdir_bw_lat/.rig.lock`, writes under
`log/sf_cliff_two_sided/<stamp>_32c1t_unpaced/`, and refuses concurrent
hardware ownership. `--dry-run` is safe without root or FPGA.

`--cha-pass` now appends the six-point CHA measurement inside the **same
probe process and allocation**, using `--cha-witness-pass`. Its original
rows have `_cha` arm suffixes; the driver also exports a derived
`cha_witness/result.csv`. Measured-window host/H2D statistics and BSTAT
statistics are reduced by device mode, so serialized requests never dilute
the bandwidth cell's miss proxy, wall throughput, or AXI mean latency.
Run `report_host_ws_knee_32c1t.py <campaign>` for the mode-separated table,
solo-relative bandwidth rule, and all measurement gates.

The production AVX block in `hwk_walk.h` is exercised by
`tests/unit/test_hwk_walk.py` against real guard pages and full-prefix
checksums. Schema 3 fixes the old load-count/stride mismatch; historical
host GiB/s values must not be used as matched-load controls for this kernel.

### Known blind spots

- **Warmup is a fixed 7 s per W point, not a steady-state detector.**  A
  slow-evicting structure could still be settling when the cells run.  The
  cells themselves are bracketed by per-worker progress counters; a W whose
  workers are not moving reads `host_gib_s ≈ 0` and should be distrusted.
- **The `lat` cell serializes the device** (TGEN_MODE_SERIALIZE), so its
  latency is one-op-in-flight — the right instrument for a snoop-exposed
  cost, but not comparable to the `bw` cell's open-loop number.
- **Per-worker `lines` count every line read, including partial laps** (a
  park lands mid-lap).  The host GiB/s witness is a bracket over the whole
  cell (cold + warm + measured), so it includes the flush phases — read it
  as "the workers were running", not as a per-mode host rate.
- **H2D counts bracket the whole cell too** (cold + warm + measured).  The
  plan accounts for this by comparing co-vs-solo per W, and the warm pass
  itself also generates hits on shared lines; only the *delta* between
  adjacent W points is attributed to the extra host footprint.
- **The result.csv columns are the plan's exact contract** — do not add or
  reorder columns without updating the plan and the Python reader.  Schema 2
  (2026-09-11) appended six columns after `notes` and renamed none; schema-1
  files read as unpaced.
- **The device cells use the same `bw_dev_stream` engine as `bw_run`**: the
  two-port bitstream's BSTAT identity checks apply, and `--ports` is
  hard-wired to 1 (the plan's device cells are single-port; the co/solo
  ratio is the quantity of interest).

### The paced variant (schema 2, 2026-09-11)

#### What question does this answer

The 2026-08-14 ladder let the 64 workers run free, so every step of W also
changed how fast the host issued: the aggregate read rate falls about 4.5x
from the L2-resident end to the top of the ladder.  Two independent
variables sat on one x axis.  The paced variant holds the antagonist at ONE
aggregate offered rate — `--host-rate-gib-s R`, R/64 per worker, through
L0's issue-paced bucket (`include/platform/plat_pace.h`; one token = one
8-line unrolled iteration, debt rebased, not banked) — and turns the
antagonist CPUs' HW prefetchers off.  W is then the only variable.  It asks:
does the device hit-loop's latency still leave its rail at the same per-core
W, and does the size of the damage follow the offered rate?

#### Which doc owns the results

`doc/opened_issues/fixed_rate_ws_rerun/README.md`,
Part A.  Methodology:
`doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md`;
it overrides the 2026-08-14 plan for the offered rate and the prefetcher
state only.

#### How to run it

```bash
make host_ws_knee_probe
python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_paced.py --dry-run
sudo python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_paced.py \
    --bdf 0000:bd:00.1 --rates 192,96 --with-chapmon
```

The driver runs, in this frozen order: A0 (unpaced, prefetch off, W = 4 MiB
only, 3 reps: the admission floor), A1 (unpaced, prefetch ON: the 2026-08-14
construction, the bridge), A1b (unpaced, prefetch off), A2 (paced 192 GiB/s:
the main figure), A3 (paced 96 GiB/s), A4 (A2 again with `--cha-pmon`).
About 45 min.  It REFUSES when the rig flock is held or any probe or campaign
driver is alive, when 0x1a4 is not 0x20 on every cpu as found, and when a
`TGEN_PW_WSTRB` bank is not all-ones.  After A0 it refuses any rate with
R/64 > 0.80 x the median slowest-worker rate; it never lowers R itself.
Output: `log/sf_cliff_two_sided/<stamp>_paced/`, one run directory per step
plus `campaign.json` (argv and rc of every step, the admission certificate,
each run's sanity checks, the `saturated` counts, the 0x1a4 record).

Per cell the probe writes `host_rate_ratio = host_gib_s / R`,
`host_min_worker_ratio` and `rate_ok` (ratio in [0.95, 1.05], slowest worker
>= 0.90 of its share, no stuck worker).  `host_saturated` is decided by the
driver against A1b and rewritten into the paced run's `result.csv` (the
probe's copy stays in `raw/result.csv.asrun`).  `plot_host_ws_knee.py` adds
checks 9–11 (every paced co cell `rate_ok` or saturated; aggregate spread
across W <= 1.10; the admission certificate in the manifest).  Check 12
(A1's knee inside the 2026-08-14 band) only warns.

#### Known blind spots (spec §10.1 and §10.2)

1. **The offered load is fixed, not the achieved rate.**  In a `saturated`
   cell the host cannot keep up, `achieved < offered`, and the latency there
   is the row's latency at its own ceiling, queueing included.  It may not
   be read as "the capacity latency at a fixed rate".  The hollow marker is
   that warning.
2. **The pacer waits for a token with `_mm_pause`.**  A paced core is busy
   waiting, not idle, so there is no idle-neighbour turbo artifact; but its
   loads leave as periodic 8-line bursts, so the L1/L2 miss timing differs
   from a free-running core.  Nothing here measures more than the core
   clock to prove this harmless.
3. **The token size sets how smooth the offered load is.**  8 lines are
   released at once, so below the microsecond scale the load is a burst.
   The victim's latency is ns-scale and can see it.
4. **One boot, one campaign.**  Fine structure does not reproduce across
   boots (`host_ws_knee.md` §6.2).  Quote the knee band and whether paced and
   unpaced share it, not the shape of every point.
5. **The prefetcher state differs from the 2026-08-14 figure.**  That run
   left the antagonist's prefetchers ON (the manifest did not record it and
   the probe never disabled them); the new main ladder has them OFF.  A1 is
   the only ladder built like the old figure, so every "old vs new agrees /
   disagrees" sentence must cite A1, never A2.
6. **`host_gib_s` counts lines the workers read**, not LLC misses or iMC
   CAS.  "The offered rate is fixed" proves the demand-load rate is fixed,
   not the DRAM traffic.
7. **The H2D count brackets the whole cell** (cold + warm + measured), as
   before.
8. **One port, one hint (`RdShared`)**, as before.
9. **Only two rates.**  "The knee position does not depend on the rate"
   covers 96–192 GiB/s at most.  A higher rate first hits the per-worker
   ceiling at the top of the ladder; A0's admission exists for exactly that.
10. **The H2D witness can go dead with no error.**  It reads two perf
    uncore counters (`uncore_cxldp`, `uncore_cxlcm`).  On 2026-09-11, after
    another tenant's PMON run, both read exactly 0 in every cell of a
    two-step campaign while every other column looked normal.  The probe's
    preflight clears the global PMON freeze (MSR 0x2ff0), so that was not
    the cause.  The driver now stops after A0 when both counters read 0 in
    every A0 `co` cell.  A partly dead witness (one counter, or some cells)
    is not caught; the analyzer's check 6 is the only other signal.
11. **The page policy decides how much of the SF the prefix can use (spec
    rev 4).**  With 2 MiB pages (`--host-page 2m`, every run before rev 4)
    each core's first 2 MiB is one page, and the measured CHA hash sends one
    SF set of one 2 MiB page to only 16 of the 32 slices.  When the pool is
    physically contiguous, all 32 first pages land in the same half and the
    SF fills at about half its capacity.  Those knees follow the pool's
    layout, which runs before rev 4 did not record.  `--host-page 4k` (the
    driver's default since rev 4) scatters 4 KiB pages;
    `python/experiments/sf_cliff_two_sided/sf_pair_occupancy.py` recomputes
    each W's (slice, set) coverage from `raw_data/host_pages.csv`.
12. **4 KiB pages add L2 page colouring.**  The per-core L2 set is PA[16:6]
    too, and PA[16:12] of a 4 KiB page is random, so some of a core's L2
    sets overflow 16 ways before W reaches 2 MiB/core: the host's own L2
    edge is soft, and the x axis no longer lines up exactly with the 2 MiB
    L2 reference line (`l2_over_frac` in `analysis/pair_occupancy.csv`).
    The 4 KiB TLB cost is not measured.

## sf_knee_lifetime_clst_probe --variants — the one-shot victim matrix

### What question does this answer

When the host SF runs out of capacity, WHICH victim does it drop first?  One
cell per (W rung, variant); the pressure side is byte-identical across
variants, so the only moving part is the victim itself:

| variant | who holds the victim | seeded by | ends in | tracked by |
|---|---|---|---|---|
| `device_s` | CXL device (DCOH host-mem cache) | TGEN RdShared | S | SF |
| `device_e` | CXL device | TGEN RdOwn | E | SF |
| `host_e` | one holder core | load | E | SF (ED) |
| `host_m` | one holder core | store | M | SF (ED) |
| `host_llc` | **nobody** — the LLC | load + `CLDEMOTE` | E | **LLC (TD)** |
| `host_s2` | holder + co-holder | two loads, two physical cores | S | **LLC (TD)**, plus private copies |

Background on what ED and TD are, and on how much of that picture this project
has actually measured, is in
`doc/manuals/ed_td_two_trackers.md`.

Three axes, each isolated:

- **identity** — `device_e` vs `host_e`: same state, same sharer count,
  different agent kind.
- **state** — `host_e` vs `host_m`: a dirty victim costs a writeback to evict.
  Settled null 2026-08-18 (§6.6 of the owning doc); kept as a running control,
  and note the SF cannot see the difference anyway (`SF_E` merges E and M).
- **residence** — `host_e` vs `host_llc` vs `host_s2`: which *structure* holds
  the entry.  Added 2026-08-18 for
  `doc/opened_issues/sf_ed_td_discrimination.md` Phase 1.  Per `[Z24]`'s
  allocation rule a private E/M line is tracked by the SF and is not in the
  LLC, while a line that is S in >= 1 private cache is inserted into the LLC and
  its SF entry is freed.  `host_llc` changes residence WITHOUT changing sharer
  count; `host_s2` changes it BY changing sharer count.  The pair separates
  residence from sharer count if the two disagree.

Every cell: cold purge -> seed -> exposure under the same host WS pressure ->
park -> two per-line probe passes (probe2 is the hit reference).  The holder's,
co-holder's and witness's SMT pairs are excluded from pressure in EVERY
variant.

### Two phases run before the ladder, and the ladder is worthless without them

**Phase 0a, `--band-cal`** measures what a private hit, an LLC hit and a DRAM
read cost *in this run*, then puts the two band cuts at the geometric midpoints
and writes them to the manifest (`band_ref_*_ns`, `band_t_pl_ns`,
`band_t_ld_ns`).  It is also the **CLDEMOTE gate**: `cldemote` is
architecturally a hint, and a part that drops it leaves the line in the L2, so
the LLC reference collapses onto the private one.  `cldemote_lands=false` in the
manifest means `host_llc` is not an LLC victim and every `host_llc` number in
that run is meaningless.

**Phase 0b, `--census`** is the construction gate.  It builds each victim and
then has a **third party** — the witness core, which holds none of the victim —
read the window once with `LLC_LOOKUP` open.  Where the lookup hits is where
the entry lives:

| victim | expected | measured 2026-08-18 (per line) |
|---|---|---|
| `host_e` / `host_m` | SF | `SF_E` 1.00, LLC ~0, witness 100 ns |
| `host_llc` | LLC | `LLC_E` 1.03, SF ~0, witness 58 ns |
| `host_s2` | LLC | `LLC_E` 1.00, SF ~0, witness 58 ns |
| `device_s` | SF | `SF_S` 1.02, witness 404 ns |
| `device_e` | SF | `SF_E` 1.14, witness 404 ns |

The witness **must** be a third core.  Using the co-holder fails for `host_s2`,
because the co-holder is itself a sharer: it hits its own L1, the CHA never
sees the lookup, and the census reads 35 ns with ~0 counts (measured, then
fixed, 2026-08-18).

### Which doc owns the results

`doc/opened_issues/local_sf_capacity_cross_rig.md` (§4.4.2, the
device-vs-host victim-selection gap) and
`doc/opened_issues/sf_ed_td_discrimination.md` (the ED-vs-TD discrimination
that closes it).

The `--pressure-mode` / `--prefill` / `--census-target` axes belong to a
different question and a different document:
`doc/opened_issues/sf_ed_td_shared_structure.md` — are ED and TD hard
partitions, do they share F floating ways, or are they one unified tag pool?
Methodology, hypothesis space and verdict table:
`doc/specs/done/2026-08-18-ed-td-shared-structure-ds.zh.md`.

### How to run it

```bash
sudo bin/sf_knee_lifetime_clst_probe --bdf 0000:bd:00.1 \
    --host-node 1 --host-mem-node 1 --host-socket 1 --device-node 1 \
    --host-page-size 1G --host-contiguous-range \
    --host-max-ws-per-core 3677K \
    --host-ws-list 0,1130K,1413K,1696K,1979K,2262K,2545K,2828K,3111K,3394K,3677K \
    --victim-window 256K --exposure-s 5 --reps 3 --cal-reps 3 \
    --variants device_s,device_e,host_e,host_m,host_llc,host_s2 \
    --no-prefetch --pin-uncore \
    --out-dir log/sf_ed_td/<ts>
```

Analysis: `python/experiments/sf_cliff_two_sided/analyze_sf_ed_td.py <run_dir>
--plot <run_dir>/curves.png` writes `analysis.txt` next to the data.

Three flags are not optional for sub-capacity work:

- **`--host-contiguous-range`.**  Measured 2026-08-18: the same ladder on a
  fragmented pressure buffer (64 x 2 MiB PA chunks) produced **310x fewer SF
  evictions at 2.75 MB/CHA** than on one contiguous 128 MiB run, at identical
  achieved host bandwidth.  The SF set index PA[16:6] is inside a 2 MiB page
  offset and so is layout-invariant, but the PA->CHA hash reads higher bits, so
  fragmentation reshapes the per-CHA load — and below capacity the eviction rate
  lives in that distribution's tail.  `--host-page-size 1G` makes contiguity a
  property of the allocation instead of a hope.
- **`--no-prefetch`.**  The pressure walk is a sequential stream, so the HW
  prefetchers change both how much of W is resident and how fast the stream
  cycles.  Runs before 2026-08-18 did not record MSR 0x1a4 at all and cannot be
  compared; this flag disables the prefetchers per core and the manifest records
  `msr_1a4_before_run`.
- **`--host-ws-list` must start at `0`.**  W=0 runs the full exposure with the
  workers parked: it is the per-variant floor.  `host_llc` needs it most — a
  clean LLC line has no owner defending it, so ambient traffic erodes it
  without any pressure at all, and an uncorrected `host_llc` curve charges the
  pressure for that.

### The cross-prefill axes (`--pressure-mode`, `--prefill`, `--census-target`)

Added 2026-08-18 for `doc/opened_issues/sf_ed_td_shared_structure.md`.  The
idea is a **cross-prefill matrix**: fill one tracker, then beat on the other
with a stream that installs into the other one ONLY, and watch how the
victim's 50 % crossing moves with the prefill level.  A hard partition
predicts no movement; one unified pool predicts −1 way per way; F shared
floating ways predicts −F/15.

This only works with a **one-sided pressure source**.  If the beating stream
also installs into the structure being held, ordinary capacity competition
evicts the prefill set either way, and the run discriminates nothing.  That
is what `--pressure-mode` and its Phase-Q qualification exist for:

| `--pressure-mode` | installs into | bet |
|---|---|---|
| `read` (default) | **both** | none — the legacy stream, byte for byte, and the baseline every historical rung was measured with |
| `demote` | LLC (TD) only | the blocked-CLDEMOTE recipe, already validated by the `host_llc` seed |
| `block_cycle` | SF-**heavy** | same LLC installs per line per lap as `read`, but the lap rate is throttled by in-block L2 hits |
| `nta` | SF only, IF the bet holds | an NTA fill lands in L1 and its victim is not inserted into the LLC — **unverified on this part** |

`--prefill {llc,sf_stale}` fills the other side, using the same worker pool on
a third PA-disjoint buffer: `llc` walks it with `demote` (LLC-resident, no
private owner), `sf_stale` walks it with `read` and parks (the lines fall out
of the L2 silently, the SF entries stay).  The prefill phase runs after the
victim seed, before the exposure, and **outside the CHA shutter**.

`--census-target {victim,pressure,prefill}` picks what the census samples:
`victim` is the per-variant construction gate above; `pressure` and `prefill`
write `raw/census_stream.csv` instead, one row per sample, carrying both the
third-party-read channel mix AND `SF_EVICTION` / `LLC_VICTIMS` over the build
window.  A `pressure` census emits a `read` reference row at every W as well,
because `block_cycle`'s relaxed bar is a **ratio** against it.

`--no-device` runs all of this without the FPGA — no BAR, no TGEN, no CLST,
no H2D — so the host-only arms can run on socket 0, away from the DIMMA1 that
has hard-reset this box three times, and without holding the FPGA singleton.
The victim moves to `--host-mem-node` and the cold purge becomes a host
CLFLUSH pass; the `device_*` variants are refused.

### Known blind spots

- **`sf_stale` prefill survival CANNOT be read by latency or by census.**  A
  witness read of a dead line is a **fill**, and `LLC_LOOKUP.SF_E` carries a
  ~1/line baseline on this die's fill path
  (`ed_td_two_trackers.md` §9-3),
  so "the entry is still there" and "the entry is gone and this read is a
  fill" both read 1.0.  The probe therefore does not read an `sf_stale`
  prefill at all — reading it would refill the entries the next cell needs to
  find stale — and leaves `prefill_frac_*` empty.  Its survival signal is
  `cha_exp_sf_evict` over the exposure window.  The latency bands are valid
  only on the LLC side (58–61 ns alive vs ~130 ns dead).
- **The `demote` pressure stream's dose unit is `LLC_VICTIMS`, not seconds.**
  A CLDEMOTE stream moves far less bandwidth than a read stream, so a
  five-second exposure is a different dose in the two modes.  Compare across
  `--pressure-mode` only at MATCHED counter dose.
- **`block_cycle` is SF-*heavy*, not SF-pure.**  Its residual LLC install is
  one per line per lap and never reaches zero; its Phase-Q bar is relaxed to
  "LLC installs down ≥ 10× versus `read` at the same W", and any result taken
  with it must say ED-heavy.  The verdict table reads the SLOPE of the
  crossing against prefill, which a constant residual floor does not move.
- **`nta` is a bet on unverified semantics.**  No NTA-load precedent exists
  in this repo (the bandwidth side has NT *stores* only), and SPR's L3 is
  non-inclusive.  Phase Q qualifies it or it is discarded; a failing Phase Q
  is a result, not a bug.
- **The prefill sample is destructive and is ~0.4 % of the footprint.**  Each
  cell takes a fresh 4096-line slice, spread across every core's active
  window rather than taken as one contiguous run (a contiguous 4096 lines is
  256 KiB — less than one core's slice — and would report one core's private
  cache).  The result is a PROPORTION, not a census.
- **The crossing's ABSOLUTE position moves with `--host-max-ws-per-core` and
  with the buffer allocation** (`sf_ed_td_discrimination.md` §7.6 endnote).
  Every prefill level of one arm must therefore share the same stride and the
  same pressure buffer, and the verdicts read the SLOPE, never the absolute
  position.
- **Band calibration and the victim census run BEFORE the ladder, with no
  prefill in place.**  That is deliberate: they are references, and a
  reference measured against a prefilled LLC would drift with the very axis
  being swept.  It is safe because neither reference changes — a victim line
  that is LLC-resident still reads at LLC latency whether or not other lines
  are also resident.  It does mean `cldemote_lands` and the census verdicts
  certify the *construction*, not the construction-under-prefill.
- **`--pressure-block` and `--prefill-block` are separate on purpose.**  The
  two blocked walks want opposite sizes: a CLDEMOTE block must be small
  enough that every line is still in the core when its demote pass runs
  (≤ 256 KiB, `bw_host.c:318`), while `block_cycle` wants a block as big as
  the L2 allows, because the in-block L2 hits are the whole mechanism.  Arm E
  pairs `--prefill llc` with `--pressure-mode block_cycle`, so one shared
  knob would have demoted the prefill in 1 MiB blocks and quite possibly
  placed nothing.  `--pressure-block auto` resolves per mode; the prefill
  block defaults to 64 KiB and refuses above 256 KiB.
- **An `sf_stale` prefill census prints `UNREADABLE`, not PASS/FAIL.**  That
  is the same blind spot as the survival readout: the witness read of a dead
  line is a fill, and both cases come back at 1.0.  Only the build-window
  `SF_EVICTION` beside it answers anything.  A PASS there would be
  unfalsifiable.
- **The victim census still counts its own output array.**  `census()` opens
  the CHA shutter around the witness pass, and `holder_do()` pre-warms the
  16 KiB output array *inside* it — ~256 cold lines against a 4096-line
  denominator, i.e. a common-mode ~0.06 `LLC_LOOKUP`/line offset on every
  victim census row ever taken.  It is small next to the ~1.0/line the census
  reads, and it is left alone so the 2026-08-18 numbers stay comparable.  The
  Phase-Q stream census does NOT carry it: its arrays are six times bigger
  (~0.37/line, against a criterion whose other-side bar is 0.10), so it warms
  them on the witness core outside the shutter first (`HCMD_WARM_ALT`).
- **`--prefill` needs a second hugepage.**  The prefill buffer is a separate
  `bw_alloc` at `--host-page-size`, so with `--host-page-size 1G` a run needs
  two 1 GiB pages, not one.  It refuses rather than silently falling back.
- **`probe_hit_rate` is the WRONG metric for `host_llc`.**  Its cut is "still in
  the holder's private cache", and an LLC-resident victim is by construction not
  private, so a fully surviving `host_llc` window scores ~95 % dropped
  (measured: 0.048 hit rate with 0.94 of lines sitting in the LLC band).  Use
  `drop_resident` / `frac_dram`, which mean the same thing for every host
  variant.  `probe_hit_rate` is kept because it is what §6.5/§6.6 published and
  what the device arm still uses.
- **probe units differ per arm** (`probe_unit` column): device probes are PLD
  cycles (2.5 ns), host probes are TSC ns.  The ns band cuts do not describe the
  device arm, so its band columns are empty.  Compare drop RATES across arms,
  never latencies.
- **The pressure stream is clean reads in every variant, on purpose.**  Making
  the pressure dirty would change install cost, writeback traffic and
  LLC_VICTIMS composition at the same time, and no single-variable reading would
  survive.  Pressure state is a separate experiment, not a variant here.
- **`host_m` probes with a LOAD, not a store**, so an M line still reads as a
  private-cache hit; the arm measures whether the M line survived, not whether
  it stayed dirty.
- **`device_e` uses RdOwn, which lands the device in E, so the CLST
  `dev_i_to_s` witness is blind there**; the code falls back to `dev_events`.
- **`LLC_LOOKUP.SF_E` carries an intrinsic ~1/line baseline on this die's
  memory-fill path** (measured 2026-08-15, `re_local_sf_silent_evict`).  The
  census reads freshly constructed, resident lines, so its counts are hits and
  not fills — but do not reuse the census encoding on a window that is being
  filled during the shutter.
- **On socket 1 the SF tracks the CXL device as a local agent**, so an SF hit
  means "some socket-1 agent held it privately", core OR device.  The census's
  `dev` expectation is therefore written as "reads as sf", not as a separate
  structure.
- **The census is destructive to the state it measures** — the witness read
  demotes an E line to S and pulls it into the LLC.  That is why it is its own
  phase before the ladder and never runs inside a ladder cell.
- **CLST columns are device-arm-only signals**; on the host arm every CLST delta
  should be ~0 and a nonzero one is flagged `warn_host_arm_saw_dev_beats`.
- **The CLST capture control did not fire in the 2026-08-18 runs.**
  `clst_capture_eff` read 0.000000 in all 462 cells of the three `log/sf_ed_td/`
  runs, and `control_clst_host_s_to_i` was 0 in every device cell despite
  `--control-lines 1024`.  Nothing rejects on that, and on the host arms EVERY
  CLST counter is 0, so `warn_host_arm_saw_dev_beats` cannot tell "the device
  never touched the window" from "the monitor recorded nothing".  The drop
  metric never uses CLST, but do not quote the CLST columns from those runs.
- **Runs before 2026-08-18 06:30 carry a probe warm-up artifact worth ~6 points
  on every host cell.**  The per-line output array is 16 KiB of cold lines, and
  the store that records a sample stalls the timed load after it, so the first
  ~1500 of 4096 visits read inflated — the same 256 lines every time.  The probe
  now pre-touches the array. For historical host runs, the correction
  replayed `shuffle_u32` with seed `0x535f6c696665`, skipped the first
  1536 visits in that order and counted `probe1 > band_t_ld_ns` in
  `raw/*.lat.csv`. For each variant the median drop fraction d at each
  working set was normalized by its zero-pressure median d0 using
  `(d - d0) / (1 - d0)` clipped to [0, 1]. This requires a valid band cut.
- **One exposure is one integration window**, not a rate: a drop difference
  between arms mixes eviction-rate and victim-selection effects.  Sweep
  `--exposure-s` for the rate axis.
- **Three physical cores leave the pressure set** (holder, co-holder, witness),
  unconditionally, so the pressure topology does not depend on `--variants`.
  That makes the MB/CHA axis `W x 29/32` here versus `W x 31/32` in the
  2026-08-18 §6.5/§6.6 runs — within-run comparisons are unaffected, cross-run
  ones must renormalise.
