# host_directory — the host's own coherence bookkeeping

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## 1. What question does this answer?

Where does the host record **who else holds this line**, what does consulting
that record cost, and can the host run out of room to record it?

Three structures, and these four probes are about them:

- the **in-memory directory**, stored in the home DRAM's ECC bits, written by the
  home agent when a remote agent installs a copy;
- the **HitMe cache**, a per-CHA SRAM directory-cache that sits *in front of* the
  in-memory directory and answers for remote-socket state without a DRAM trip;
- the **snoop filter**, the per-CHA record of which lines *this socket's own
  cores* hold in their private L1/L2 — the structure the CXL device is also
  registered in.

| probe | question |
|---|---|
| `hitme_dir_probe.c` | Does the FAST host-S read corner (`S0.S0_S.S1_R`, ~119 ns) **HitMe-hit** at its home while the SLOW one (`S1.S1_S.S0_R`, ~154 ns) misses? Per-CHA PMON with a freeze shutter around each read sweep, summed over the home socket. A second pass re-runs the same seeding with the TOR residency triple to get `R_home_ns = (occ/ins) / uncore_GHz`. |
| `hitme_warm_cold_probe.c` | Can we put the HitMe cache into a **known hit** and a **known miss** state on demand? Intel documents the counters but not the entry-state transitions, so this enumerates candidate build sequences and lets `HITME_*` decide which ones work. `--step1` then runs the proven warm/cold pair interleaved and adds the home memory-path passes (M2M `IMC_READS` / `PREFCAM_*` / `DIRECT2UPI_*` plus iMC `CAS_COUNT`). |
| `hitme_warm_cold_probe.c --pmon-smoke` | Is the **PMON oracle** a stable HitMe discriminator, before any HitMe capacity/ways probe? Four cases — A warm remote read, B cold remote read (CHA pass `HITME_LOOKUP`/`HITME_HIT`/`DIR_LOOKUP`/`CLOCKTICKS` + an EQ pass `SNOOPS_SENT`/`OSB.LOCAL_READ`), C/D local dir-gating warm/cold (plus a memory pass: M2M `IMC_READS`/`PREFCAM_*`/`DIRECTORY_LOOKUP` + iMC `CAS_COUNT`) — each a WORK−IDLE window over the probe loads only. The §8 verdicts gate the §6 mini pressure ladder (V=64 victims, candidate ladder 0…65536). Plan: `doc/specs/done/2026-08-16-hitme-pmon-smoke-ds.zh.md`. |
| `hitme_warm_cold_probe.c --hitme-size` | Where is HitMe's **visible capacity shape**? Stage A: per (address family, candidate arm, N, trial) — fresh victim slice `warm_e_fwd`, warm N candidates, probe once. 9 families (`linear_4k`, `same_4k_offset`, `same_2m_offset` sparse, `stride_1/2/4/8/3/17`), 3 arms (`alloc_fwd`/`noalloc_dram`/`home_touch_kill`), §4.7 verdicts on per-trial medians. `--target-cha >= 0` adds Stage B: two pool calibrations (candidate family + one-per-page victim pool) attribute each line's home CHA via `plat_cha_snap_slot`, then filter to the bucket. Output: `csv/hitme_size_sweep.csv` (+per-CHA +per-trial), `summary.md`, `verdict.json`; analyze with `python3 python/re/analyze_hitme_size.py <run-dir>`. |
| `hitme_warm_cold_probe.c --hitme-ways` | Is there a small **same-home-CHA conflict group** (apparent ways)? Stage C: needs `--target-cha >= 0`; initial K ladder search (evict = hit ≤0.50 ∧ dir ≥0.50), seeded deterministic shrink (halves, then single-remove), §6.3 verification battery (empty / G / sampled G−{x} / G+junk / noalloc control). Verdict `ok` only for a small 1-minimal group below `min(65536, K_first/4)`; otherwise `aggregate_capacity` at best. Output: `csv/hitme_way_{targets,attempts,final}.csv`, `summary.md`, `verdict.json`. Superseded for the ways question by `--hitme-setxways` below. |
| `hitme_warm_cold_probe.c --hitme-setxways` | How many **same `(CHA, set)`** lines does it take to displace one warm HitMe entry? Stage D: one 1 GiB hugepage, the PA→CHA delta table re-measured in that window, then every candidate enumerated with `plat_addr_cha_of()` + `plat_addr_set_of()` so it shares BOTH the victim's home slice and its `PA[16:6]` set — a congruence density of 1 instead of `--hitme-ways`' ~1/32768. Adds the mandatory **build-window CHA witness** (a second PMON window around the candidate build itself) and reads the victim oracle at the victim's OWN slice instead of as a 32-slice sum. Controls: `noalloc_dram`, `same_cha_other_set`, `same_set_other_cha`, empty group. Plan and results: `2026-08-22-hitme-setxways-reduction-ds.zh.md` / `doc/closed_issues/hitme_setxways_reduction/`. |
| `hitme_warm_cold_probe.c --hitme-remote-m` | **Can the HitMe question be asked with the HOME socket doing the probing, so the latency channel is alive and the home local SF is not pressured by the construction?** v2 of the construction. v1's `warm_e_fwd` probes from the *remote* socket (a hit saves nothing, so there is no latency evidence) and touches every candidate with a home core first (so the K candidates pressure the home socket's local SF at the same time as HitMe, and no v1 control separates them). This mode moves the timed load to the home socket and rebuilds the victim/candidate from the remote side. Phases: **P0** three go/no-go gates plus two allocation-side diagnostics, **P0.5** re-calibrates the build-window witness event (v1's `TOR_INSERTS.IA` cannot be inherited), **P1** the candidate self-oracle (the only allocation-side evidence — `HITME_UPDATE` is dead on this part), **P2** the latency channel under DRAM pressure, **P3/P4** the setxways and maskscan shapes with the construction swapped. Plan and results: `2026-08-22-hitme-remote-m-oracle-ds.zh.md` / `doc/closed_issues/hitme_remote_m_oracle/`. |
| `hitme_warm_cold_probe.c --hitme-maskscan` | **Which set-index bits does the conflict relation actually distinguish?** Stage E. The setxways run proved that same-`(CHA, PA[16:6])` lines conflict and that `set + 1024` lines do not, but it never proved the structure HAS sets, nor that `PA[16:6]` is its index — that is the LLC/SF index on this die, and reusing it was a hypothesis. This mode reuses the whole setxways construction and sweeps an 11-bit **flip mask** `m` over the set index: victim at `tset`, candidates at `tset ^ m`. Conflict survives ⇒ `m` is in the kernel of the index function; conflict gone ⇒ `m` separates two classes. Each flat flip arm is backed by a **self arm** (victim *and* candidates in the flipped bucket) so a flat result cannot be a broken bucket. Phases: single bits → pairwise XOR (folding) → random multi-bit → a second basepoint → high-K `noalloc` attribution. Reports **apparent conflict classes** = `2^rank`, and only when the XOR-closure and two-basepoint checks both hold. Plan: `2026-08-22-hitme-class-maskscan-ds.zh.md`. |
| `hitme_warm_cold_probe.c --hitme-setcount` | **How many apparent conflict classes does one CHA hold?** Stage F — the other half of `ways x sets`. Three phases close the interval the maskscan left open. **A** scans `PA[29:17]`, the bits ABOVE the set index that every earlier bucket held nearly constant: for each bit, a `flip` arm (candidates in the other half of that bit, same `(CHA, PA[16:6])`) against a `self` arm (candidates in the victim's own half) that is the positive control making a flat flip arm readable; `A0` re-runs the setxways integer K ladder with the candidates drawn RANDOMLY from the whole bucket, which is the only check that catches a NON-linear high-bit function; `A2` fires only under a `bit_inindex` verdict, to tell an independent index bit from one XORed into an existing one. **B** fills `fill_k` candidates into EVERY other `PA[16:6]` class at once, so one arm covers all 2047 masks including the Hamming-weight >= 3 vectors the 82-mask scan could not reach; `B3` then probes the CANDIDATES to prove the fill actually allocated, `B2` bisects for the alias if it did not survive, and an S' ladder separates fill volume from build duration. **C** crosses 1 GiB windows (or a 2 MiB page pool) for `PA[30+]`, which no single window can reach. Reports **apparent conflict classes per CHA**, and refuses to when any gate fails. Plan and results: `2026-08-22-hitme-set-count-ds.zh.md` / `doc/closed_issues/hitme_set_count/`. |
| `dir_upgrade_probe.c` | Does a host S1 write to an S0-homed line **upgrade the in-memory directory** (DIR S→A), and does the answer depend on how the S1 share was built? Three arms on one bucket of lines that all hash to a single S0-home CHA, with both sockets' copy of that CHA read so the s0/s1 columns show *where* the coherence action ran. |
| `sf_cliff_probe.c` | Does the socket-wide **snoop filter** have a capacity cliff, and where? One pinned, ramped, never-sleeping holder thread per physical core; each seeds `F` bytes into its own private cache, all barrier, then each re-reads witness lines. Two classifiers per sample (`in-sock%` from a CLFLUSH reference, `priv%` from a CLDEMOTE reference) separate "left the socket" from "fell to the LLC". Three controls change the SF load without changing the L2 load: the 1- and 8-holder arms, and **`--share-buffer`**, which points every holder at the SAME lines — identical private occupancy, `ncores`x fewer SF entries, because an SF entry carries a sharer bitmask. |
| `sf_cliff_probe.c --mode hmc-pressure` | …and does the **CXL device** move that curve? The same ladder with the FPGA looping over a disjoint host-DRAM active set in `TGEN_MODE[3]` pressure mode. One process owns both sides, because the pressure API's duration ceiling is a contract the caller must honour and a wrapper script cannot express it. Three phases per footprint — `base` (device idle) → `co` (pressure warmed up) → `recov` (device idle again) — so drift cannot pass for interference: a real effect needs `co != base` **and** `recov ~ base`. `--device-arms rd_nc:…` is the control that separates traffic from tracking, since `RdCurr` never allocates and therefore never takes an SF entry. Every co row carries the in-fabric BSTAT witness (`dev_mops`, `dev_ops_done`, `dev_bstat_ok`); a row whose identities failed is not a measurement. |

## Historical campaign references

- HitMe construction search, the warm/cold cut, and the step-1 memory-path passes:
  `doc/closed_issues/events_verify/event_05_hitme_lookup.md`
- The PMON-oracle smoke (`--pmon-smoke`): the plan doubles as the results owner —
  `doc/specs/done/2026-08-16-hitme-pmon-smoke-ds.zh.md`;
  runs in `log/hitme_pmon_smoke_<ts>/` — **PASS 2026-08-16**, clean run
  `log/hitme_pmon_smoke_r32v2_2026-08-16_0130/` (pressure verdict `flat`)
- The size/ways campaign (`--hitme-size` / `--hitme-ways`): the plan doubles as
  the results owner —
  `doc/specs/done/2026-08-16-hitme-size-ways-ds.zh.md`;
  runs in `log/hitme_size_<ts>/` / `log/hitme_ways_<ts>/`, analyzed by
  [`python/re/analyze_hitme_size.py`](../../../python/re/analyze_hitme_size.py)
- The same-`(CHA,set)` reduction (`--hitme-setxways`): methodology in
  `doc/specs/done/2026-08-22-hitme-setxways-reduction-ds.zh.md`,
  results in
  `doc/closed_issues/hitme_setxways_reduction/README.md`;
  runs in `log/hitme_setxways/<name>/`
- The remote-M construction v2 (`--hitme-remote-m`): methodology in
  `doc/specs/done/2026-08-22-hitme-remote-m-oracle-ds.zh.md`
  (+ its `-plan.zh.md` execution sheet), results in
  `doc/closed_issues/hitme_remote_m_oracle/README.md`;
  runs in `log/hitme_remote_m/<name>/`
- The conflict-class flip-mask scan (`--hitme-maskscan`): methodology in
  `doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md`,
  results in
  `doc/closed_issues/hitme_class_maskscan/README.md`;
  runs in `log/hitme_maskscan/<name>/`
- The set count (`--hitme-setcount`): methodology in
  `doc/specs/done/2026-08-22-hitme-set-count-ds.zh.md`
  (+ its `-plan.zh.md` execution sheet), results in
  `doc/closed_issues/hitme_set_count/README.md`;
  runs in `log/hitme_setcount/<name>/`, analyzed by
  [`python/experiments/host_directory/analyze_hitme_setcount.py`](../../../python/experiments/host_directory/analyze_hitme_setcount.py)
- Directory lookup and directory update as latency events:
  `event_10_dir_lookup.md` and
  `event_12_dir_update.md`
- The consolidated latency/event model these feed:
  `doc/opened_issues/event_latency.md`
- The corner `hitme_dir_probe` was written for:
  `doc/closed_issues/host_s_read_home_asymmetry.md`
- The device-read follow-up `dir_upgrade_probe` serves:
  `doc/opened_issues/device_read_remote_host_holder.md`
- Socket snoop-filter capacity, host-only:
  `doc/opened_issues/host_sf_capacity.md`
- The two-sided pressure result (`--mode hmc-pressure`, and its reciprocal where
  the host pushes and the device is measured):
  `doc/closed_issues/sf_cliff_two_sided/README.md`
- Rolled-up conclusions: `doc/findings.md`.

## 3. How to run it

All three need **root** (`/dev/cpu/N/msr` for the CHA PMON, mlock, pagemap).
Only one process may own the CHA PMON at a time — the boxes are global hardware and a
second programmer silently re-encodes your events.

| binary | root | BAR | command, with the flags that matter in practice |
|---|---|---|---|
| `hitme_dir_probe` | yes | **yes** for the default `--corner device` | `sudo bin/hitme_dir_probe 0000:bd:00.1 --node 1 --keeper-cpu 32 --read-cpu 0 --corner device --pages 16 --rounds 32`. The BDF is a **positional** first argument, not a flag. `--node`/`--keeper-cpu`/`--read-cpu` place the corner: FAST is `--node 0 --keeper-cpu 0 --read-cpu 32`, SLOW is the default. `--corner evict` and `--corner baseline` are device-free and need no BAR. |
| `hitme_warm_cold_probe` | yes | no (host-only, no traffic generator) | `sudo bin/hitme_warm_cold_probe --node 0 --lines 64 --rounds 16 --evict-mb 96 --arm all`. `--home-cpu` / `--req-cpu` default to the first cpu of each package and **must** straddle the sockets — every HITME event counts remote requests only. `--step1` runs the interleaved `warm_e_fwd` / `cold_e_flush` cut; `--step1-local` runs the local-requester Case-B pair (and implies `--step1`). `--pmon-smoke` runs the PMON-oracle smoke: `sudo bin/hitme_warm_cold_probe --pmon-smoke --node 0 --home-cpu 0 --req-cpu 32 --lines 64 --rounds 16 --out-dir log/hitme_pmon_smoke_<ts>` (32 rounds = confirm; `--no-pressure` skips the gated §6 ladder). `--hitme-size` runs Stage A: `sudo bin/hitme_warm_cold_probe --hitme-size --node 0 --home-cpu 0 --req-cpu 32 --victims 64 --trials 7 --family <f> --candidate-arm all --sweep 0,65536,262144,1048576 --out-dir log/hitme_size_<ts>`, then `python3 python/re/analyze_hitme_size.py log/hitme_size_<ts>` as a normal user. `--hitme-ways` needs `--target-cha >= 0` (Stage B calibration, `--pool-lines` must cover the sweep: ≥ maxN for the candidate family, and the victim bucket needs ≥ V pages). `--hitme-cand-oracle` probes the **candidates themselves** (head/mid/tail 64-line samples per N; the diagnostic that convicted the phase-separated build — see §4); `--cand-chunk` sets the candidate build's store/load interleave in lines (default 2048, `0` = the legacy all-store-then-all-load order); `--press-first` builds candidates *before* the victim warm (allocation-drop test); `--oracle-home-evict` adds a home-side `evict_hard` before the oracle probe (dir-in-LLC test); **`--victim-kill` is the positive control** — it home-touches the victims just before the probe, which is documented to kill the entry, so the N=0 row's verdict inverts (`kill-ok` needs hit ≤0.15 with `lookup` still ≥0.80, i.e. the probe DID reach the home CHA) and the family verdict becomes `positive_control_ok` / `positive_control_FAILED`. `--victim-kill-flush` adds a home CLFLUSH after that touch so the kill leaves no local sharer, and only that arm also requires dir ≥0.80: a plain home touch kills the entry but leaves the line in the home socket, so the miss is SF-forwarded and never reads the in-memory directory (measured 2026-08-16: hit 1.000→0.000 with dir stuck at 0.16 and latency FALLING 189→153 ns; adding the clflush puts dir back at 1.16). Run these before trusting any `flat`: see `doc/specs/done/2026-08-16-hitme-positive-control-ds.zh.md`. `--evict-mb` must exceed the LLC, and the silent-evict buffers are **interleaved over every NUMA node of their socket by default** — under SNC a single-node buffer can only index one of the socket's two LLC/CHA clusters, so victim lines survive `evict_hard` and the probe hits locally (~52 ns per-op p10) without reaching the home CHA; `--evict-one-node` restores the old single-node buffer for A/B. **The CHA PMON is exclusive hardware — check no other probe/experiment runs before starting** (see §4). `--hitme-setxways` is the same-`(CHA,set)` mode and needs **one free 1 GiB hugepage on `--node`** (it refuses to fall back to 2 MiB): `sudo bin/hitme_warm_cold_probe --hitme-setxways --node 0 --home-cpu 0 --req-cpu 32 --victims 1 --trials 31 --shrink-reps 15 --k-ladder 0,4,8,...,384 --map-in <addr_map.txt> --out-dir log/hitme_setxways/<ts>`. `--map-in` supplies only the **verified set-index range** and a cross-check of the delta table — `base_cha` is always re-measured in this run's own window, because it is a property of PA[63:30]. `--setx-chunk` (default 8) is load-bearing: see §4. **`--hitme-maskscan`** is the flip-mask class scan and takes the same window / map / gate flags: `sudo bin/hitme_warm_cold_probe --hitme-maskscan --node 0 --home-cpu 0 --req-cpu 32 --victims 1 --mask-k 32 --mask-reps 31 --mask-screen-reps 15 --map-in <addr_map.txt> --out-dir log/hitme_maskscan/<ts>`. `--mask-k` must sit ABOVE the setxways crossing with margin for construction loss; `--phases 1,2,3,4,5` splits a long run (phase 0's gates always run, and a resumed phase re-runs them); `--mask-list` replaces the automatic single-bit set; `--basepoint2-set` moves the second basepoint (default `target_set ^ 0x155`); `--mask-kladder lo:hi` turns on the H-E diagnostic ladder for any mask whose verdict stays ambiguous. **`--hitme-remote-m`** is the v2 remote-M construction and takes the same window / map flags plus its own: `sudo bin/hitme_warm_cold_probe --hitme-remote-m --node 0 --home-cpu 0 --req-cpu 32 --victims 1 --trials 31 --rm-phases 0,0.5,1 --cand-sample 24 --alloc-groups 6 --alloc-reps 5 --wit-reps 5 --out-dir log/hitme_remote_m/<ts>`. `--rm-phases` selects phases (`0,0.5,1,2,3,4`; **P0 always runs — it is the go/no-go, and a failure stops the run**). `--req-cpu` is the VICTIM's dedicated holder and `--holder-cpus` the candidates'; they must not intersect, because candidate L2-set pressure on the victim's own holder would evict the victim's M copy and read as an eviction by the structure under test. `--wit-reps` / `--alloc-reps` are not decoration: a one-shot WORK−IDLE delta is not a calibration (two consecutive P0.5 runs disagreed across the whole range on three of twelve candidate events). P2 is left out of the default phase list because its pressure threads run on the home socket and pollute every CHA window — run it alone. **`--hitme-setcount`** is the set-count scan and takes the same window / map flags plus its own: `sudo bin/hitme_warm_cold_probe --hitme-setcount --node 0 --home-cpu 0 --req-cpu 32 --victims 1 --sc-phases A --sc-hibits 17-29 --sc-reps 31 --sc-screen-reps 15 --out-dir log/hitme_setcount/<ts>`, then phase B as `--sc-phases B --sc-k 48 --sc-fill-k 40 --sc-cliff 24 --sc-fill-groups 8 --sc-reset-scope arm --sc-groups 6 --sc-sample 48`. **`--sc-fill-k` has no default and the binary refuses to run phase B without it** — it is the setxways cliff, a measured result, and writing it into the source would hide it. `--sc-cliff` decouples the OWN-set depths from the fill depth, which is needed whenever the fill has to run deeper than the cliff to land cliff-many LIVE entries per class (allocation is probabilistic). `--sc-fill-groups N` sweeps the non-victim classes as N disjoint groups instead of filling all 2047 at once; `--sc-reset-scope arm` (the default) keeps the per-trial reset proportional to what the arm rebuilds — both exist because the spec's one-shot versions demonstrably break the construction, see §4. `--sc-windows N` (phase C1) needs N EXTRA free 1 GiB hugepages on `--node` and **refuses to fall back to 2 MiB**; `--sc-2m-pool N` (phase C2) is that fallback as a separate, manifest-recorded mode. `--sc-targets cha:set,...` drives phase D. |
| `sf_cliff_probe` | yes | no | `sudo bin/sf_cliff_probe --cpus 32-63 --footprints 64K,...,3M --reps 9 --victims-per-core 256 --out-dir log/sf_cliff/RUN`. Always run the **`--cpus <one cpu>` control** over the same ladder — the socket-wide row alone cannot tell an SF back-invalidation from an L2 capacity eviction. Run `--share-buffer` at the same core count as well — it is the control that separates the L2 from the SF. Use a mid-socket core (cpu45), not cpu32: the socket's first core carries kernel/IRQ ambient worth 5–10 points of survival. Plot with `python3 python/experiments/host_directory/plot_sf_cliff.py <run dir>` as a **normal user**. |
| `dir_upgrade_probe` | yes | no | `sudo bin/dir_upgrade_probe --node 0 --pages 8 --lines 8 --reps 40 --passes 4 --thrash-mb 96 --cpu-main 4 --cpu-s0 2 --cpu-s1a 32 --cpu-s1b 34`. All four cpus matter: `--cpu-s0` must be on the home socket and `--cpu-s1a` / `--cpu-s1b` on the other. `--node` must equal the socket that homes the lines, because the PA→CHA hammer looks for the home CHA on that socket. |

All three leave the global uncore PMON freeze bit **cleared** on exit
(`plat_cha_close()` does it). If some other tool crashed and left it set, every
programmable uncore counter on the box reads 0 until you clear it by hand:
`sudo wrmsr -p 0 0x2ff0 0 && sudo wrmsr -p 32 0x2ff0 0`.

## 4. Known blind spots

**`--hitme-setcount` phase B: the reset the leftover discipline demands is
itself enough traffic to suppress what it measures.**
Every trial must reset every line any arm has built, or a leftover entry makes
the next arm evict and reads as an alias that is not there. At phase B's scale
that reset is 50-82 thousand home loads and CLFLUSHes ON THE TARGET SLICE right
before the counted build, and the no-fill positive control degrades
monotonically with it: 86.7% evict at ~1.5k reset lines (setxways' own control),
48.4% at ~49.6k, 6.5% at ~81.9k (measured 2026-08-23,
`log/hitme_setcount/run{1,2}_B*_20260823/`). `--sc-reset-scope arm` scopes the
per-trial reset to what the arm rebuilds and replays the full registry once at
each arm boundary — same protection, and the control returns to 90-97%.
Registering each group's lines lazily has the same shape of failure across
groups instead of across arms: the witness yield climbed 1.08 -> 1.62 and the
control decayed 74% -> 0% over 16 groups before the registration was moved up
front.

**`--hitme-setcount` phase B cannot currently present cliff-many LIVE entries
per filled class, so its "the victim survived" rows do not exclude aliasing.**
`B3` probes the candidates and reads `alive_rate` 0.31-0.70 depending on depth
— but the PRODUCT, live entries per class, saturates at ~12-17 however deep the
fill is pushed, against the 24-25 the setxways cliff says are needed. That is
why the mode reports `fill_noalloc` and no class count even when every arm
looks clean. It is also a result in its own right: filling many classes at once
costs per-class occupancy, which a set of genuinely independent sets should not
do. See `doc/closed_issues/hitme_set_count/README.md` §3.

**The conflict threshold on this rig drifts within a session.**
The same K = 32 anchor read 96.8%, 77.4% and 40.0% across three
`--hitme-setcount` runs an hour apart on 2026-08-23, and setxways' own ladder
re-run the same day (23 -> 20%, 24 -> 40%, 26 -> 86.7%, 32 -> 100%) is softer
than its 2026-08-22 confirm run (23 -> 0%, 24 -> 45%, 25 -> 93.5%). Any single
run's threshold carries that spread; bracket a long run with a re-run of the
control ladder.

**`--pmon-smoke` needs an otherwise-idle box, and a concurrent CHA-PMON user
voids the run silently.**
The CHA PMON is exclusive hardware: another process reprogramming the boxes
re-encodes your events with no error anywhere. Observed 2026-08-16: another
session's `re_rsf_probe` ran while the first smoke ran, and a mid-run re-encode
turned case C's clean HitMe hit (`hit` 0.995, `dir` 0.054/op) into a mem pass
reading `dir` 0.945 + `imc_rd` 0.907 **while `hit` stayed 0.993** — the first
run's C failure was their traffic, not a machine behaviour (the quiet-box rerun
reproduces the historical clean numbers exactly: `imc_rd` 0.000–0.017).
Tells: `sudo dmesg -T | grep 0x2ff0` lists every writer of the freeze bit, and
an impossible uncore self-calibration (e.g. 8.0 GHz) means the window is void.
Even on a quiet box the window-total sums drift ±0.3–0.7 events/op per pass
from single-round ambient bursts (idle LLM sessions' page faults, IRQ storms) —
which is why the verdict uses the per-round **median** (see below).

**`--pmon-smoke` CSV, verdict statistic, and ladder details.**
The CSV adds a `pass` column after `case` (spec §7 leaves the pass out of the
schema); a column holds `nan` unless that pass measured it — A/B rows have
`nan` in the M2M/iMC columns, EQ rows in the hitme columns. The CSV carries
BOTH statistics per column: the window-total sum (`*_per_op`) and the
**per-round median** (`*_med_per_op`). The §8 verdict is judged on the
**median**: one ambient burst inside a single round's work or idle window
shifts the sum by up to ~0.7 events/op — enough to flip a 0.15/0.20 gate —
while the median over 16-32 rounds ignores it (observed 2026-08-16: three
runs each failed exactly one *different* pass on the sums, with idle windows
also going negative). The §6 pressure ladder runs 4 independent trials per N
and reports their median (a single 64-op window is maximally burst-sensitive
on its own); **each trial warms a FRESH victim slice and probes it once** —
probing deallocates the entry it hits (Table 2-86 DEALLOCATE: a read served
from DRAM with no RspFwdI*), so re-probing the same victims would measure the
probe's own deallocation, not the candidates; candidates are warmed once per
N without the evict step. A `flat` pressure verdict is not a failure — the
ladder is a gate, not a capacity measurement.

**`--hitme-size` / `--hitme-ways` construction notes (Stage B/C).**
`--target-cha >= 0` calibrates **two** pools: the candidate family pool and a
one-per-page victim pool, each attributing lines to their home CHA with a
1-line probe window (`plat_cha_snap_slot`; a probe deallocates what it hits, so
calibration lines are never reused as formal victims). Victims and candidates
live in **separate buffers** so a candidate warm can never prefetch a victim
line into the requester's L1 (an L1-resolved probe reads lookup≈0, which is
indistinguishable from an evicted entry without the lookup column). The
calibrated map transfers to the *fresh formal pool* because every pool base is
2 MiB-aligned (identical PA low bits) — which is also why the formal pool is
sized `--pool-lines`, not maxN, so a bucket index addresses it directly.
`--pool-lines` must be big enough that the **target CHA's bucket** covers the
sweep (≥ maxN candidates, plus ≥ V victim pages), and only ~1/16–1/23 of
node-local lines land on any one CHA under SNC: measured 2026-08-16, a 262144
pool yielded an 11462-line CHA-0 bucket, and the attribution rate itself varies
run to run (2.1–4.4%), so size the pool with margin — N=16384 wanted ≥ 524288
and did not always clear it. Calibration costs ~1.1 ms/line here (slot-snap
plus a 96 MiB `evict_hard` every 64 lines), i.e. ~20 min per 524288-line pool
pair, so keep the pool near the expected crossing N. Victim *addresses* are reused across trials with
a re-warm — the "fresh victim" the spec demands is the freshly *warmed state*,
and the ways CSV carries an `l1_resolved_probes` sanity count. `same_2m_offset`
is mapped sparse (`MAP_NORESERVE`, no mlock — mlocking an 8 TiB span would fault
it all). The analyzer adds a 5th verdict `partial` (alloc moved but below the
0.30 crossing bounds; spec §4.7 names only four) and recomputes everything from
the CSV, so its `summary.md`/`verdict.json` overwrite the tool's.

**The 2026-08-16 Stage-A flat sweep was a construction artifact, not a HitMe
property.** The original candidate build was phase-separated — it stored ALL N
lines from the home cpu, then loaded ALL N from the requester — so past the
home core's private-cache reach (~32K lines ≈ 2 MiB L2) the M copy had left
the core before its load arrived, the load was served by the home LLC or DRAM
without a core-to-core forward, and **no HitMe entry allocated**. The
`--hitme-cand-oracle` mode proved it: at N=1M only ~5/64 of a tail sample
(exactly the still-core-resident fraction) held entries; at N=4096 all did.
Effective pressure in the whole seven-family sweep was therefore ~32K entries
at most, and its `flat` verdicts say nothing about HitMe capacity. The build
is now chunked (`--cand-chunk`, default 2048 lines): store a chunk, load a
chunk — oracle-verified 100 % allocation at 65536 and ~full at 1M. **With the
fixed build the sweep is STILL flat to 1M entries** (victim hit 1.00), and
`--press-first` (candidates before victims) is also flat — so at ≤1M entries
this structure shows *neither* displacement of old entries *nor* refusal of
new ones: victims + 1M candidates are co-resident (oracle trial 0 shows all
three sample groups present simultaneously), i.e. apparent capacity ≥ ~1M
entries (≥ ~32K/CHA). A home-side `evict_hard` (96 MiB local read stream,
`--oracle-home-evict`) does not displace entries either, so a naive
dir-in-LLC-data-array model fails too. **Do not read that as a capacity
bound.** The positive control has since RUN (2026-08-16 evening, spec §9):
`--victim-kill` drives the same victims' hit 1.0000 → 0.0000 with `lookup`
still ~1, so the probe's hit does come from the victim's own surviving entry
and the harness can see an entry die. Steps 2 and 3 of that plan then held
`flat` with the gate passing — candidate state aligned via `--candidate-evict`
(1M candidates, hit 1.00 → 0.91), and V=1 on a single target CHA (16384
same-CHA candidates, hit exactly 1.0000 at every N). So neither "victim and
candidate sit in different states" nor "V=64 averages the signal away"
explains the flatness. It is still **not** a capacity bound: read it as "no
eviction observed at this scale", now with an instrument proven able to show
one. Next is the plan's Step 4 (home-socket SF pressure instead of more remote
forwards). Plan and results:
`doc/specs/done/2026-08-16-hitme-positive-control-ds.zh.md`.
Note that campaign also found the flat readings had been competing with a
**single-node silent-evict buffer** that, under SNC, could not reach half the
socket's LLC slices (spec §9.3) — that is fixed and interleaved by default. Two open tails: (a) at N=1M the oracle
degrades **by trial number** (trials 0–1 all-present, trials 2–4 collapse to
hit 0.2–0.6 with +40 ns probe latency) — suspected stale-SF/back-invalidation
buildup from the reused 64 MiB candidate buffer, unproven; (b) the §6 mini
pressure ladder in `--pmon-smoke` still uses the legacy un-chunked build path
(`run_pressure_smoke`/`exec_step`), so its `flat` is equally void beyond ~32K.

**`--hitme-setxways`: three instrument properties that are load-bearing, and
one that is a deliberate carve-out.**
(a) **`--setx-chunk` must stay under the home core's per-SET associativity, not
its capacity.** Every candidate shares `PA[16:6]`, so they all land in ONE L1d
set (12-way) and ONE L2 set (16-way); the 2048-line chunk the other HitMe modes
use would let the M copy leave the core before the requester's load arrived and
`alloc_fwd` would allocate nothing — the same-set form of the 2026-08-16 flat
sweep. Default 8.
(b) **The candidate build uses two persistent pinned threads, not
`plat_cpu_pin()` alternation.** At chunk 8 a single-threaded builder pays two
cross-socket thread migrations every 4 lines, which put several hundred stray
`TOR_INSERTS.IA` on *every* home-package CHA (witness share ~0.05) — and stray
remote reads inside the build are exactly the "reads without RspFwdI*" flow
Table 2-86 deallocates HitMe entries on. The worker must sit on the **requester**
socket (a home-socket worker's wake-up cost lands in the counted package) and
must **block** between jobs (an idle spinner on `req_cpu` polluted the probe's
single-load window to lookup 7-28/op).
(c) **The victim oracle is read at the victim's own slice**, not summed over the
home package — this mode enumerated the victim *by* its slice, so a 32-slice sum
only folds in 31 slices of other processes' remote traffic. The package sums
survive as `lookup_pkg`/`hit_pkg` diagnostics.
(d) The two-core ticket line is real cross-socket traffic on a real CHA. It is
placed on a **deliberately chosen** line whose slice and set differ from every
group the run builds, and that slice is **carved out of the witness
denominator** with a cross-check that its count matches the handoff count. That
is a named instrument cost, not a silent exclusion.

**`--hitme-setxways`: the spec's `target_cha_share >= 0.85` gate was replaced,
and the reason is a property of the box, not of the build.**
`TOR_INSERTS.IA` is strictly per-line for `alloc_fwd` — the build lands exactly
K counts on the target slice (yield 1.000 at every K measured). What the share
ratio then measures is its *denominator*: an irreducible ~0.3 events/slice of
other-process ambient that the matched idle window does not cancel, i.e. ~10
counts over 30 slices **independent of K**. At K=28 that caps the share at ~0.74
for a build that landed 100% of its lines on the target. The gate is therefore
the per-line **yield** (`>= 0.80`) plus runner-up dominance
(`runner <= 0.25*target + 3`); both share formulas stay in the CSV as
diagnostics. Do not re-tighten this to the share without re-deriving the noise
floor.

**HitMe allocates only when a remote request is served by a FORWARD — measured
2026-08-22, and it is the first thing to know about every construction below.**
A remote store to a line no home-socket cache holds *looks the HitMe cache up*
(`HITME_LOOKUP` ~1/op) and allocates **nothing** (`HITME_HIT` 0.0000/op on the
next probe, 31 reps). Put a home store in front of it — so the remote RdInvOwn
is answered by a forward from the home core's M copy — and the same end state
allocates every time (1.0000/op). That is `HITME_UPDATE.RSPFWDI_REM`
(Table 2-86) confirmed on this part, and it is why every construction here
begins with a home-side store. Evidence:
`doc/closed_issues/hitme_remote_m_oracle/README.md`
§3. `--hitme-remote-m` keeps the failing one-step version as a permanent
diagnostic arm (`warm_m_rem_nofwd`) so the finding is re-confirmed every run.

**The HitMe victim construction, and why the silent evict is mandatory — read
this before reading any HitMe capacity number.**
The four v1 modes (`--hitme-size`, `--hitme-ways`, `--hitme-setxways`,
`--hitme-maskscan`) build the victim with `warm_e_fwd`; `--hitme-remote-m`
replaces it with `warm_m_rem` (home store → remote **store** → home probe),
which needs no step 3 because the prober is on the other socket from the
holder. The v1 flow:

```text
1. S0 (home) core STOREs the line          -> S0 holds M, no remote sharer yet
2. S1 (remote) core LOADs it               -> cross-socket forward from S0's M.
                                              The home CHA must now record
                                              "S1 has a copy" -- and THAT
                                              directory entry is what HitMe
                                              caches. This step is the whole
                                              construction.
3. S1 SILENTLY EVICTS its copy             -> mandatory, see below
4. probe: S1 LOADs it again                -> the measured op
```

**Step 3 is not a wrinkle, it is load-bearing.** Without it, step 4 hits in S1's
own private cache and never reaches the home CHA, so there is nothing to count.
That is exactly what `sx_trial`'s validity gate checks — a trial is invalid
unless `HITME_LOOKUP >= 0.50/op` — and why the setxways ladder reports
`lookup = 1.0000/op` on every row. A silent eviction of a clean line sends
nothing to the home, so the cached directory entry is untouched by it: HitMe
cannot see whether S1 still physically holds the data, and the victim's entry and
the candidates' entries carry the *same* directory content. Do not read step 3 as
"the victim entry is stale and therefore easier to evict" — HitMe has no way to
tell, and each trial re-warms the victim from scratch anyway.

**Case A (remote requester) vs Case B (local requester), and what each buys.**
The construction above probes from the REMOTE socket (Case A). The repo also has
the local-requester pair (`warm_l_fwd` / `cold_l_flush`, `--step1-local`, and
`--pmon-smoke` cases C/D), where S1 *keeps* its copy and the timed op is an S0
load. Both are valid entry-presence oracles. They differ in what else they give:

| | Case A (`warm_e_fwd`, probe from S1) | Case B (`warm_l_fwd`, probe from S0) |
|---|---|---|
| reaches the home CHA | yes, because S1 evicted first | yes, S1 holds it |
| `HITME_HIT` usable | yes (0.98/op warm vs 0.00 cold) | **yes** (1.0000 vs 0.0000) |
| what a hit saves | ~nothing — the dir rides the data read | the DRAM directory read that *gates the snoop launch* |
| latency signal | none; warm is ~17 ns **slower** than cold | the right flow — but 0 ns on an idle box (see below) |

The capacity campaigns all used Case A. Until 2026-08-22 the stated reason was a
comment claiming `HITME_HIT` cannot count local requests; **that comment was
wrong** (next entry), so Case B was available all along and is the better probe
for anything that wants a latency channel.

**`HITME_HIT` DOES count local requests — corrected 2026-08-22.**
Every HitMe umask is worded "remote socket …", and the old `warm_l_fwd` comment
inferred that the events only fire for requests *issued by* a remote socket. Run
`log/hitme_pmon_smoke/local_req_check_20260822/` (32 rounds) settles it: cases
C/D's counted window contains **only home-socket loads**, and reads

```text
                   HITME_LOOKUP  HITME_HIT  DIR_LOOKUP  SNOOPS_SENT  iMC CAS_RD  lat p10/p50/p90
C warm (entry)          1.06       1.0000     0.0000       1.00        1.00       146/157/169
D cold (no entry)       1.05       0.0000     1.0000       1.12        2.02       146/156/169
```

"Remote" describes the **subject of the cached entry** (a remote socket holds the
line), not the requester. Three things fall out: the snoop is sent in *both*
arms, so a hit saves the *wait for the directory bits*, not the snoop; a miss
costs exactly **one extra DRAM read**; and that read is worth **0 ns** on an idle
box, at all three percentiles, reproduced by the 2026-08-16 run
(147/157/169 vs 147/157/169). Any latency-side HitMe claim on this rig needs the
memory path loaded first.

**`--hitme-maskscan`: the two outcomes are not equally strong, and that is
pre-registered.**
Any nonzero **kernel** mask is a strong result: candidates at `tset ^ m` live in
a different LLC/SF set, cannot displace the victim's LLC/SF entry, and an
eviction can then only have come from the structure under test — so its index is
coarser than the SF's, and the apparent class count `2^rank` falls out. **All
masks nonkernel is weak**: it says only that the partition is at least as fine
as `PA[16:6]` *over the masks tested*, and 2047 nonzero masks are never all
tested, so "at least as fine" never becomes "exactly as fine". It also cannot
separate "its own array with the same geometry" from "state parasitic on the SF
or directory entry"; that is what phase 5 is for, and phase 5 is itself
one-sided (below).

**`--hitme-maskscan`: the domain being closed to `PA[16:6]` is an inference, not
a measurement.**
It rests on the sharpness of the setxways cliff — candidates there roam freely
over `PA[29:17]` under only the slice constraint, and the cliff still stands, so
for a fixed CHA the index cannot also depend on some other function of the high
bits. That was established in one window, on one bucket. If the two-basepoint
check breaks, suspect this before suspecting nonlinearity.

**`--hitme-maskscan`: `rank` and `2^rank` are numbers inside a model.**
They assume the index function is XOR-linear, which is tested only by the
closure of a finite mask set and by two basepoints. The frozen mask table
(`csv/hitme_maskscan_kernel.csv`) is the measurement; the rank is a compression
of it, and the probe refuses to print it when either check fails.

**`--hitme-maskscan`: phase 5's `noalloc` arm is strong in one direction only.**
`survived` at K=384 is evidence against the state living in the SF entry — 384
same-set SF allocations did not take the victim's. `died` is consistent both
with a parasitic entry *and* with an independent array that deallocates on an SF
back-invalidation, so on its own it settles nothing. And 384 same-`(CHA,set)`
lines pressure that slice's LLC set and both cores' private sets too; reading
`survived` as "not parasitic on the SF" additionally needs a cross-check that
those lines really did allocate SF entries, which this run does not carry.

**`--hitme-maskscan`: a self arm proves the bucket works, not that a given trial
built K entries.**
It shows the flipped bucket can allocate and kill an entry at all, which is what
makes a flat flip arm mean "no conflict" rather than "broken construction". The
per-trial construction loss the setxways run fitted at ~2.6% per candidate is
still there; `--mask-k` above the crossing is the margin that covers it, not a
proof it is absent.

**`--hitme-remote-m`: the candidate self-oracle's `alloc_rate` is a
MEASUREMENT, not only a gate.** P1 probes the candidates themselves, in groups
spread over the build order, each group on its own fresh build. On this rig the
**oldest** candidates die first, the survivor count is flat at ~20–24 from
K=24 to K=64, and **doubling the holder cores changes nothing** — so the loss
is not the per-holder L2 trap the spec anticipated, it is a per-socket or
per-CHA capacity ceiling. Two consequences: (a) that ~24 is an allocation-side,
victim-independent echo of v1's victim-eviction cardinality of 24, and (b) the
P3 K ladder may only be read where `alloc_rate ≥ 0.9`, because above that
adding candidates does not add pressure — the new ones displace the old ones
and the ladder flattens for a reason unrelated to the victim.

**`--hitme-remote-m`: v2.1 does NOT yet separate HitMe from the home local
SF.** That separation was v2's whole point, and v2.0 had it for free (its
candidates never touched a home core). v2.1's candidates are home-stored first,
so they pressure the home socket's local SF too — and this rig's local SF is
*also* ~24–25 ways per set, so the position of a knee cannot tell the two
apart. The remote RFO in step 2 *should* free that SF entry when it invalidates
the home copy, but "should" is not measured. Spec P5 (the SF cross-check) is
therefore a **prerequisite** for reading any v2.1 capacity number, not a
closing formality.

**`--hitme-maskscan`: one target CHA, one window, one SNC cluster — and a
conflict class is not a physical structure.**
The same extrapolation limit as setxways, plus the same identification limit: a
different structure that shares an index with HitMe contributes the same conflict
relation. A nonzero kernel proves the geometry is **not** the SF's; it does not
prove the geometry is HitMe's alone. The reverse cross-pressure test (HitMe
-allocating pressure against an SF victim, read with the SF oracle) is the other
half of the attribution question and is a separate experiment.

**`HITME_MISS` (0x60) and `HITME_UPDATE` (0x61) are dead counters on this part.**
They read 0 even in flows that must miss or must allocate.
A HitMe miss can only be **derived**: `miss = lookup - hit`.
The trap is that a 0 here is ambiguous — it means "dead counter", not "did not happen" —
so never report a raw 0 from either event as evidence of absence.
`dir_upgrade_probe` still programs `HITME_UPDATE` on purpose, because "the upgrade is
recorded in the HitMe directory-cache rather than the in-memory DIR" is a live
alternative hypothesis; read its column as unusable, not as zero.

**`DIR_UPDATE` (0x54) does not count directory writes that ride an EWB/IWB.**
So an M corner reports `dir_update_ha ≈ 0` while the directory demonstrably *did*
change — the write rode the implicit writeback and was never counted as a directory
update. Corroborate with the iMC CAS law (`cas_rd = m2m_rd + m2m_wr`,
`cas_wr = m2m_wr`) instead of trusting a 0.

**HitMe is count-real but latency-neutral on an idle 2-socket box.**
The hit is genuine: it *replaces* the directory lookup (a warm arm's
`DIR_LOOKUP.no_snp` drops to ~0 from ~1.09/op) and a local hit removes the DRAM read
entirely (`imc_rd` 0.017 vs 0.952, three counters agreeing).
It still buys **0 ns**, because OSB broadcasts the snoop in parallel with the
directory read — on 2S idle the in-memory directory never gates anything.
HitMe would only pay at ≥3 sockets, with OSB off, or with UPI under load.
So do not read a proven HitMe hit as an expected latency win here.

**HitMe state is fragile, which limits what the arms can build.**
Allocation *requires* a cross-socket forward; a home-socket touch or a `WbMtoI` kills
the entry; and a forward grants **E**, not S.
That is why the gen-2 warm arms allocate through a forward and then never touch the
line from the home socket again.

**`LLC_LOOKUP` (0x34) counts nothing without its request filter, and its state labels
here are scrambled.**
The filter lives in `ext umask[57:32]` — `hitme_dir_probe` passes `0x1fc1` (data-read),
pre-shifted. Drop it and every counter reads 0 with no error.
Separately, the `LLC_M` / `LLC_E` / `LLC_S` / `LLC_F` names in `hitme_dir_probe`'s slot
table are the historical labels and are **wrong** on this part (`0x80` is really F).
They reach stdout and downstream parsers, so they were preserved verbatim rather than
corrected; keep the scrambled-label mapping above in mind when reading them.

**`dir_upgrade_probe`'s numbers will move after this refactor.**
It pins four cores, and the old `freqpin` table held only two entries — every pin past
index 1 was dropped with no diagnostic, so `cpu-s1a` and `cpu-s1b` ran at ~800 MHz.
Two things went wrong at once: their own samples inflated, and their **snoop
responses** slowed to DRAM class, which is a coherence-shaped error.
The old ramp also returned immediately when the TSC was uncalibrated, and the old
1 ms warmup was ~2500× too short for a PCU that wants ~2.5 s of sustained load.
All four cpus are now cpufreq-pinned and `plat_cpu_pin_and_ramp`'d, and each worker
prints its achieved floor on stderr.
**Treat every previously recorded `dir_upgrade_probe` figure as superseded**, and
re-check any claim built on it against
`doc/opened_issues/device_read_remote_host_holder.md`.

**Un-migrated buffer allocation.**
`hitme_warm_cold_probe` still allocates its own buffers.
Its evict buffers use `MADV_HUGEPAGE`, which is a transparent-hugepage *hint*, while
`plat_buf_alloc(PLAT_PAGE_2M)` demands reserved **hugetlb** pages and fails hard when
the pool is empty — not the same thing, so converting it would break the probe on a
machine with no reservation.
Its target lines are also deliberately faulted **from the home cpu** after allocation,
an ordering `plat_buf_alloc` does not express.
`dir_upgrade_probe`'s thrash buffer is likewise unconverted: it is neither `madvise`'d
nor `mlock`'d, so it is not the full allocate-bind-touch-lock sequence `plat_buf_alloc`
replaces. Its candidate-line buffer *was* converted and does get plat_mem's per-page
NUMA-placement check.

**`sf_cliff_probe` names a location, never a mechanism.**
Both of its classifiers are latency cuts, so they say *which cache answered*, not
*why the line left the previous one*. An SF back-invalidation and an L2 capacity
eviction are the same symptom; only the holder-count control separates them.
Its `priv%` cut is anchored on a **CLDEMOTE** reference rather than a multiple of
the hot reference, because `hot` tracks the core clock (22 ns at single-core
turbo, 31 ns with 32 cores busy) while an LLC hit is mostly uncore and barely
moves — a multiple-of-hot cut would silently mean something different in the
1-core arm than in the 32-core arm, which is exactly the comparison the
experiment rests on. CLDEMOTE is a hint the core may drop, and under `--share-buffer` it stops meaning
anything at all (a demoted line 31 peers still hold comes back from a peer, not
from the LLC), so the probe checks the reference landed clear of `hot` and prints
a fallback warning when it did not.
Two more properties of the reference pass are load-bearing and were each worth
several points of apparent eviction: it runs **after** the measurement, in the
same phase and therefore at the same core clock, and it runs on **private lines
outside the footprint**, so referencing does not evict the thing being measured.
Both failure modes are written up in
`doc/opened_issues/host_sf_capacity.md` §7.

**Percentile convention changed by at most one rank.**
Medians are unchanged — nearest-rank reproduces the old `sorted[n/2]` exactly.
The p25/p75 whiskers use `floor(q*(n-1)+0.5)` where the old code used `floor(q*n)`, so
a whisker can shift by one sample position. Do not read that shift as a result.
