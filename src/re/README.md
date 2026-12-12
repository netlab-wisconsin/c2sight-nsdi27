# src/re — SPR uncore re-verification probes

The re-test suite for the paper background
(`doc/writing/appendix/bg_spr_coherence/re_tests/PLAN.md`).
Four binaries, all **host-only** (no BAR, no traffic generator, no
`target_hdm`); every one uses `exp_init`/`exp_finish` and supports
`--out-dir` / `--dry-run`, so `make check` smokes their argument handling
with no root and no FPGA.

## What question does this answer

The `bg_spr_coherence` background section states several uncore facts whose
sources are other SKUs, other generations, or this project's older runs.
This suite re-verifies each one on THIS machine (Xeon Gold 6438Y+):

| binary | modes | re-verifies |
|---|---|---|
| `re_cache_geom_probe` | `llc-ways` | the `1.875 MiB x 15-way x 2048 sets` LLC slice (K25) — minimal eviction-group size via the eviction oracle, no hash derivation |
| | `sf-size` | the local SF's apparent ways — sweep private-E congruent candidates against a private-E target |
| | `sf-llc-matrix` | whether the local SF and the LLC tag directory share a visible capacity pool (2-D ED × TD matrix, both target kinds) |
| | `sf-conflict-ways` | the local SF / ED APPARENT way count — per target: empty control, 5-point doubling search over linear/address-stride/random/PA orders, randomized shrink to a 1-minimal group, strong final verification (specs/local_sf_conflict_ways_probe.md) |
| `re_addr_map_probe` | `slice-scan` | the PA→CHA slice map over one 1 GiB window (single-bit delta table + XOR composition test) |
| | `set-nail` | the SF set index, by congruent-group eviction with the same-slice / same-set controls; `--pressure sf\|llc` × `--victim-state e\|llc` is the ED-vs-TD cross-type matrix |
| | `evict-dest` | **where a back-invalidated line goes** — three-way latency tier (priv / llc / dram) against the victim's own hot/llc/cold ruler, plus a shuttered `LLC_LOOKUP.{LLC_E,LLC_M,LLC_S,SF_E}` census on the same read. `--victim-state m` builds a DIRTY victim. Design doc `doc/specs/done/2026-08-23-sf-evict-destination-ds.zh.md`, results `doc/closed_issues/sf_evict_destination/` |
| | `scan-dest` | `slice-scan` then `evict-dest` (use when no `--map-in` matches this window) |
| | `xstruct` | **do the SF/ED and the LLC/TD share capacity in one set?** Install `m` LLC-resident victims (`--xs-fill shared\|demote`), then `n` congruent lines held private-E by helpers (`--pressure sf`), then time ONE victim read. x axis = `n` (eviction-set size), y = victim drop rate. Answered 2026-08-23: **no** — 25 ED + 15 TD coexist, `W_dir` = 40. Design doc `doc/specs/done/2026-08-23-ed-td-floating-ways-ds.zh.md`, results `doc/opened_issues/sf_ed_td_shared_structure.md`, analyzer `python/re/analyze_xstruct.py` |
| | `scan-xstruct` | `slice-scan` then `xstruct` (use when no `--map-in` matches this window) |
| `re_rsf_probe` | `--capacity` | the remote-HDM residency cap (threshold-crossing bracket only, never an entry count) |
| | `--step0` | Remote-SF lazy maintenance (uT/cL/hT/sT entry-lifecycle gate) |
| | `--optime` | events 29/30: stale-entry snoop + first-touch install premium |
| | `--snoop-cha` | Remote SF location: which CHAs hold the entries (distributed vs single) |
| `re_rsf_share_probe` | — | do the Remote SF and the local SF share one visible capacity pool? |
| `re_rsf_xstruct_probe` | `rsf-vs-llc` | does the Remote SF share a visible capacity pool with the LLC (cldemote victims)? |
| | `rsf-vs-hitme` | does the Remote SF share a visible capacity pool with the HitMe cache (`warm_e_fwd` entries)? |

`re_rsf_probe` and `re_rsf_share_probe` are **migrations** of
`src/experiments/remote_sf/dcoh_dir_probe.c` / `sf_rsf_share_probe.c` —
same core behaviour, new exp_* wrapper, per-mode CSV output. The old
binaries still exist and are still built; the old result dirs are indexed in
`doc/writing/appendix/bg_spr_coherence/re_tests/results_index.md`.

## Which doc owns the results

`doc/writing/appendix/bg_spr_coherence/re_tests/`:

- `PLAN.md` — the plan this directory implements.
- `results/<YYYYMMDD_HHMMSS>_spr_uncore_re/` — run output. Each run dir
  contains the per-mode `--out-dir` subdirs (`llc_ways/`, `sf_size/`,
  `rsf_capacity/`, …), each with `README.md` (exact command lines),
  `raw/run.log`, `csv/*.csv`, `fig/*.png`, `summary.md`, `verdict.json`.
- `results_index.md` — maps every old (pre-migration) result dir to its
  settled doc, so a reader can audit claims in either direction.
- `inmem_dir_prior_work.md` — the in-memory-directory prior-work digest
  (this suite deliberately does NOT re-measure it).

The analyzers (`python/re/analyze_*.py`) parse only `PT` lines and CSVs,
write the per-suite `summary.md` + `verdict.json`, and merge the final
`$RUN/summary.md` + `$RUN/verdict.json`. Run them as a **non-root** user —
matplotlib is a `--user` install.

## How to run it

Build:

```bash
make re_cache_geom_probe re_rsf_probe re_rsf_share_probe re_rsf_xstruct_probe
```

The full command list is PLAN.md §11. All probes need root (mlock, pagemap,
prefetch MSRs); the RSF probes additionally need the HDM node enumerated
and `/dev/cpu/*/msr` (`sudo modprobe msr`). The cache-geometry probes need
**2 MiB hugepages**: the pool is one line per page at a fixed offset, so
`--candidates 1024` means ~2 GiB of hugepages on `--node`. `plat_buf_alloc`
hard-fails rather than downgrading to 4 KiB — reserve more with
`echo N > /sys/devices/system/node/node<X>/hugepages/hugepages-2048kB/nr_hugepages`.

Before any run: check for other users of the machine (one process on the
TGEN/PMON at a time), and clear any leaked uncore
freeze (`sudo wrmsr -p 0 0x2ff0 0 && sudo wrmsr -p 32 0x2ff0 0`).

## Known blind spots

- **No hash derivation, by design.** All congruent grouping is the eviction
  oracle; the plan forbids implementing or reading any PA→CHA/slice hash
  formula. Same-page-offset lines share their PA set-index bits, but the
  slice hash may scatter the pool across slices — the oracle, not the
  address, decides membership, and a pool whose target slice holds fewer
  than the way count will report a short group / inconclusive verdict.
- **MEASURED 2026-08-13 ON THIS SKU (6438Y+): the same-offset premise does
  NOT hold.** The eviction cliff wanders with the physical-page lottery:
  six characterization runs gave cliffs at K=15, 16, 32, 64, <15 and none,
  with ~100 % eviction past the cliff and ~0 % before it — i.e. whether a
  candidate conflicts with the target depends on PA bits ABOVE the 2 MiB
  page offset (the set/slice hash is not the low bits), which is also the
  R25 "SPR slice hash not reliably reverse-engineered" landmine. K25's
  cldemote eviction sets worked on the 12-core 4510T; on this die the
  construction is allocation-lottery. Consequence: llc-ways / sf-size /
  sf-llc-matrix can come back INCONCLUSIVE with full curves — that is the
  machine's honest answer, not a bug (the plan's §12 anticipates it:
  "estimate >18 or large variance => inconclusive"). A 1 G-page pool
  (contiguous 2 MiB-strided candidates) sometimes rescues the oracle; it
  is not a guaranteed fix either.
- **Replacement noise at the knee.** The 90 %-of-7-probes eviction bar sits
  exactly on the pseudo-LRU way count; the llc-ways estimate can move ±1
  (the plan accepts 14..16 with a note). The analyzer's spread check flags
  targets whose shrink diverged.
- **The sf-size drop can be an L2/LLC confound.** The sweep alone cannot
  distinguish an SF back-invalidation from the holder's own L2 or the LLC
  tag directory — the helper ≤12-lines-per-set cap removes the helper-L2
  confound, but the LLC confound is what `sf-llc-matrix` exists to separate.
  A threshold ≤ the LLC ways is reported as `l2_or_llc_confound`, never as
  the SF size.
- **"Shared / separate" always means a visible capacity pool.** No probe
  here can distinguish two physical arrays from one hard-partitioned array
  (same limit as `sf_rsf_share_probe`).
- **`rsf-vs-llc` LLC victims are cldemote placeholders.** A clean L3
  placement decays under ambient pressure; the run keeps the
  window short and re-seeds every rep, but the survive% is a residency
  vote, not a count.
- **HDM absence makes the RSF probes unrunnable.** With no CXL device
  enumerated (`/sys/bus/cxl/devices` empty) `hdm_discover` fails and the
  run aborts — that is a machine state, not a bug; the cache-geometry
  probes still run.
- **The capacity verdict is a bracket, not an entry count** — unless a
  future single-CHA/IDLE counter fit reaches R² ≥ 0.8 (PLAN.md §7.1).
- **The plan's default NUMA layout assumed node 0/1 = socket 0 and node 2 =
  HDM.** This machine's topology changed (4 host nodes, SNC-style, no HDM
  node at the time of writing): pick `--node` to match the probe cpu's
  socket and pass explicit `--victim-node`/`--fill-node` values; the probes
  warn on a cpu/node mismatch.

## re_local_sf_capacity

`bin/re_local_sf_capacity --mode e-only|llc-only|mixed-matrix|cha-dist` — the
socket-wide AGGREGATE local-SF capacity + SF/LLC shared-pool sweeps
(SF_SIZE_SHARED_POOL_PLAN.md), plus the per-CHA distribution validation
(`specs/local_sf_cha_distribution.md`). Holder/helper thread pools, per-rep
clflush-reseed, CHA PMON windows (SF_EVICTION, LLC_VICTIMS,
LLC_LOOKUP.SF_E/S or LLC_E/S), arms: main / clflush / remote /
half-helper. Analyzer: `python/re/analyze_local_sf_capacity.py` (the three
capacity modes), `python/re/analyze_local_sf_cha_dist.py` (cha-dist).
Results: `doc/writing/appendix/bg_spr_coherence/re_tests/results/20260814_040348_local_sf_capacity/`
and `…/20260814_*_local_sf_cha_dist/`.

`cha-dist` mode answers "does SNC split the SF?": it runs the e-only
ladder with per-CHA deltas saved to `csv/cha_dist_node<N>.csv` (one row
per rep × CHA × event, only the socket's ACTIVE CHAs — see
`plat_cha_active_list()`), one `(node, ctrl)` pair per invocation:

```bash
sudo bin/re_local_sf_capacity --mode cha-dist --node 2 --ctrl main     --out-dir RUN/node2_main
sudo bin/re_local_sf_capacity --mode cha-dist --node 2 --ctrl clflush  --out-dir RUN/node2_clflush
sudo bin/re_local_sf_capacity --mode cha-dist --node 3 --holder-cpu 55 \
     --helper-cpus 48-54,56-63 --ctrl main     --out-dir RUN/node3_main
sudo bin/re_local_sf_capacity --mode cha-dist --node 3 --holder-cpu 55 \
     --helper-cpus 48-54,56-63 --ctrl clflush  --out-dir RUN/node3_clflush
python3 python/re/analyze_local_sf_cha_dist.py RUN
```

The analyzer merges the arms into `csv/cha_dist.csv` + a summary CSV,
computes per-event noise floors from the N_E=0 + clflush controls
(`max(100, median + 5*MAD)`), and writes the
snc_cluster / socket_spread / skewed_inconclusive verdict (§8). The
primary signal is the SF_EVICTION distribution at/above the 48 MiB cliff
(N_E = 48/52/56); CHAs are never classified by id ranges (§11).

`--victim-alloc plat|holder-thp` (default `plat`) selects the allocator
for the HOLDER's victim buffers only (`vbufE`/`vbufL`); every other
buffer (helper pressure, refs, remote) stays on `plat_buf_alloc`.
`holder-thp` = `numa_alloc_onnode` + `MADV_HUGEPAGE` + synchronous
`MADV_COLLAPSE` (with an AnonHugePages smaps check recorded in the
manifest), faulted in on the holder cpu, mlock'd and per-page
node-verified. It was built as the workaround for the 2026-08-14
pathology (results/20260814_051423_*/README.md "Machine pathology") but
the real cause turned out to be elsewhere (below) — the option is kept,
recorded in the manifest, the run header, the dry-run printout, and the
cha-dist PT info line (the analyzer echoes it in summary.md; it plays no
part in the verdict).

**Victim set-spread (the actual 2026-08-14 fix).** The victim protocol
originally read each victim at a FIXED offset inside its 4 KiB page, so
all 256 victims landed in one or two L1/L2 set patterns. On this SKU the
L1/L2 index hashes higher PA bits, so whether that stride self-evicts
depends on the physical-page lottery: the seed's own tail evicts the
seed's head, the probe reads LLC-class (~50 ns) instead of L1 (~26 ns),
and the N_E=0 control shows a ~85-100 % drop instead of ~0 %. The
05:14 node2 arms drew a page that spread; every allocation on
2026-08-14 evening drew pages that collided. The victims now use
`lf_victim_addr()`: line `(i & 63)` of page `i` — one victim per page
(offset < 4096), 64 distinct set patterns, 4 victims per L1 set. The
pressure fills and the refs are unchanged. This changes WHERE the
victims' SF entries sit (64 patterns instead of one), so pre-fix and
post-fix runs are not layout-identical — the new node2 arms were
re-run with this binary. The N_E=0 self-check remains the gate: run
`--cha-steps 0` first and require `private_drop_pct < 5` with
hot ≈ 26-35 / llc ≈ 48-60 / cold ≈ 115-165 ns refs.

Blind spots worth re-reading before trusting a number:

- **SNC cluster scope.** All buffers sit on one NUMA node, so the capacity
  is that node's CHA slice (16 of 32 CHAs on this 4-node SNC boot), not the
  whole socket. Whole-socket numbers are 2x inferences. The cha-dist mode
  exists precisely to test this claim; until it returns `snc_cluster`,
  keep the caveat.
- **The LLC-resident (cldemote) arm has no capacity boundary on this SKU.**
  The drop is 44 % at 4 MiB and plateaus at 40-60 % to 100 MiB; report the
  plateau, not a knee. Its "50 % crossing at ~5.5 MiB" is churn, not
  capacity (LLC_VICTIMS is linear from step 1).
- **The matrix model choice rests on the private surface** (the LLC surface
  is noise-dominated); the independent-vs-partial margin is thin (0.025),
  so quote the weak N_LLC tail at the private knee when quoting the model.
- **"Independent" means a visible capacity pool** — same caveat as
  `sf_rsf_share_probe`: separate arrays vs one hard-partitioned array are
  indistinguishable.
- **cha-dist helper pool size is the pressure gauge (measured 2026-08-14).**
  The cliff's SF pressure is the helpers' LIVE private-cache occupancy
  (`--per-helper-cap`, default 1.5 MiB, held in L2), not the walked
  aggregate: 31 helpers x 1.5 MiB = 46.5 MiB reaches the ~44-52 MiB cliff,
  while the spec's 15-core node3 list (22.5 MiB) never fills the SF —
  SF_EVICTION ~0 and drop 0 % to 64 MiB. The node3 mirror therefore runs
  31 helpers (cpus 32-54,56-63, holder excluded — the spec §5.2
  allowance) and its helper list is recorded in the run README. Any
  re-run must use the same helper count or the cliff moves. The node2
  arm's helpers span both SNC clusters (the spec's list) and its homing
  is still the node2 16-CHA set, so the requester does not move the SF
  entry — but a smaller single-cluster helper pool simply under-fills
  the SF.
- **CHA MSR slots 60-63 reject writes with EIO on this die** (60 CHA MSR
  slots exist, 34 are active). The kernel logs "unrecognized MSR" noise on
  stderr for every CHA program; it is benign — those CHAs read back 0 and
  are marked inactive. Do not misread the EIO spam as a PMON failure.

## sf-conflict-ways (mode of re_cache_geom_probe)

`bin/re_cache_geom_probe --mode sf-conflict-ways` — the per-set local-SF /
ED apparent-way probe after the 2026-08-13 sf-size failure
(`specs/local_sf_conflict_ways_probe.md`). It never derives or reads a
PA→CHA/SF hash: the pool is an opaque candidate set, membership in one
conflict group is decided by the eviction oracle alone, and the answer is
"a stable 1-minimal same-bucket group of size N" or an honest verdict
(`candidate_construction_failed`, `empty_noisy`, `shrink_unstable`,
`final_unstable`, `helper_l2_cap_exceeded`, `confounded`,
`aggregate_pressure_hit`, `aggregate_capacity`).

Per target: a latency ruler (hot/llc/cold, drop cut = midpoint(hot, llc),
recorded in the manifest), an empty-group control, a 5-point doubling ladder
(K = 1024, 2048, 4096, 8192, 16384 by default) over linear,
address-stride, random, and PA-sorted orders. `stride_addr(s)` is literal:
for a K-sized set the K addresses are `base + (n-1)*s*64`, with strides
`1,2,3,5,7,11,13,17,31,63,127,255,511,1023,2047,4095,8191,16383`;
K values that would run past the 1G backing page are skipped for that
stride. Then the probe runs a randomized shrink (random halves →
remove-half → quarters → single-remove passes), and a final verification
(G, random G−{x} ×8, G+junk, empty — each with a CHA PMON window of
SF_EVICTION / LLC_VICTIMS / LLC_LOOKUP.SF_E/S). Every group test is
flush-disciplined, repeated `--initial-reps`/`--shrink-reps`/`--final-reps`
times, and the helpers hold the candidates in ONE live private-E fill
window per trial (no waves — waves would turn this into an aggregate
capacity test).

The candidate pool: with `--page 1G`, candidate id *i* is line *i* inside
one 1 GiB page; address-stride orders therefore use real arithmetic address
spacing, not a permutation over a pre-sampled pool. A 1 GiB shortfall is a HARD error (no
silent downgrade); `--page 2M` is the explicit weaker fallback (one line
at offset 0 of each 2 MiB page, recorded as weaker). L2 safety (spec §10):
a helper holds at most 12 lines per SUSPECTED L2 set (identical PA[11:6] —
the true L2 hash mixes higher bits, so this is a floor, not a proof) and
1.5 MiB live; a group no assignment can hold gets `helper_l2_cap_exceeded`.
A final N ≤ 16 is `confounded` (16-way L2 is the confound floor).

LLC ways, same flow (`--candidate-state llc`): the helpers cldemote their
candidates (LLC-resident), the victim is probed LLC-resident, and the
drop cut is max(midpoint(llc, cold), `--llc-drop-min-ns`, default 130) —
the strict cut rejects the 90-110 ns slow-hit band (LLC hit + directory/
SF lookup) that faked non-reproducible ladder hits in the 2026-08-14
diagnosis. In 1G mode the victim is placed INSIDE the candidate pool
(so candidate orders pass through its hash neighborhood) and excluded
from every order; the first order is `same_2m_offset` — the old
llc-ways congruent construction inside the pool (lines sharing the
victim's PA[20:0], ceiling 512 per victim). The helper L2 caps never
apply (no private copies) and the N ≤ 16 confound floor is OFF — the
expected answer is the ~15-way LLC slice; the analyzer reads the
`candidate_state` CSV column for the same rule.
`sudo scripts/run_sf_conflict_ways.sh llc` runs the same-offset
shrink/final flow (initial-max 512, NO 96 MiB aggregate ladder) on
node 2.

Aggregate-pressure fallback (`--large-initial-max-lines N`, 0 = off): when
the per-set search fails for a target, an UNCAPPED stride ladder continues
from 16384 doubling to N (the whole-SF value is 1572864 = 96 MiB, and the
tool says so in the option help) and asks only "how much aggregate pressure
evicts the victim". With `--aggregate-shrink 1` the hit group is then
reduced: member ids `j*stride` for j < K are materialized, chunked
removals (n/16 chunks, uncapped round-robin publish) bring it down to the
fixed group bound, and the STANDARD shrink + final verification run on the
result. The helpers exceed the L2 caps on the upper rungs by design — the
whole path is aggregate, and an `ok` verdict from it is an apparent-way
claim with aggregate provenance (initial_order
`stride_addr_aggregate`), while `aggregate_capacity` means the chunked
shrink stalled at a capacity-scale group (no small core exists — the
eviction is capacity-driven, final_N carries the stalled size). Without
`--aggregate-shrink` a hit is reported `aggregate_pressure_hit` and
nothing is reduced. The suite verdict becomes `aggregate_pressure` /
`aggregate_capacity` when there are such hits and no ok targets; the
analyzer adds a per-stride knee table from the attempts CSV.

One-click run (the spec §16 campaign; checks hugepages, clears the uncore
freeze, runs the analyzer as the invoking user):

```bash
sudo scripts/run_sf_conflict_ways.sh smoke    # node2, 4 targets
sudo scripts/run_sf_conflict_ways.sh full     # node2 + node3, 16 each
sudo scripts/run_sf_conflict_ways.sh large    # + aggregate ladder to 96 MiB
```

Analyzer: `python3 python/re/analyze_sf_conflict_ways.py $RUN` (non-root;
parses only PT lines and CSVs; writes the per-arm + aggregate
`verdict.json`/`summary.md`; refuses to report apparent ways unless the
suite verdict is `ok` — ≥ 8 ok targets, modal_N > 16, no helper-L2 cap
violations, ≥ 70 % of usable targets within modal_N ± 1). The C tool's own
suite PT line uses the same rules; the analyzer is authoritative. Results
go under `doc/writing/appendix/bg_spr_coherence/re_tests/results/<ts>_sf_conflict_ways/`.

Blind spots:

- **Apparent, not true, ways.** The group is 1-minimal under the measured
  state construction, not a global minimum, and nothing here distinguishes
  SF/ED ways from any other same-bucket tracker the oracle can see. Any
  aggregate capacity inference stays `[inference]`-labelled.
- **The same-offset L2 suspicion is a floor.** The 2026-08-14 finding
  (L1/L2 index hashes higher PA bits) means two lines outside one PA[11:6]
  class can still collide in L2; the 12-per-set cap reduces, not removes,
  the helper-L2 confound. The final_N ≤ 16 confound gate is the backstop.
- **The 2M pool is weaker by design.** All its lines share one page
  offset, so the pool cannot vary low PA bits and `pa_highbit_bucketed`
  degenerates; runs on it must be read as the weaker construction.
- **Candidate lines may spread across CHAs.** Nothing here pins a group
  to one CHA/slice; a mixed group still answers the per-set question
  because the ORACLE filtered it (a foreign-slice line would not have
  passed the extension/shrink tests), but the count is not tied to one
  slice's ways.
- **The holders' own state is the ruler.** Thresholds are per-target
  hot/llc midpoints; if a target's ruler fails (llc not between hot and
  cold) the target is reported `confounded`, not guessed.
- **The aggregate ladder is capacity evidence, not a way count.** On the
  upper rungs the helpers deliberately exceed the L2 caps, large strides
  (≥ 17) run out of 1 GiB backing before the top rung, and the per-stride
  rates can differ (stride 2 stayed 0 % to 96 MiB in the 2026-08-14
  campaign — PA[6] fixed, likely only half the SF index touched). Read the
  per-stride knee table in the analyzer summary, not just the modal knee.
  The `aggregate_pressure` verdict brackets the per-cluster SF capacity
  (32-64 MiB), consistent with the cha-dist C_ED (~44-48 MiB):
  `doc/writing/appendix/bg_spr_coherence/re_tests/results/20260814_203000_sf_conflict_large_full96/`.
- **An `ok` from the aggregate shrink is still an apparent-way claim.** The
  1-minimal group is oracle-verified and the standard gates apply, but the
  start point was aggregate pressure with no L2 caps; the provenance stays
  visible (initial_order `stride_addr_aggregate`) and the same
  L2-confound floor (N ≤ 16) applies.
- **The llc candidate state measures LLC replacement, not SF.** The drop
  means the victim's LLC copy was replaced, and the same spread-group
  caveat applies: a uniform stride group stalls at capacity scale
  (W × set coverage), so the way count only comes out when the shrink
  actually reaches a way-scale core (the expected ~15-16 for the 15-way
  slice). The helpers' private caches hold nothing after the demotes, so
  there is no L2 confound in this state. The 1G same-offset ceiling is
  512 candidates per victim; if the hash spreads them, the congruent
  density may be too low to fill a 15-way set and the honest verdict is
  `candidate_construction_failed` (the paper then keeps the old
  `--mode llc-ways` 15-16 result).

## re_local_sf_silent_evict

`bin/re_local_sf_silent_evict --mode readout|calibration` — the local-SF
**clean silent-eviction readout**
(`specs/local_sf_silent_evict_readout.md`): the LOCAL-SF analogue of
`re_rsf_probe --step0`, an entry-lifecycle gate, not a capacity sweep.

The question: one core held a host-DRAM line clean-E; a later large
same-core working set silently evicted it from the core's private caches.
When ANOTHER core reads the line, does the local SF still believe the
first core may hold it? Owner + probe cores on ONE socket/SNC cluster
(default socket 1 / node 2, cpus 45/46). Per (rep, class) the owner
constructs a line state on a FRESH victim batch (one line per 4 KiB page,
line `(i & 63)` of page `i` — the set-spread layout), then the probe core
reads the batch while the PMON window brackets the PROBE READS ONLY:

```text
uT  untracked  owner never touches       -> no SF entry, memory rail
hT  held       owner read + C0 busy-wait -> entry + data copy (rail HI)
sT  stale      owner read + thrash walk  -> clean silent eviction (the ?)
cL  cleared    owner read + CLFLUSH      -> explicit-removal control
```

PMON slots: `LLC_LOOKUP.SF_E` (the spec's primary), `SNOOPS_SENT.ALL`,
`SF_EVICTION`, `LLC_VICTIMS`, socket-local sums plus per-CHA deltas
(`csv/silent_evict_cha.csv`). `--pmon-set snoop-decomp` swaps the set for
the SNOOPS_SENT umask decomposition (LOCAL / BCST_LOCAL / DIRECT_LOCAL /
REMOTE) — the diagnostic that found the two rails.

```bash
sudo bin/re_local_sf_silent_evict --mode calibration --out-dir RUN/calibration
sudo bin/re_local_sf_silent_evict --mode readout      --out-dir RUN/readout
python3 python/re/analyze_local_sf_silent_evict.py RUN
```

Analyzer verdicts: `lazy_stale_entry | eager_cleanup |
calibration_failed | inconclusive` (spec §10), decided per thrash size on
TWO rails, smallest passing thrash wins. Results:
`doc/writing/appendix/bg_spr_coherence/re_tests/results/20260815_025937_local_sf_silent_evict/`
(verdict `inconclusive`; see the run README for the full story).

Measured blind spots (2026-08-15, before trusting a number):

- **Victim count is capped by the owner's L1 hold limit on this die.**
  At `--victims 4096` the seed stream self-evicts (hT reread = cold
  110 ns, 99.9 % drop — the L1/L2 index hashes higher PA bits, so the
  victims cluster); 1024 drops to the LLC rail; 256/512 hold 100 % in L1
  (22 ns, 0 % drop). Default is 512; a bigger count must first PASS the
  calibration gate at that size.
- **`LLC_LOOKUP.SF_E` has an intrinsic fill-path baseline on this die.**
  A fresh line with NO entry reads ~0.9-1.0 SF_E/line; a held-E read
  reads 2.0; a STALE entry reads like uT (the stale hit does not count
  SF_E). The spec's "sT SF_E ≈ hT ⇒ lazy" criterion cannot fire here,
  which is why `SNOOPS_SENT.ALL` is the second rail: uT/cL fire exactly
  one snoop per line (the fresh SF insert), hT fires none (the held-E
  forward path — the owner snoop itself is not counted by this event).
- **Construction-time SF capacity churn is invisible to the window.**
  The sT thrash walk installs 8-32 MiB of its own entries under the
  closed shutter; the fraction of sT reads that then take the fresh-fill
  path grows with the thrash size (0.22/0.33/0.75), which is
  indistinguishable from eager cleanup in this design. SF_EVICTION reads
  0 inside every window.
- **SNC scope.** All buffers sit on one NUMA node, so "the local SF" is
  that node's 16-CHA cluster, not the whole socket.
- **The probe fills allocate in the LLC**, so a thrash size that leaves
  the victims' LLC copies alive (8/16 MiB on a ~30 MiB cluster LLC) pulls
  the sT latency onto the LLC rail.
- **cL is a control only if CLFLUSH cleans the SF on this die.** Measured:
  clean on the snoop rail (1.01 vs uT 1.01), dirty on the SF_E rail (0.58
  vs uT 0.90).

---

## re_addr_map_probe

`bin/re_addr_map_probe --mode slice-scan|set-nail|all` — this die's **address
decomposition**: which CHA slice a PA homes to, and which set inside that
slice it lands in. Execution of
`specs/sf_set_index_nail.md`.

### What question does this answer

Every earlier per-set attempt in this directory failed the same way: with the
address hash unknown, a random line is congruent with a victim (same slice AND
same set) with probability ≈ 1/(16 slices × 2048 sets) ≈ 1/32768, so no small
conflict group could ever be assembled and all 32/32 targets came back
`aggregate_capacity` — a capacity number, not a per-set associativity. This
probe removes the unknown:

1. **`--mode slice-scan`** measures `cha_of(pa)` inside one 1 GiB hugepage
   (which pins PA[63:30]). It flips PA[6] … PA[29] one bit at a time from the
   page base and reads the landing CHA through per-CHA PMON, building a delta
   table; then it *tests whether those flips compose by XOR* — every two-bit
   combination plus a batch of random multi-bit offsets, predicted vs measured.
   Linear means the slice becomes a pure computation for the rest of the run.
2. **`--mode set-nail`** enumerates a victim's congruent set from those
   predicates, **verifies every member by direct measurement** (so the answer
   does not inherit the model's errors), and ramps how many of them are held
   private-E on helper cores while probing the victim. Three arms, and the
   verdict needs all three: `forward` must evict, `ctrl_a` (same slice, other
   set) and `ctrl_b` (same set, other slice — Yan's Reference set) must stay
   at zero. Then a **per-bit scan** decides which PA bits are actually in the
   set index instead of assuming PA[16:6].

The deliverable is `addr_map.txt`: the `cha_of()` / `set_of()` pair, in the
format [`include/platform/plat_addr_map.h`](../../include/platform/plat_addr_map.h)
loads, so the per-set way ramp
(`specs/local_sf_conflict_ways_probe.md`
§19) can enumerate ~512 congruent lines instead of flooding 96 MiB.

### Which doc owns the results

`doc/opened_issues/spr_pa_mapping_and_llc_sf_sharing.md`
§7/§8. The first run is
`doc/writing/appendix/bg_spr_coherence/re_tests/results/20260821_215500_addr_map/`; the
mnode3 set-index run is §7.4 and
`doc/closed_issues/cha_hash_verify/README.md`.

### How to run it

```bash
make re_addr_map_probe
sudo bin/re_addr_map_probe --mode all --socket 1 --node 2 \
     --holder-cpu 32 --helper-cpus 33-63 \
     --victims 4 --ramp-max 48 --ramp-reps 31 \
     --out-dir log/addr_map/<run>
python3 python/re/analyze_addr_map.py log/addr_map/<run>     # as a NON-root user
```

Three flags exist only to make a NULL readable, and a set-nail run that
produced one should use them before it is believed:

- **the `solo` census arm** (always on) inspects a real congruent pressure line
  held by the *conductor* instead of by a helper. `SF_E = 1` there while
  helper-held lines read as misses localises the fault to the helper pool and
  nothing else.
- **the helper self-witness** (always on) has each worker report how many loads
  it actually issued in the last HOLD and time a re-read of its own first line.
  It is a HARD GATE: fewer lines loaded than asked for prints `[INVALID]` and
  every ramp and census number in that run is void.
- **`--census-holds N`** repeats the HOLD broadcast before the census read, to
  separate "the line never arrived in the helper's private cache" from "it
  arrived and aged out".

A whole `--mode all` campaign is ~10 s of wall clock. `--mode set-nail` alone
needs `--map-in <dir>/addr_map.txt` and refuses to run without it — there is no
"guess the hash" path. A 1 GiB hugepage on `--node` is mandatory and a
shortfall is a hard error: 2 MiB pins only PA[20:0] and leaves the slice bits
above it uncontrolled.

Analyzer verdicts: `address_decomposition_nailed | incomplete`, built from four
independent sub-verdicts (`slice_map`, `set_index`, `bit_scan`, `census`).

### Known blind spots

- **One 1 GiB window, one SNC cluster.** A map pins PA[63:30]; a different
  1 GiB page has different high bits and therefore a different permutation, so
  `plat_addr_cha_of()` returns −1 outside the window it was measured in rather
  than answering for an address it cannot know. "Which SNC cluster" is a
  *separate* hash on different PA bits and is not solved here.
- **XOR-linearity is a tested hypothesis, not a proof.** It is checked on all
  276 two-bit combinations and 256 random multi-bit offsets inside one window.
  (The old sentence here — "with SNC off, 34 active CHAs cannot be an XOR image
  at all" — is **wrong and retracted**: an SNC-off socket homes addresses to 32
  slices, not 34, and the scan measures 532/532 linear there too. See owner doc
  §7.3.)
- **The knee is an SF/ED occupancy count, not a physical way count.** It says
  25 congruent private-E lines evict the 26th. Whether that structure was ED
  alone or ED plus TD sharing floating ways was
  `sf_ed_td_shared_structure.md`'s
  question, and `--mode xstruct` answered it 2026-08-23: **ED alone.** The 25
  entries coexist with a completely full 15-way LLC set, so the knee is the
  ED's own capacity and nothing is borrowed.
- **`--pressure llc` (the §19.6 ED-vs-TD direction) was first exercised
  2026-08-22**, alongside a new `--victim-state sf|llc` flag that also lets
  the VICTIM be held via CLDEMOTE (needs its own drop-cut,
  `midpoint(llc,cold)` instead of `midpoint(hot,llc)`, or a still-resident
  llc-victim misreads as evicted). Full 2x2 over the same 32 targets,
  `--ramp-max 25 --ramp-reps 255` (`sf`=owned/private-E, `llc`=unowned/cldemote):
  same-type pressure evicts both ways (`sf` cand./`sf` victim: the original
  hard 25-way cliff; `llc` cand./`llc` victim: 9/32 clean cliffs at N@90%
  4-22, 5/32 partial, 18/32 flat — heterogeneous, not one step). BOTH
  cross-type directions are flat: `llc` cand./`sf` victim is 0/32 exactly
  0.00% at every N; `sf` cand./`llc` victim is 0/32, mean_of_max 0.024%
  (2 one-rep-out-of-255 blips, noise). The second cross direction was the
  needed control — a single shared array whose replacement policy just
  prefers sacrificing unowned/clean ways over owned ones (cheaper than a
  back-invalidation) would predict STRONG eviction here, since owned
  candidates should easily outcompete a "cheap" clean victim; it stayed flat
  instead, symmetric with the other direction. Controls stayed <=0.4%
  everywhere across all four sweeps. Numbers:
  `log/addr_map/llc_cross_type_sweep32_20260822/`,
  `log/addr_map/llc_same_type_sweep32_20260822/`,
  `log/addr_map/owned_cand_vs_unowned_victim_32_20260822/`. Exploratory /
  pilot-scale (no `doc/specs/` design doc was written first) — treat as a
  strong lead on Question 1 (behaviorally independent capacity pools, not
  necessarily separate silicon), not a settled result.
  **Superseded 2026-08-23 by `--mode xstruct`**, which has a design doc, fills
  the LLC set instead of using one victim, and settles the question. Two things
  to carry back to those runs: (a) their cross-type nulls were taken at
  1 + 31 = 32 occupants, *below* the 40 tags a set holds, so they could not
  have shown an effect either way — flat was not evidence; (b) their
  **same-type** `llc` heterogeneity (18/32 immovable) is very probably the
  CLDEMOTE landing artifact — how many demoted lines stick depends on how many
  congruent lines the trial CLFLUSHed first (16 → ~6, 59 → 15), and that rig
  flushed a 26-line pool.
- **The census gate needs its own MSR fd.** The census reads one line inside a
  ~µs freeze-shutter window, and a cross-cpu `/dev/cpu/N/msr` write turns into
  an IPI whose kernel cachelines are themselves LLC lookups — measured at ~15
  SF_S and ~18 LLC_S of noise per read before the local fd was added. If a
  future edit routes that shutter back through `plat_cha_shutter()`, the gate
  silently stops being a gate. The `floor` row (inspected line CLFLUSHed first)
  is what proves it is still clean.
- **Helper ramp is a barrier, not a hope.** `wspawn()` waits for every helper
  to finish `plat_cpu_pin_and_ramp()` before the first trial. Without it the
  last-spawned helpers hold lines at ~800 MHz and answer snoops at DRAM class.
- **The helper mailbox must stay `volatile`, and the reason is on record.**
  `worker_t::vic[]` is written by the conductor in `wpublish()` and read by the
  helper threads; the handshake is a `volatile` sequence number plus
  `__sync_synchronize()`. The pointee was `volatile` and the POINTER was not,
  so gcc 13 `-O2` inlined `wpublish()`, saw no read it had to honour between
  one publish and the next, and deleted the stores. No helper held anything:
  the ramp read 0 % at every N and the census reported every pressure line as
  a lookup miss — two readings that both look like real machine results. That
  cost the first mnode3 set-index run (owner doc §7.4g). The qualifier on the
  pointer plus the barrier at the end of `wpublish()` is the fix; the
  self-witness above is the guard that makes a repeat loud instead of silent.

### `--mode xstruct` — do ED and TD share capacity?

The set-exact form of Question 1, and the mode that answered it. It fills the
**TD** side of one `(CHA, set)` and then loads the **ED** side, instead of
using one victim against one pressure stream:

```bash
MAP=log/addr_map/verify100_20260822/addr_map.txt   # must match this window's PA
sudo bin/re_addr_map_probe --mode xstruct \
     --socket 1 --node 2 --holder-cpu 32 --helper-cpus 33-63 --map-in $MAP \
     --victims 32 --xs-m 1,5,10,15,16 --xs-n 0,3,6,9,12-26,28,31,35,39,43 \
     --xs-reps 255 --xs-fill shared --pressure sf \
     --out-dir log/ed_td_xstruct/rowX_shared_sf_$(date +%Y%m%d)
python3 python/re/analyze_xstruct.py log/ed_td_xstruct/rowX_shared_sf_<date>
```

~40 s per row of 32 targets. Use `--mode scan-xstruct` when no map matches.

- `--xs-m` is the number of **TD occupants** installed before the pressure,
  `--xs-n` the number of **ED occupants**; the two halves come from one
  verified congruent pool of `max(m) + max(n)` lines and never overlap.
- `--xs-fill shared` installs the victims by having **two reserved helper
  cores** (the tail of `--helper-cpus`, excluded from the pressure) read each
  line: it lands in the LLC with **no SF entry** (`LLC_E` ≈ 1.00, `SF_E` ≈
  0.00 per probe read) and it fills all 15 ways. `--xs-fill demote` uses
  CLDEMOTE from the holder instead — same answer, but see the landing artifact
  above: it only fills the set when the trial's flush is wide.
- **One victim is read per trial**, index rotating, because reading a victim
  installs its own ED entry and deallocates its LLC copy.
- Only `n <= 25` carries a verdict. Past the ED's 25-entry capacity every
  further pressure line back-invalidates an older entry, which **migrates into
  that same LLC set** (`doc/closed_issues/sf_evict_destination/`), so deaths
  there are expected under every hypothesis — they are the probe's built-in
  sensitivity control, not the measurement.
- `--pressure llc` is the positive control: TD pressure kills 7.9 % of the
  victims with 3 lines, where 25 ED lines kill 0.0 %.
