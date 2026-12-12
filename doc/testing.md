# How to test this repo

Written for the state the tree is in **right now**: the code has been
refactored into four layers, `make check` is green, and **Tier 1 has been run
on hardware** (2026-08-09, all 12 green). Tier 2 — the re-baseline — has not,
and it is the part that matters. This document is the plan for closing that
gap, in the order that finds problems earliest.

Read it top to bottom the first time. After that, Tier 0 is the only part you
need on an ordinary day.

---

## Before anything: three preconditions

### 1. Confirm the device is alive

```bash
sudo python3 scripts/dev_ready.py     # want: READY  DEVICE_READY=0x...01
```

**If it reads `DEVICE_READY = 0`, only a physical power cycle will help.** That
happened on 2026-08-08 and the full recovery ladder failed at every rung:

| step | result |
|---|---|
| `TGEN_SOFT_RESET` | FSM did not return to IDLE |
| CXL Reset (DVSEC ctrl2 bit 2) | 2000 ms timeout, Status2 stuck at `0x8000` |
| PCIe Reset | the device advertises neither FLR nor PM Reset — no method exists |
| sysfs remove + rescan | completed, BAR2 reopened, `COMMAND=0x0006` — still `DEVICE_READY = 0` |

Cause: two processes drove the traffic generator concurrently. There is one
task FSM, one set of CLST counters and one uncore-PMON freeze bit, all global.
The device was power-cycled and recovered; it read `DEVICE_READY = 0x1` on
2026-08-09.

**Do not attempt a root-port or secondary-bus reset.** NUMA node 2 (the HDM)
normally holds gigabytes of live allocation; resetting that link under live
memory risks panicking the host.

Nothing below Tier 0 can run until that reads READY.

### 2. Nobody else is using the device

Check for another session *before* checking for another process — a session
that is mid-thought will take the device seconds from now and `ps` will not
show it yet.

```bash
ps aux | grep -c '[c]laude'                 # more than one? stop and ask
sudo python3 scripts/dev_ready.py           # read-only; safe even if busy

# and for the probe binaries -- NOTE THE 15-CHARACTER NAMES, see below
ps -eo comm= | grep -E '^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr|sf_knee_lifetim)$'
```

**Truncate every process name to 15 characters.** `ps -eo comm=` prints the
kernel's `comm`, which is `TASK_COMM_LEN - 1` = 15 bytes, so a running
`home_interf_probe` appears as `home_interf_pro` and a pattern written with the
full name matches **nothing**. This is not theoretical: three campaign scripts
(`run_sfb_host.sh`, `run_ldir_host.sh`, `run_p1_l2f_dev.sh`) shipped with
full-name patterns, so their "wait for a quiet window" gate had never once seen
another probe. Measured 2026-08-23 against a live `home_interf_probe`: the
full-name pattern scored 0, the truncated one scored 1. Match on `comm`, never
on `argv` — an argv pattern also matches other watchers, and two watchers
waiting for each other deadlock.

**A contaminated run does not look contaminated.** When two probes overlap, the
loser's latency, bandwidth and control-slice numbers can all reproduce
perfectly while one uncore counter is wrong by 3x. The cheap witness is a
**reject rate on a slice nothing is aimed at, at the zero rung** — with the
pressure parked, before the experiment does anything. In `ldir_sf_busy` that is
`chaX_rej_per_ins` on a `diff` cell: 0.0019-0.0029 clean, 0.08 mildly
contaminated, 18.2 grossly. It works on stored runs too, so an old result can
be re-checked without the machine. `check_sfb.py` tests it automatically; a new
PMON experiment should carry the equivalent.

`scripts/dev_ready.py` is the health gate, not `bin/tgen_test`. `tgen_test`
*drives* the generator, and its output differs between the healthy and wedged
paths, so grepping it fails exactly when it matters.

### 3. Arm the BAR, and clear a leaked PMON freeze

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006          # a PCIe reset clears this
sudo wrmsr -p 0 0x2ff0 0 && sudo wrmsr -p 32 0x2ff0 0   # both sockets
```

New code checks both automatically: `plat_preflight()` records the COMMAND
value in every run's `manifest.json` and clears a leaked freeze bit, noting
`pmon_frozen_on_entry: true` so you know the *previous* run's uncore numbers
were zeros.

---

## Tier 0 — no hardware, no root (run this on every change)

```bash
make clean && make -s all tests && make check
```

Ends in `== ALL CHECKS PASSED ==`. It covers: every binary compiles and links;
0 broken documentation links; the L0 unit tests (including `plat_walk_test` —
the walker's GF(2) solver and golden model, which is the ONLY gate on the one
thing in the walker that can be wrong silently: a bad elimination produces
addresses the hardware reproduces exactly and that hit the wrong `(CHA, set)`
bucket); the L1 device ABI-mirror tests (`tgen_abi_test`, `trace_decode_test`,
`hdm_drain_test` — the last two pin the packed-struct decoders and the trace
reducers against the RTL, so a silent drift fails here instead of misreading
every beat on hardware); the
Python unit tests; both sweeper self-tests; and the `--dry-run` option and
refusal smokes for `cacheline_state_latency`, `flush_walk_probe`,
`device_bw_lat_probe`, `dcoh_geom_probe` and the `re_*` probes.

Since 2026-08-24 it also covers `dcoh_geom_test` (`src/experiments/dcoh_geometry`:
family enumeration against `plat_walk_addr()`, the pairwise-flip family's
two-bits-together construction, window/mask refusals and `dg_base_offset`'s
per-round determinism) and `tests/unit/test_dcoh_geom_csv_schema.py` (pins
the probe's 23-column `result.csv` header). The analyzer's own verdict logic
(G-A through G-J, the two-medoid clustering, W, rank, E8) is covered by
`python3 -m pytest python/experiments/dcoh_geometry -q` under "python
analysis tests" above, including an end-to-end synthetic E1-geometry
campaign. `dcoh_geom_probe`'s dry-run smokes cover family enumeration, the
`--nlines 32` refusal (the spec §3.4 fallback form, not implemented) and the
manifest keys (`t_star`, `nlines_scan`, `msr_1a4_before_run`, `ps_tenants`).

Since 2026-08-22 it also covers the **ldir_sf_busy** rows, whose subject is one
CHA rather than a socket. Five of the six new tests are there because the
failure they catch is SILENT on the rig:

- `hi_lists_test` — the aimed address lists, against a SYNTHETIC map. The
  machine's own check (re-hammer the lines) passes for any list whose lines
  land on the target CHA, *including one that is a quarter of the size it
  should be* because a band dropped set bits it should have kept. A synthetic
  map gives every count an exact expected value.
- `hi_sfb_test` — the matrix's pruning rules, the gate predicates, the frozen
  schema-4/5/6 headers (compared column by column against the previous one, so
  the "append only" promise is checked rather than asserted), and the CELL
  ORDER: `cha_rel` innermost, so `same` and `diff` are collected trial by trial
  and uncore drift cannot forge the difference between them. **It had no build
  rule until 2026-08-24** — the file was written on 08-22 but never declared in
  `tests/unit/module.mk`, so `make check` did not run it and `hi_sfb.c`'s gates
  were unguarded for two days; a stale hand-built `bin/hi_sfb_test` is what hid
  it. Since 08-24 it also carries v2.1's three pin gates (G14-exact, G-P, G16)
  and `hi_sfb_pin_check()`'s acceptance table — the arithmetic
  `P + N_dev` against a set's 25 ways, which is what the whole `alloc.dev`
  victim line rests on.
- `hi_chain_list_test` — the wrapping ring's one load-bearing property: the
  permutation never leaves its block, so the probe's counted cursor
  (`consumed / ring_block`) really is the block it is in.
- `hi_holder_list_test` / `hi_pair_list_test` — the holder and the pair pool
  addressing ring ENTRIES instead of an extent, and following the probe round
  the wrap. Their lines are deliberately scattered, so a pool still using
  extent arithmetic writes a different set of lines with every counter still
  looking right.
- `bw_pmon_group_test` — the CHA group table's structural rule: occupancy
  events are counter-0-only, so one per group and in slot 0. A violation does
  not fail, it reads **0** — and a residency of 0 is also what "nothing
  queued" looks like. (It found one pre-existing violation, `BW_PMON_TORQ`,
  which is pinned as a named exception because its four slots are a data
  contract for runs already taken.)

  **RE-DECLARED 2026-08-25.** This test was added to `tests/unit/module.mk` in
  93ac0e5e and had vanished from that file again by 2026-08-25, so `make check`
  stopped building it and a stale `bin/` copy hid that — the same way
  `hi_sfb_test` went unrun for two days. If it disappears a third time, suspect
  a concurrent edit of `module.mk`, not a rebase.
- `bw_coldwin_test` — the windowed cold loop behind `bw_run
  --cold-counter-phase` (ds `2026-09-11-cold-read-window` §8). Every counted
  phase opens once and closes once per round and covers exactly its own
  segment(s); a failed, backwards or never-live counter window is refused,
  not folded in as a zero; the M2M directory encodings pack to the right perf
  config; and a real `bw_host_stream()` cold run on a 1 MiB heap buffer calls
  the five boundaries of every round in order, replays the same number of
  rounds IDLE, and leaves the historical loop unchanged when no new field is
  set. It also pins the paired rounds of stage B2: odd rounds fold into the
  `_ALT` accumulators, and a paired stream gives every odd round (WORK and
  IDLE) the alternative settle. The Python half is
  `tests/unit/test_cold_read_window_reduce.py` (the NET formula, the G5/G6
  tolerances, an end-to-end reduce with a known answer, and the paired G5:
  three processes at different levels with the same small step pass, a real
  step fails).
- `bw_pmon_sfb_test` — the v2.3 queue census's group table (ds
  `2026-08-25-ldir-sf-busy-update` §8): the CMS slot policy and its one exempt
  A/B group, counter 3 of the Q-D opcode passes staying the **unfiltered**
  denominator (an opcode filter on counter 3 manufactures a hit), which groups
  carry a FILTER0 tid role, where the undocumented encodings are allowed to
  appear, and the five encodings the 2026-08-25 manual check found the ds had
  wrong. It also forbids CHA event **0x12** in every group: that code was
  measured to return the uncore CLOCK, which divided by an insert count would
  read as a permanently blocked ingress arbiter.
- `plat_pmon_cha_filter_test` — the CHA FILTER0 tid encoding (`[9:3]` core-ID,
  `[2:0]` thread), the register offset (0xE, and that it aliases neither a
  control nor a counter), the `tid_en` bit, and the rule that "no filter" is
  never spelled 0 — **core 0 thread 0 is a legal tid**, so a zero default would
  silently filter every counter in the repo onto core 0. The hardware half —
  is sysfs `core_id` the id the CHA means — is gate U10 on the rig, not a unit
  test; it passed on 2026-08-25 at a ratio of 0.4995.

Plus the `sfb_*` dry-run and refusal smokes: the plan's order, the schema-4
header, and the eight refusals that must never become silent degradations —
the pruned matrix cells, `--cha-rel same_set` mixed with the others, an
unbounded `alloc` inside the probe's own sets, `--hops` not dividing
`--ring-block`, and a missing `--walk-map`.

Since 2026-09-11 it also covers the fixed-rate rerun
(`doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md`), all with no hardware:
`python/experiments/sf_cliff_two_sided/test_host_ws_knee_paced.py` (checks
9–11 and the summary columns, the offline `saturated` rule, A0's admission,
the frozen A0→A4 order, the bridge ladder being the 2026-08-14 argv plus only
the two new flags, and the two binaries' dry runs: `host_ws_knee_probe
--dry-run` writes the 53-column schema-2 header and REFUSES `--host-rate-gib-s
0`, a missing rate, `-2` and a bad `--host-prefetch`; `rsf_ws_bwlat_probe
--dry-run --ac-modes fixed,balanced_unpaced --fixed-ops-s 128e6` plans 616
cells with both F/C orders); the `fixed` rows of `rswb_plan_test` (schema 6,
127 columns, the three new columns empty from the probe); the schema-6 tests
in `python/experiments/rsf_ws_bwlat/test_reduce.py`; and
`run_rsf_ws_bwlat.py --selftest`'s F0/F refusals and admission rules. The
campaign driver's own dry run needs no root either:

```bash
python3 python/experiments/sf_cliff_two_sided/run_host_ws_knee_paced.py --dry-run --with-chapmon
```

If `make check` needs root or the FPGA, it has been broken — that constraint
is the definition of the target, because a check that needs the machine is a
check nobody runs.

---

## Tier 1 — hardware smokes (after the power cycle)

**Status: all 12 ran green on 2026-08-09**, FPGA image `0x0000202606262153`.
Logs in `log/smoke_20260809/`. Two things changed as a result, both recorded
in [`../tests/smoke/README.md`](../tests/smoke/README.md): `tgen_batch_timing`
lost its handshake-rate criterion (it was measuring noise) and gained a
pipelining one, and the back-to-back ItoMWr hang did not reproduce.

Run in this order. Each stops being meaningful if the one before it failed.

```bash
sudo ./bin/avmm_test           # BAR maps, RTL TIMESTAMP is neither 0 nor all-ones
sudo ./bin/hdm_discover_test   # NUMA node 2 exists, no CPUs, ~16 GB
sudo ./bin/tgen_test 0000:bd:00.1
sudo ./bin/tgen_test_back2back
sudo ./bin/tgen_matrix_test
sudo ./bin/tgen_batch_timing   # 64-op batch must show >= 20x pipelining speedup
sudo ./bin/dcoh_probe
sudo ./bin/plat_mem_test       # the L0 allocator: needs pagemap, mlock, hugetlb
sudo ./bin/prefetch_guard_test # the MSR 0x1a4 disable/restore guard (no FPGA)
```

**Walker bitstream only** (`TGEN_WALK_ID` at BAR2 `0x04B0` reads `0x0018_3306_1001_574B`;
on the part since the `0x2026_0822_0529` image):

```bash
sudo ./bin/tgen_walk_shadow_test | tee log/smoke/tgen_walk_shadow_$(date +%Y%m%d_%H%M%S).txt
                               # M2: the walker's eight-rung shadow ladder. Root + BAR,
                               # NO map, NO PMON, NO prefetcher change; < 5 s; only rung 6
                               # issues AXI (64 reads of one host page).  All 8 rungs PASS
                               # on 2026-08-23 (log/smoke/tgen_walk_shadow_20260823_091452.txt).
sudo ./bin/tgen_test 0000:bd:00.1   # again, to confirm the generator was handed back clean
sudo -v && python/experiments/ldir_sf_busy/run_sfb_dev.sh --calib
                               # the ldir_sf_busy DEVICE rows' calibration: 1 GiB window,
                               # ring family on CHA X, G7 purity, G12 shadow compare; no cell.
                               # Needs M2 + M3 run dirs (defaults in the script).
```

**Partial-write bitstream only** (`TGEN_PW_ID` at BAR2 `0x05C8` / `0x04C8`
reads `0x0000_0000_0101_5057` on both ports; the image loaded on 2026-09-11,
tag `0x2026_0910_0400`, has it; the 2026-08-22 image does not). PCI COMMAND
must have Memory Space + Bus Master set first, or every BAR read is all ones:

```bash
sudo ./bin/tgen_pw_probe                # READ-ONLY: four BAR reads per bank, no task.
                                        # Exit 0 = the image supports partial writes.
                                        # ALWAYS RUN THIS FIRST after a reflash, and
                                        # before any --wstrb work: on an older image the
                                        # mask write vanishes and the engine keeps driving
                                        # all-ones, so a partial run would complete
                                        # successfully as a FULL-LINE WOWrInvF/ItoMWr
                                        # under a partial-write name.
sudo ./bin/pw_bytes_test --wstrb full64 --hint nc --lines 8 --node 1
sudo ./bin/pw_bytes_test --wstrb full64 --hint nc --lines 8 --node 1 --holder-cpu 36
                                        # The CONTROL arm, and it runs on EVERY image —
                                        # both PASS on the 2026-08-22 image
                                        # (512 B checked, 0 mismatches, each).
sudo ./bin/pw_bytes_test --wstrb lo8  --hint nc      --lines 8 --node 1 --holder-cpu 36
sudo ./bin/pw_bytes_test --wstrb lo63 --hint nc_push --lines 8 --node 0 --holder-cpu 4
                                        # The partial arms. On an old image these REFUSE
                                        # (exit 1) rather than pass by driving all-ones.
sudo ./bin/pw_bytes_test --wstrb lo8 --p0-wstrb alternating32 --port both \
                         --hint nc --node 1 --holder-cpu 36
                                        # Both ports, DIFFERENT masks: each port's
                                        # PWB_PORT line must show AW=W=B=lines, its own
                                        # witness and PBEATS=lines; a reused bank fails.
sudo ./bin/pw_bytes_test --wstrb lo32 --port p0 --hint nc_push --target hdm --holder-cpu 4
                                        # HDM (Host Bias). target_hdm comes from the PA
                                        # proof (hdm_pa_membership), never from a flag;
                                        # an unprovable PA is refused before any write.
```

The campaign's `--phase smoke` (`python/experiments/partial_write_paths/`) runs
this program over 266 cells — 7 topologies × 2 hints × 6 masks × p1/p0/both,
plus the two-mask pair — and gates every performance phase on it.

The probe also prints both strobe banks' current value. `TGEN_PW_WSTRB` is
sticky past soft reset and past process exit, so a bank that is not `full64`
after somebody's run means the next ordinary full-line write would silently be
a partial one — clear it with a 64-bit write of `0xFFFFFFFFFFFFFFFF` to
`0x04B8` and `0x05B8`, or by running any tool that calls `tgen_pw_disarm()`.

`prefetch_guard_test` is the odd one out: it needs **no FPGA and no BAR**, so
it is also the one smoke you can run while the device is wedged or while a
hardware question is open. Run it after any change under `src/platform/` that
touches the prefetcher path — it is the only automated check that a bandwidth
probe cannot leave this machine at MSR 0x1a4 = 0x2f. As found, this host reads
back `0x20` (the L2 AMP prefetcher already disabled, the four classic ones on),
and the test restores exactly that, not a constant.

Every one reports its verdict in its **exit code**, so `echo $?` after each,
or run them under `set -e`. Per-test criteria and a "if it fails, check this
first" column are in [`../tests/smoke/README.md`](../tests/smoke/README.md).

`tgen_batch_timing` no longer claims to measure the AXI handshake rate. At
N<=64, with one unrepeated task per point, the slope estimator's noise exceeds
the quantity it estimates — measured slopes ranged 1.37 to 2.27 across five
runs of an unchanged, healthy device. Use `src/bandwidth/` for the handshake
rate; use this tool for "does a batch pipeline at all".

---

## Tier 2 — re-baseline, because the refactor CHANGED behaviour

This is the part that actually matters, and it is not optional.

The migration replaced the old CPU-pinning and frequency-ramp code with
`plat_cpu`. That was a **bug fix**, and bug fixes move numbers:

| old behaviour | consequence |
|---|---|
| `FREQPIN_MAX = 2` | a probe pinning more than two cores silently dropped every pin past index 1. Those cores stayed near 800 MHz — and an un-ramped core answers *snoops* at DRAM class, not just its own loads |
| ramp exited immediately when the TSC was uncalibrated | every later sample was a downclocked lie that still passed the validity check |
| `sr_warmup_op_cpu` spun 1 ms | the PCU grants the top P-state after ~2.5 s. It looked like a ramp and was not one |
| 8 of 9 CHA-PMON copies did not mask to 48 bits | counter deltas carried bit-55 garbage |
| prefetcher restore wrote back 0 on a failed MSR read | prefetchers silently re-enabled mid-campaign |

The probes most affected are the ones that pin many cores:
`dir_upgrade_probe` (four cores), `holder_dist_probe` (one per holder), and
`hdm_pingpong_perf` (one per worker thread).

**Expect these numbers to move, and expect them to move in the direction of
being more correct.** A changed number here is evidence the fix landed, not
evidence of a regression.

### The validity gate, before you read any number

```
hot floor 22 ns  -> trustworthy
hot floor 44 ns+ -> the core is downclocked; the number is not a measurement
```

The `rdtscp` bracket is a fixed ~89 *core* cycles while the TSC is invariant:
22 ns at turbo, 44 ns at base, 113 ns at 800 MHz. Check the floor first, every
time. New runs record it as `hot_floor_ns` in `manifest.json`.

### Anchors to re-verify

Re-run the corners below and compare. These are physics, not conventions — if
one is off by more than a few percent, something is wrong with the *setup*,
not with the refactor.

| corner | expected | what it anchors |
|---|---|---|
| `S0.S0_I.S0_R` | **117 ns** | local DRAM read |
| `S0.S0_S.S0_R` | **45 ns** | LLC hit (`r_llc` 47) |
| `S0.S1_M.S0_R` | ~158 ns | cross-socket M holder |
| `S0.S0_E.S1_R` | ~156 ns | cross-socket E holder |
| `S0.S0_E.S0_W` | ~79 ns | local write to E |
| `HDM.S0_E.S1_R` | ~177 ns | HDM cross-socket |
| device self-hit `D_int` | **exactly 48 PLD cycles = 120.0 ns** | the FPGA-frame anchor |
| `nc` cycles/op | **1.0008** | zero backpressure — **from `bw_run` in open loop over millions of ops**, NOT from `tgen_batch_timing`, whose 64-op sweep cannot resolve it |
| HDM ping-pong peak | high-80 GiB/s | `doc/closed_issues/hdm_pingpong_bandwidth_latency.md` |

A 3-repetition host-side baseline taken just before the FPGA wedged is in
`log/refactor_hw_baseline/csl_summary.txt`. Its device and HDM corners are all
`median=0.0` — those were taken after the wedge and are worthless. The host
corners are good, and `S0.S0_I.S0_R = 117` hitting the DRAM anchor exactly is
what says the baseline itself is trustworthy.

### One convention change that is not drift: p75

`plat_stats` defines every percentile by **nearest rank**,
`idx = floor(q*(n-1) + 0.5)`. For the median that is *exactly* the old
`sorted[n/2]` — verified for every n from 1 to 2000, zero mismatches — and p25
matches the old `sorted[n/4]` too.

**p75 does not.** At n = 256 the new rank is 191 where the old code took 192;
at n = 3000 it is 2249 against 2250. One rank, always in the same direction.
It shows up in the `p75_ns` column of `latency_refs` and `holder_dist_probe`.
That is a definition change, not a measurement change — do not chase it.

### How much drift is real drift

**Not 5 %.** Measured run-to-run scatter on this box reaches **4.5 %** on
`HDM.S0_E.S1_R` with nothing changed at all. Use this rule instead:

> A migrated corner passes if its median falls inside the pre-migration
> 3-repetition `[min, max]`, **or** within 5 % of its median — whichever is
> wider. Fewer than 3 repetitions is not a baseline.

### Two integer checks that must match EXACTLY

Snoop counts are integers, not statistics. There is no tolerance.

```bash
sudo ./bin/coh_runner 0000:bd:00.1 --cell RAR.A.Hc.RD_SHARED.host --repeats 2
```
The BDF is a REQUIRED POSITIONAL argument and the flag is `--repeats`, not
`--iters`. The `clst_h2d=` count must equal the pre-refactor value. A single
snoop's difference is a real protocol difference.

Verified 2026-08-09: `RAR.A.Hc.RD_SHARED.host` and `RAW.A.Hc.RD_OWNED.host`
pass 6/6. `WAR.B.Hc.WR_NC.host` fails 6/6 with `phys=0x0` and
`tgen=invalid` — and fails **identically on the pre-refactor binary built from
`main`**, so it is a pre-existing bug, not a regression.

```bash
sudo ./bin/bw_run --case window_stream --hint shared \
     --window-bytes 262144 --alloc-bytes 2097152 --page 2M
```
`mops` must be within 2 % of **395 Mops/s** (open-loop bandwidth is a stable
quantity, not a heavy-tailed one). Landing near **182** means the window did
not take effect — that is the 384 KiB value, and it means the working set's
physical layout changed.

### Never publish a device bandwidth number without a miss witness

Hit and miss differ by 3.1x across a cliff, so a bare GiB/s is
under-determined: it could be the CXL link, or it could be a 256 KiB on-chip
SRAM the link never sees. `imc_cas_rd/op` is the witness — ~1.00 means every
operation reached DRAM, ~0.002 means a pure DCOH hit.

---

## Tier 3 — the work that is deliberately unfinished

Two things were left undone *because* they cannot be verified without
hardware. Do them in this order, after Tier 2 passes.

### 3a. The L2 `coherence/` layer — DONE 2026-08-09

Built and gated in one hardware session: `corner` (486-round-trip unit test,
in `make check`), `line_state` (the discriminator smoke test below), and
`instruments` (a known-answer window test). `cacheline_state_latency` now
adapts onto `coherence/line_state`; verified three ways — `--help` and both
`--dry-run` outputs byte-identical to the pre-extraction binary, the hardware
anchor corners reproduced (S read 47–51 vs the 45 anchor, interleaved
pre/post), and the gate:

| discriminator | measured | gate |
|---|---|---|
| two_core S keeper-store vs E keeper-store | **159 vs 23 ns (6.9x)** | > 3x |
| two_core S keeper-load stays cached | 22 ns | < 70 |
| evict: keeper survives / co-sharer core copy displaced | 22 / 127 ns | < 70 / >= 1.8x hot |
| instruments known answer (per forced DRAM read, home CHA) | 2.02–2.06 inserts/op | 0.7–6.0 |

**The planned "merge" turned out to have nothing to merge**: `coh_matrix`
derives its start states from op ordering and never had a construction
implementation. `line_state` is the one implementation, extracted verbatim.

Three traps the gate run exposed, now in the table below and controlled in
the tests: the prefetcher hides store upgrades from sequential sweeps; an
idle core sheds clean lines (C6); and the `evict` build's thrash cannot purge
the disposable socket's LLC copy (measured at 64/128/192/256 MB — reload
stays ~50 ns LLC-class), so `evict` leaves the co-sharer SOCKET still holding
S at LLC level. `two_core` remains the default for that reason too.

The same session fixed `host_s_build_state_probe`: its store discriminator
was prefetcher-dependent (it read "E" on a genuine shared pair); with
prefetchers now disabled for the run it reads F/S-class (write 134 ns), as
physics says it should.

### 3b. Retire `src/compat/`

Three superseded files still linked by not-yet-migrated callers, each with a
named replacement and a deletion trigger. See
[`../src/compat/README.md`](../src/compat/README.md). The blocker is
`src/bandwidth/`, which a separate workstream owns.

### 3c. Adopt the run-artifact contract more widely

`exp_init`/`exp_finish` and the `manifest.json` / `result.csv` / `report.txt`
layout are in place, unit-tested, and demonstrated by
`src/experiments/host_line_state/host_s_evict_probe.c`. The other probes still
use their own argv loops and print to stdout only.

This was left deliberately: converting ~30 CLI surfaces at once, with no way
to run any of them, would hand you a large surface to re-verify by hand for a
benefit that is real but not urgent. Convert them one at a time, each time you
next touch a probe for another reason, and check its `--help` output against
`log/refactor_after_structure/<name>.help.txt`.

**Since 2026-08-20 the contract also keeps the run's SAMPLES, and that is now
a reason to convert a probe rather than a side effect of converting it.**
Every probe here used to reduce thousands of per-sample latencies to four or
five numbers and `free()` the array, so a percentile nobody computed at run
time cost a hardware re-run (`doc/opened_issues/sample_data_discarded.md`).
An `exp_*` binary now leaves:

| path | what | who writes it |
|---|---|---|
| `raw/` | the reviewable per-cell logs | the probe |
| `raw_data/samples.txt` | a sparse histogram of **every** distribution the run summarised | `plat_dist_*`, automatically |
| `raw_datadir/` | per-sample vectors **in measurement order**, binary + `index.txt` | only a probe that calls `plat_samples_raw_u64()` |

The histogram costs ~0.5 MB per run and needs no probe change at all — it is
captured inside `plat_dist_u64` / `_q_u64` / `_dbl`, so converting a probe to
`exp_init` gets it for free. The ordered vectors cost ~3 MB per run and only
`host_bw_lat_probe` writes them so far.

Read either with `python/lib/run_samples.py`
(`tests/unit/test_run_samples.py` is the contract). **Check the manifest's
`sample_capture` first:** both sinks refuse to arm below 2 GiB free and record
`off:disk-low` rather than writing a short file that reads as complete — root
on this box has sat at 100 %. `samples_dropped` / `samples_raw_dropped` are
non-zero when a byte cap truncated a run, and a non-zero value there means
distributions were LOST, not that the file is merely shorter.

---

## Regression harness: what "unchanged" means

`scripts/capture_baseline.sh <dir>` snapshots every binary's `--help` output
plus the binary list. Two snapshots `diff -r` cleanly when nothing moved.

Three things legitimately differ every run, and seeing them is not a failure:
a live free-running counter register value, an ASLR address, and an unpinned
timing number. The post-refactor snapshot in
`log/refactor_after_structure/` differs from `log/refactor_baseline/` in
exactly those three places across all 49 pre-existing binaries.

## When something is wrong, check these first

| symptom | cause |
|---|---|
| every device corner reads `rc=1 median=0` | PCIe COMMAND lost Memory-Space/Bus-Master. A PCIe reset clears it |
| every programmable uncore counter reads 0 | the global PMON freeze bit (MSR `0x2ff0` bit 0) was leaked by a tool that exited without cleaning up |
| a "cross-socket read" at 25 ns | the op ran on the seed core — an L1 hit, not a snoop. Pass `--op-cpu-s0 4 --op-cpu-s1 36` |
| a hot floor of 44 ns or more | the core is downclocked. Do not read the bar |
| the FIRST run after idle reads ~45 % high, later runs settle | a cold **uncore**, not the core — MSR `0x620` = `0x817` lets it drop to 0.8 GHz. The core floor still reads 21 ns, so the usual gate does not catch it. Discard run 1, or pin: `wrmsr -p 0 0x620 0x1717` (and `-p 32`), restore `0x817` |
| a "DRAM read" at ~25 ns | the L2 AMP prefetcher. `cacheline_state_latency` writes MSR `0x1a4 \|= 0xF`, which does NOT include bit 5. Measured 2026-08-09: 25 ns with AMP on vs 120 ns with it off |
| a fake 50 ns "remote" load | the AMP prefetcher. MSR `0x1a4` must be `0x2f`, not `0x0f` |
| a keeper STORE on a supposedly-S line reads ~23 ns (E-class) | a SEQUENTIAL store sweep with HW prefetchers on: the RFO prefetch runs ahead, only the first ~8 lines pay the upgrade, the median collapses. Measured 23 vs 174 ns, same build. Disable prefetchers (0x2f) on every core that touches a test line, or randomize the order |
| a held line quietly becomes I / a stale-SF snoop appears | the holder core idled a few ms and C6 flushed its clean lines. Measured: co-sharer awake -> upgrade 175 ns; idled 50 ms -> 149 ns (stale-SF). Keep holder cores awake (spin), as bw_run's holders already do |
| after an `evict` build the co-sharer SOCKET still answers as a sharer | its LLC copy survives any linear read-thrash (64–256 MB swept, reload ~50 ns LLC-class) — scan-resistant LLC replacement. Only its CORE copy is displaced. Use `two_core` when a truly sole-sharer S matters |
| exact 15-minute gaps between corner mtimes | the device wedged and the sweeper is timing out |
| a status read returns 0 and a control write vanishes | a 32-bit MMIO access to a TGEN/CLST register. Use `rd64`/`wr64` |

The table above is not exhaustive — check for other known traps and
previously retracted claims before believing a surprising result.
