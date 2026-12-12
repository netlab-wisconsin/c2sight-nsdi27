# `rsf_ws_bwlat` — remote-socket HDM working-set bandwidth/latency

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

A host socket runs a **steady-state** read or write loop over a fixed working
set. Four requester/target paths are swept over the same 13-point working-set
ladder, and the experiment asks whether the treatment path is the only one that
changes when the working set crosses the old Remote Snoop Filter (RSF) knee:

| `path_id` | display | requester | target | role |
|---|---|---|---|---|
| `s0_s0dram` | `RS->RS DRAM` | S0 cores | node-0 DRAM | local-memory baseline |
| `s0_s1dram` | `RS->LS DRAM` | S0 cores | node-1 DRAM | crosses a socket, but host memory is not RSF-tracked |
| `s0_hdm`    | `RS->HDM`     | S0 cores | HDM node     | **the treatment** |
| `s1_hdm`    | `LS->HDM`     | S1 cores | HDM node     | device-local HDM control |

Four questions (spec §1):

1. Crossing the old knee band — does only `s0_hdm`'s serialized operation
   latency rise?
2. Does the same crossing lower `s0_hdm`'s **uniform** achieved bandwidth while
   the three controls do not move in the same working-set band?
3. At a fixed working set, does the above-capacity `s0_hdm` inflate latency,
   IPQ/RRQ residency and back-invalidation earlier as offered load rises?
   **Asked twice, by two different queue arms.** `B-common` puts all six queue
   rows on ONE absolute ops/s ladder taken from the smallest ceiling — the
   right instrument for choosing sweep A's rate, and unable to answer this
   question, because that ladder drives `s0_hdm@28MB` to 87 % of its own
   ceiling and `s0_hdm@12MB` to 2.2 %. `B-relative` gives every row its OWN
   calibrated ceiling, so a rung means "this fraction of THIS row's
   saturation".
4. Do read and temporal write land in the same capacity band, and does a dirty
   line's back-invalidation only amplify the penalty rather than rename a
   different structure "RSF"?

This experiment does **not** re-fit RSF entry count, set count or
associativity. The `16--24 MB` band on the figures is a **preregistered prior**
copied from the closed issue — cite that issue for it, never this experiment.

## Historical campaign references

`../../../doc/opened_issues/rsf_ws_bwlat/README.md`.
The `fixed`-mode runs (`--phase F0/F`, 2026-09-11 onward) report to
`../../../doc/opened_issues/fixed_rate_ws_rerun/README.md`,
Part B.

The design spec owns the methodology and **no measured number may be quoted
from it**. The predecessor experiment — the `victim -> fill -> victim re-read`
residency vote — and its figures are owned by
`../../../doc/closed_issues/hdm_remote_socket_cache_cap.md`.
That study's `Cross-Socket` line means "victim and fill are on two different
sockets"; it is **not** this experiment's `s0_s1dram`, and its four lines may
never stand in for these four paths.

## How to run it

Host-only: no BAR, no traffic generator, no `target_hdm`. Needs root for
hugepages, `/proc/self/pagemap`, `mlock` and `/dev/cpu/*/msr`.

```bash
make rsf_ws_bwlat_probe

# laptop-valid dry run: resolved paths, WS ladder, worker shards, pass order
./bin/rsf_ws_bwlat_probe --dry-run --mode ac --op read --out-dir /tmp/rswb_dry

# Phase 0 -- construction + the worker/pacer/sampling pilot. Run this FIRST
# and read its certificates before spending the machine on a formal campaign.
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase 0 --op read

# the frozen order: B -> select lowrate -> A+C, read first, then write
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase B  --op read
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase AC --op read \
     --from-b log/rsf_ws_bwlat/<the B run>
```

`--phase AC` **refuses** to start without `--from-b`: sweep A's rate is
selected mechanically from sweep B by the rule in spec §4.3, never by hand.
It now runs **three** cells per `(rep, ws)` — `lowrate`, `balanced_unpaced`
and the `unpaced` diagnostic — in a rotating order; `--ac-modes` narrows that
set when a phase deliberately wants fewer.

Spec rev 2 inserts one phase between `B` and `AC`, and it is a **gate**:

```bash
# Phase 1 (spec 4.5): does the pool split follow the SHARD or the CPU?
# Two arms, each holding one variable still. It publishes nothing.
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase D --op read \
     --arm d_shard --extra --sampling off --fixed-window --shard-rotate-per-rep
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase D --op read \
     --arm d_seed  --extra --sampling off

python3 python/experiments/rsf_ws_bwlat/discriminate.py \
     --d-shard log/rsf_ws_bwlat/<d_shard run> \
     --d-seed  log/rsf_ws_bwlat/<d_seed run>
```

A `FOLLOWS_CPU` verdict means **stop**: the split is a property of the cores,
not of the addresses, and the right next step is a CPU/CHA/frequency audit
rather than a new bandwidth metric. `discriminate.py` exits 2 in that case.

The 2026-08-29 queue-load patch adds a second queue arm, `BR`. It is
independent of the `B -> AC` chain: it selects no `lowrate`, is not a
prerequisite of `--phase AC`, and does not replace `--phase B`.

```bash
# the ladder shape, the sampler mapping and the cell count, with no hardware
./bin/rsf_ws_bwlat_probe --dry-run --mode br --op read --out-dir /tmp/rswb_br \
     --br-ceilings 12,10,8,40,30,25

# the real run: 5 balanced_unpaced calibration cells per queue row, then each
# row's own 10-fraction ladder plus its own unpaced endpoint.
# --min-work-s 4 is MANDATORY here, not a preference -- see blind spot 21.
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase BR --op read \
     --extra --epoch-group 32 --epoch-lead-max 1 --min-work-s 4 --max-work-s 8
```

If any queue row fails calibration — fewer than 3 `uniform_perf_admitted`
cells, or `IQR/median > 0.05` — the whole BR run **refuses before the ladder
starts**. A `target_fraction` of a ceiling the machine did not hold still is
not a normalized load. `--br-ceilings` bypasses the calibration and exists for
the dry run and the smoke only; a run that used it says so in its manifest
(`own_ceilings_supplied`) and its ceilings are not evidence about that run's
machine state.

The 2026-09-11 fixed-rate rerun adds the `fixed` mode: `lowrate`'s machinery
(per-issue pacer, sampling on) at ONE absolute rate the user gives with
`--fixed-ops-s`, and one cell publishes both the latency (`sample_p50_ns`)
and the bandwidth (`uniform_progress_line_gbps`). Every `(path, ws, rep)`
also gets a `balanced_unpaced` twin, the same-run ceiling that decides
`saturated`; the two cells alternate by the same seeded rule as A+C.

```bash
# the cell plan, the offered load and the per-rep mode order, no hardware:
./bin/rsf_ws_bwlat_probe --dry-run --mode ac --op read --out-dir /tmp/rswb_f \
     --ac-modes fixed,balanced_unpaced --fixed-ops-s 128e6

# F0: the same-boot ceilings c_min = s0_hdm@32 and c_ctl = s0_s0dram@32
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase F0 --op read --label ceiling
# F: the main figure's rate (role A: R <= 0.60 c_min), then the sibling
# (role B: 1.50 c_min <= R <= 0.20 c_ctl). Each refuses a rate that fails.
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase F --op read \
     --from-f0 log/rsf_ws_bwlat/<the F0 run> --fixed-ops-s 128e6 --fixed-role A
sudo python3 python/experiments/rsf_ws_bwlat/run_rsf_ws_bwlat.py --phase F --op read \
     --from-f0 log/rsf_ws_bwlat/<the F0 run> --fixed-ops-s 512e6 --fixed-role B
```

A `fixed` cell's `G_RATE` is computed exactly as `lowrate`'s. The reducer
then classifies it (spec 2026-09-11 §5.2): admitted when every fatal gate
passes; **saturated** — admitted, drawn hollow — when `G_RATE` is its only
fatal gate, its raw aggregate is >= 0.90 x the same run's `balanced_unpaced`
ceiling at that `(path, ws)` and its bin CV <= 0.10; rejected otherwise. The
three verdict columns are EMPTY in `result.csv` and filled in
`analysis/gates.csv` and `analysis/fixed_rate_table.csv`.

## Known blind spots

Copied verbatim from spec §10.1, plus one this implementation adds.

1. **32 MB is a deliberate ceiling.** It is enough to give the old RSF band an
   above-capacity control, but this experiment does not demonstrate a plateau
   at larger working sets and does not measure the LLC knee.
2. **`target` is not a cold memory access.** The buffer is allocated in the
   target range; after warmup the lines can and should stay in the private
   caches and the LLC. Only capacity/replacement sends them back to the home
   or to HDM.
3. **The permutation is a mechanism workload, not an application trace.** Each
   epoch is uniform and without replacement; nothing here extrapolates to
   Zipf, hot/cold or phase-changing workloads.
4. **The working set is a socket aggregate** — the union of several disjoint
   per-core shards, not one single-threaded 32 MB pointer chase. Change the
   worker topology and it is a different experiment.
5. **Sampled latency is not the mean service time of every operation.** The
   sampled op is explicitly serialized; the write sample also contains an
   `mfence` and the store-buffer drain ahead of it. Its virtue is that it
   exposes queueing; its price is that it may not be called ordinary store
   retirement latency.
6. **`achieved_line_gbps` is a 64 B line-equivalent rate.** A read consumes one
   word and a write updates one payload word; the real UPI/CXL/HDM bytes will
   be larger than, or simply different from, this number because of RFO,
   snoops and writebacks.
7. **The unpaced maximum is a fixed-topology maximum.** Phase 0 only proves
   that adding workers no longer raises the treatment ceiling. It is not the
   machine's absolute peak over all core counts, batch sizes and patterns.
8. **There is no direct RSF counter.** `TOR_INSERTS.IPQ` and `SNOOPS_SENT` are
   back-invalidation *consequences*. The memory-type and local-HDM controls
   remain the decisive evidence for attributing an effect to the RSF.
   `SF_EVICTION` is the local-SF control, not the RSF.
9. **A queue counter may go blind.** When ambient traffic or a small inserts
   denominator makes occupancy/inserts meaningless, the latency and bandwidth
   of that cell can still be valid — but nothing may be named a queue effect
   on that cell.
10. **The 2M PA layout is part of the experiment.** Nothing here generalises to
    a 4 KiB scattered layout, and no entry count or associativity may be
    inferred backwards from a crossing.
11. **Sweep A's `lowrate` is selected by sweep B.** The selection rule is
    frozen in advance and published in full, but A is not a configuration
    choice independent of B, and the target may never be swapped afterwards
    for a better-looking curve.
12. **Read and write do not share a latency semantics.** The two columns may be
    read side by side for the crossing and for relative change; the absolute
    extra nanoseconds a write costs over a read may not be called RSF.

13. *(this implementation, rewritten for ds rev 2)* **An unbalanced pool has
    two possible causes and they need two names.** `achieved_mops` is a SUM
    over 22 workers while `measure_epochs` is a MINIMUM, so a co-tenant on
    some of the worker cores leaves part of the working set barely swept while
    the headline rate still looks healthy. Measured on 2026-08-28: a
    concurrent campaign on socket-0 cores produced a **2.8× spread** in
    per-worker operations, in contiguous CPU bands, far below the RSF knee.
    But the effect this experiment MEASURES produces the same shape — on
    2026-08-29 the treatment path split **23.9×** at 16 MB and **34.0×** at
    18 MB against ~1.17× on both sides, seed-sensitive and path-local.
    Rev 1 gave both the same gate and the read figure lost every repetition at
    16, 18 and 22 MB. Rev 2 separates them:
    - `G_TOPOLOGY` keeps the static and execution conditions only (socket,
      node, SMT sibling, affinity, a clean start line, worker participation).
      It is performance-fatal.
    - `G_POOL_SPLIT` carries the distribution. It reads
      `worker_balance_no_sampler` — the spread with the SAMPLE WORKER left
      out, because a fixed sampler is the pool's slowest worker by
      construction and it sits in the ratio's denominator. It is **not** fatal
      to `perf_admitted`; it is fatal to `uniform_perf_admitted`.
    **So: a split cell is a result, not a rejection.** Read its
    `raw_aggregate_*` as an opportunistic aggregate and its
    `uniform_progress_*` as the working set's sweep rate, and never read the
    first as the second.

14. *(this implementation)* **`sampled latency` is ONE shard's latency.**
    Rev 2 turns the sampler OFF on bandwidth cells for exactly this reason,
    so `sample_count == 0` there is the configured state and `G_SAMPLE` does
    not apply; latency is answered by the `lowrate` cells alone.
    ds §3.5 fixes a single `sample_worker`, so every latency column describes
    the working-set slice that one core owns. That is only representative
    while every shard has the same fate. Above the capacity knee that is an
    assumption, not a fact — which shard's lines keep their tracking entry is
    a property of the replacement policy — so a bimodal or unstable
    `sample_p50_ns` across otherwise identical cells should be read as
    "shards differ", not as run-to-run noise. `worker_balance` is the
    companion witness: a balanced pool with an unstable sampled p50 is the
    signature.

15. *(this implementation)* **The affine permutation is a constant stride in
    index space.** `(a*i + b) mod n` advances by `a` lines every step, so it is
    only non-sequential *in effect* while `G_PREFETCH` holds — every
    participating physical core has MSR 0x1a4 in the requested off state. If
    the prefetcher bracket ever leaks, `permute` and `sequential` converge and
    the pattern axis stops meaning anything. The walk is stepped
    incrementally (`rswb_perm_next`, one add and one conditional subtract)
    rather than evaluated as `(a*i + b) mod n` per operation: the two 64-bit
    modulos cost ~40-80 cycles and made the loop **compute-bound rather than
    memory-bound** — an L2-resident shard measured 19.5 ns per operation
    before the change and 2.1 ns after, and every paced target above about
    8 Mops per worker was unreachable for the same reason. A unit test proves
    the stepper and the definition generate the same sequence.

16. *(this implementation, ds rev 2)* **`balanced_unpaced` is a workload with a
    constant in it.** The published bandwidth comes from a mode where a worker
    that leads the pool's slowest by more than `epoch_lead_max` epoch groups
    runs register-only ballast until the pool catches up. That makes the number
    mean "the rate at which the whole working set advanced" — but it is not
    the aggregate a completely unsynchronised pool would reach. The credit and
    its Phase-0 certificate (< 1 % throughput cost on the three control paths)
    are part of the result and travel with the figure. The free-running
    `unpaced` mode is still measured beside it, as the mechanism diagnostic
    that shows the split; it is never a main-line median.

17. *(this implementation, ds rev 2)* **fast/slow is a RATE classification.**
    Under the credit every worker ends the window with nearly the same
    operation count, so the split shows only in `busy_ns` — the time each
    worker was actually walking, with the credit ballast excluded. All the
    fast/slow columns are computed from `ops / busy_ns`, never from `ops`.
    A reader who classifies on raw op counts under `balanced_unpaced` will
    find no split at all and conclude the wrong thing.

18. *(2026-08-29 queue-load patch)* **`achieved / own ceiling` is not
    `offered RSF request rate`.** Two rows at the same `target_fraction` are
    each near their own workload ceiling; they are **not** presenting the
    uncore with the same arrival composition. A below-capacity row's
    operations are largely private-cache hits, so the same fraction buys the
    RSF far fewer requests there than on the treatment row. The x axis says
    "this fraction of this row's saturation" and nothing more.

19. *(2026-08-29 queue-load patch)* **`target_fraction > 1` is a saturation
    probe, not an open-loop arrival process.** The pacer REBASES its deadline
    when it falls behind instead of banking debt, so asking for 1.15x the
    ceiling does not accumulate an unbounded software queue the way a classic
    open-loop generator would. What those rungs measure is what the machine
    delivers and how its tail behaves when asked for more than it has. A cell
    that delivers less than it was asked for at or above 0.95 is marked
    `load_saturated`; that is a RESULT, it enters the figure with a hollow
    marker, and it sets no gate.

20. *(2026-08-29 queue-load patch)* **The sampler rotates, but one repetition
    still samples one shard.** `B-relative` moves the sampler with
    `(rep + queue_row + rung) mod worker_count`, which removes the fixed
    survivor bias blind spot 14 describes. It does not turn a cell's latency
    into a pool average. If latency is visibly bimodal across shards, the
    **bimodality must be reported** — a cross-repetition median that smooths
    two modes into one number is exactly the thing this experiment has
    already been burned by elsewhere.

21. *(2026-08-29, measured)* **Four of the six queue rows are core-bound, and
    the 2 s WORK window cannot hold them steady.** At 22 workers a 12 MB
    working set is a 545 KB per-worker shard and a 28 MB one is 1.3 MB -- both
    inside the 2 MB L2 -- so `s0_hdm@12MB` and all three 28 MB controls run
    private-cache-resident at 9.5-10.8 Gop/s. Only `s0_hdm@20/28MB` (319 and
    233 Mop/s) actually leave the private caches, which is the treatment
    effect itself. Measured 2026-08-29: at `--min-work-s 2` those fast rows
    show a 100 ms bin CV of 0.05-0.17 and **all five** of `s0_hdm@12MB`'s
    calibration cells fail `G_RATE`, so BR refuses to start. At 4 s the same
    row gives 3/5 admitted with `IQR/median = 0.0087`; at 8 s, 3/4 admitted
    with 0.031. **Run BR with `--min-work-s 4`.** This loosens no gate -- 2 s is
    a floor in ds section 3.6, not a fixed value -- and lengthening only the
    calibration would not do: `s0_hdm@12MB`'s top five rungs (0.85-1.15) sit at
    its own ~10 Gop/s ceiling and would be deleted by `G_QUEUE_RATE`'s bin-CV
    clause, which is exactly the part of the curve H4-relative compares
    against 28 MB. The cost is 4.3 -> 13.2 s per cell.

22. *(2026-08-30, measured)* **The queue-residency witness only exists on the
    two memory-bound rows.** Non-blind `s1_rrq_tor_ns` rung coverage from the
    first formal BR run, out of 11 rungs: `s0_hdm@20MB` 11, `s0_hdm@28MB` 11,
    `s0_hdm@12MB` 3, `s0_s0dram@28MB` **0**, `s0_s1dram@28MB` 1,
    `s1_hdm@28MB` 1. The four cache-resident rows hit in the private caches and
    generate almost no RRQ requests, which is correct behaviour and not a
    counter fault. Two consequences. A "the controls do not show the same
    shape" test has no control curve to run against, so it must report
    UNTESTED rather than silently counting as support. And a knee computed on a
    one- or two-point curve is noise: the first run's H4 was refuted in part by
    exactly that. See the patch's section 5.1 for the coverage precondition
    this now requires.

23. *(2026-08-30, measured)* **The `0.85` rung dies on every core-bound row.**
    Survival across 1650 ladder cells: 97-100 % on every rung except `0.85`,
    which is 50/150 = 33 %. The loss is 25/25 on each of `s0_hdm@12MB`,
    `s0_s0dram@28MB`, `s0_s1dram@28MB` and `s1_hdm@28MB`, and zero on the two
    memory-bound HDM rows. The ceiling is calibrated with `sampling=off`
    (patch section 3.1) but the ladder runs with the sampler on, so a core-bound
    row cannot reach 0.85 of its sampling-off ceiling — and 0.85 is the only
    rung both too high to pace and too low for the `>= 0.95` saturation
    exemption. Patch section 3.1.1 has the two candidate fixes.

24. *(2026-08-30, measured)* **Not every working set has a ceiling, so not
    every working set can enter the relative ladder.** `s0_hdm@16MB` over 20
    calibration cells returns 456 to 2767 Mop/s -- a **6.06x** spread -- and
    **all 20 cells carry `pool_split = 1`**, with 5 to 11 of the 22 workers
    below half the fastest worker's service rate and the membership changing
    every repetition. `worker_balance_no_sampler` stays at 1.00-1.01
    throughout, so the op counts are level and the split is visible only in the
    service rate. A `s0_hdm@20MB` control measured in the same batch gives
    320.78 Mop/s against the first campaign's 321.21, **0.13 % apart**, so this
    is 16 MB's own behaviour and not machine drift. 16 MB sits on the RSF
    capacity boundary: which shards keep their tracking entries, and how many,
    is redrawn on every run. `target_fraction` needs a stable denominator, so
    the patch's `IQR/median <= 0.05` gate correctly REFUSES this row -- do not
    widen it to get 16 MB onto the normalized figure. The transition band is
    described on the working-set axis instead (`preview.pdf` panel (b) and
    `data/pool_split.csv`); the two axes are not interchangeable.

Blind spots 25–33 belong to the `fixed` mode (spec 2026-09-11 §10.1 and
§10.3, translated in full).

25. **The offered load is fixed, not the achieved rate.** In a `saturated`
    cell the pool cannot keep up, `achieved < offered`, and the latency there
    is the row's latency at its own ceiling, queueing included. It may not be
    read as "the capacity latency at a fixed rate". The hollow marker is that
    warning.
26. **The pacer waits for a token by spinning.** A paced core is busy
    waiting, not idle, so there is no idle-neighbour turbo artifact; but its
    loads leave in `batch_lines` bursts, so the private-cache miss timing
    differs from a free-running core. Nothing here measures more than the
    core clock to prove this harmless.
27. **The token size sets how smooth the offered load is.** `batch_lines`
    lines are released at once, so below the microsecond scale the load is a
    burst, and the ns-scale sampled latency can see it.
28. **One boot, one campaign.** Quote the knee band and whether the fixed
    and the unpaced curves share it, not the shape of every point.
29. **`sample_worker` is ON in a `fixed` cell.** In a saturated cell it
    slows the pool by a few more percent (rev 2 §3.5 turned it off for
    exactly this), so a saturated cell's achieved rate reads slightly low.
    `ceiling_ref_mops` is unaffected: it comes from the sampling-off
    `balanced_unpaced` twin.
30. **A `fixed` cell's latency is one shard's sampled p50** (blind spot 14).
    The sampled shard can survive after most of the pool's shards have lost
    their entries.
31. **R_A sits far below the controls' ceilings.** At R_A the three controls
    are nearly idle paced pools, so their latency is a rail, not a latency
    under load. That is the design (one offered load for all four paths),
    but a flat control may not be read as "the control does not change under
    load".
32. **16 MB has no stable ceiling** (blind spot 24). When that rung's five
    `balanced_unpaced` cells have IQR/median > 0.05, `ceiling_ref_mops` stays
    empty, `saturated` cannot be decided, and `G_RATE`'s verdict stands.
33. **The write half is still not run.**
