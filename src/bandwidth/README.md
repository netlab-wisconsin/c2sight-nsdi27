# `src/bandwidth/` — CXL.cache bandwidth harness (Goal 2)

Implements the measurement plan in
`doc/bandwidth_test_plan.md`; the
implementation plan is
`doc/specs/done/2026-08-02-bandwidth-harness-impl-plan.md`.
**Results live in
`doc/opened_issues/bandwidth/`,
one document per traffic class.**

Goal 1 (latency) asks *how long one cache-line transition takes*. Goal 2 asks
*how many of them per second the implementation can sustain, and what limits
that rate*. Different question, different instruments: the latency tools time a
single serialized op, this harness runs the generator wide open and measures a
service rate.

## Files

| File | Role |
|---|---|
| `bw_alloc.c` | Physically-contiguous NUMA buffers. Prefers hugetlb (2 MiB / 1 GiB — PA-contiguous by construction), falls back 1G→2M→4K and merges physically adjacent pages into a chunk list. The traffic generator walks a *linear PA range*, so without this a device stream is capped at the 64 lines of one 4 KiB page. Also owns `bw_node_pa_ranges()` / `bw_buf_pa_{within,outside}_node()`, which prove where a buffer physically is — the basis of the `target_hdm` guard below. |
| `bw_tgen.c` | The device actor. Streams `loops × buffer` of 64 B D2H requests, one TGEN task per contiguous chunk, over **one or both** AXI request ports (`--ports`), plus the in-fabric BSTAT witness, the TGEN self-report trace window (per-op latency under load) and the AXI valid/ready duty sampler (backpressure evidence). |
| `bw_host.c` | The host actor: pinned, frequency-ramped AVX2 stream workers for the DRAM/HDM controls and the "host reads a device-held line" case; plus the coherence setup states, and the `--cold-pass` mode that makes a size ladder measure memory instead of cache. |
| `bw_pmon.c` | CHA PMON event groups (only 4 counters exist per box, so events are grouped and one group runs per invocation) and the iMC CAS reader. Groups: `0 flow`, `1 occ`, `2 snoop`, `3 src` (the DIRTY location witness — SF_E/SF_S/LLC_M/LND), `4 src_clean` (the CLEAN one — LLC_S/LLC_E/SF_ANY/LND). A CLDEMOTE-placed clean L3 line reads ~0 on every counter group 3 carries, which is indistinguishable from "nothing fired" — that hole is why group 4 exists. |
| `bw_stats.c` | Pure logic: pairs TGEN trace ISSUE/DONE beats by `op_id` into per-op latencies, and computes percentiles. Unit-tested without root. |
| `bw_run.c` | `bin/bw_run` — the single-cell CLI. One process owns the buffer, the stream and every instrument, so the PA, the PMON handles and the FPGA driver share one address space. |

Sweepers and figures live in [`python/bandwidth/`](../../python/bandwidth/):
`bw_sweep.py` (the traffic-class ladders, the targeted-pressure corners, and the
`SRC.*` source-located curve families behind `--phase P0|P1|P2`),
`dcoh_hit_sweep.py` (the device-cache window ladder + ramp decomposition),
`plot_bw.py`, `analyze_targeted.py` / `plot_targeted.py` (fixed-window corners),
`analyze_source_curves.py` / `plot_source_curves.py` (the source curves).

## Coherence setup states (`--setup`)

A bandwidth number only means something once the starting state of the working
set is known. Every state below is established BEFORE the measured stream, and
the holder-backed ones keep their cores **alive, pinned and frequency-ramped**
for the whole run — a holder that is joined immediately drops to 800 MHz and
answers snoops at DRAM class, which silently stops the corner being a core
forward at all.

| setup | what it establishes |
|---|---|
| `none` | nothing; the only setup that never opens the BAR, which is what lets a host actor co-run against a separate device-actor process |
| `cold` | DCOH host-cache flush + CLFLUSH every line → Invalid everywhere |
| `cold_hdm` | as `cold`, plus `EXT_FLUSH_DEV` so the device's HDM cache is purged too |
| `dcoh_warm[:hint]` | one untimed device pass so the DCOH holds the set. The optional hint decouples the WARM hint from the MEASURED one — without it, warming an `nc` measurement is a no-op (RdCurr allocates nothing) and the row silently becomes the cold-DRAM row under an HMC-hit name |
| `host_dirty:C` | core C owns every line in M |
| `host_shared:C` | core C holds every line clean (flush first, or a bare load yields S, not E) |
| `host_llc:C` | core C loads then **CLDEMOTEs** every line → clean L3, no core copy. Must be done block by block (load 64 KiB → MFENCE → demote that 64 KiB): this L3 is non-inclusive, so a clean private victim is dropped rather than filled, and a whole-window load-then-demote places nothing |
| `host_dirty_evict:C` | M, then self-evict L2 → LLC-M with no core copy |
| `host_dirty_shard:k:c0,…` | k cores own DISJOINT 1 KiB blocks — the snoop fan-out lever. **Not** a capacity lever, see below |
| `host_dirty_split:k:c0,…` | k cores own DISJOINT CONTIGUOUS slices — the capacity lever: a k × L2 core-M source |
| `host_clean_split:k:c0,…` | the same split held CLEAN and SOLE (E): each core flushes **only its own slice**, then loads it. The E twin of `host_dirty_split`; `host_llc_split` (shared L3, no core copy) and `host_shared_multi` (k sharers per line) are different states, not substitutes |
| `host_llc_split:k:c0,…` | the `host_llc` placement run by k cores over contiguous slices. The L3 is shared, so this places FASTER, not bigger — which matters because a clean L3 line starts eroding the moment it lands |
| `host_shared_multi:c0,…` | every listed core holds EVERY line → k sharers |

**Why two split policies.** This part's L2 is 2 MiB / 16-way = 2048 sets, so the
set index repeats every 128 KiB. Under `host_dirty_shard`'s 1 KiB round robin,
core *i* touches only 2048/k of those sets and puts window/k bytes in them —
`window/128Ki` lines per set, which is exactly what one core walking the whole
window puts in every set. **Round-robin sharding cannot raise aggregate
residency by a single line**; it only spreads the snoop responses over more
cores. `host_dirty_split` gives each core one contiguous slice, which covers all
2048 sets uniformly, so k cores really do hold k × 2 MiB.

## The capacity cap (`--src-cap-bytes`, `--src-no-cap`)

Every holder setup places into a structure of finite size. When the window is
bigger than that structure the placement has two possible meanings, and they are
different measurements:

| | what happens above capacity | what the number means |
|---|---|---|
| **cap on** (default) | place the first `cap` bytes, **CLFLUSH the rest to I** | a KNOWN mixture: that prefix from the named source, the remainder from cold DRAM |
| `--src-no-cap` | touch the whole window; the tail evicts the head | "whatever survived" — the surviving fraction is not recorded and not knowable |

Cap-on is the default because it makes the corner **falsifiable**. The device's
`imc_cas_rd/op` witness must read about `1 − placed_frac`, and the rate must
interpolate between this row's plateau and the matching cold-DRAM row;
`analyze_source_curves.py` checks the first of those on every capped point. An
uncapped overflow has no predicted value to test against.

The auto cap is the structure's own size: `k × 2 MiB` for the core-M/clean-E
modes under a contiguous split, `2 MiB` under any other split (see above), and
the 60 MiB L3 for `host_llc*` / `host_dirty_evict`. Every device row records
`src_placed`, `src_placed_frac` and `src_cap` in its CSV `notes`, so a capped row
can never be confused with an uncapped one at the same window size. `--dry-run`
prints the same numbers before the run starts.

`--repeat-with-setup R` re-establishes the state and measures ONE pass, R times.
Use it whenever the stream CONSUMES the state its corner is named for: a stream
is thousands of passes, so a state destroyed on pass 1 contributes ~0 of the ops
and the steady-state number describes whatever the stream converged to instead.
The tail flush is load-bearing here: an allocating hint leaves the previous
pass's copy in the DCOH, so a merely-untouched tail would be served as a stale
device-cache hit on exactly the region the cap created.

## Cold host reads (`--cold-pass`, host actor)

The host worker's default loop **re-reads its slice for the whole window**, so a
working set that fits in cache is served *by cache* after pass 1 — and the row
still carries the target's name. Measured at 2 threads on a 2 MiB window:
`hdm` 279 GiB/s, `dram_s1` 253 GiB/s. Both are L2 bandwidth; neither touched its
memory. The same is true of the LLC plateau at 8–48 MiB, and it is *partly* true
even at 256 MiB, where the iMC witness reads **0.71–0.84 CAS per op** — 16–29 %
of a "saturation" stream is an LLC hit.

`--cold-pass` replaces the loop with rounds of

1. every worker `CLFLUSHOPT`s its own slice,
2. a phase barrier, so all workers are inside the same phase,
3. every worker walks its slice **exactly once** — and only this is timed.

Every measured byte then comes from memory at every working-set size, verified:
the timed phase reads **1.00 iMC CAS per op**. The flush phase is real work
(~0.7 read-CAS per line locally, plus ~1.5 write-CAS per line on a remote-homed
row as the in-memory directory is written back) and it is reported separately as
`cold_flush_s`, never folded into the rate.

Two properties travel with every number this mode produces, both in the CSV
`notes`:

| field | why it is load-bearing |
|---|---|
| `cold_pass_us` | the timed section brackets a barrier release and the slowest worker's finish. Under ~50 µs/pass that is a material share and the rate is a LOWER bound; `bw_run` prints a warning and the analyzer flags the cell. |
| `cold_settle_us` | `CLFLUSHOPT` is posted — `SFENCE` retires the instructions, not the uncore's invalidations. This inserts an idle gap between the flush barrier and the timed pass, so drain leakage can be *falsified* rather than assumed. Measured flat from 0 to 20 ms (256 MiB, 16 threads, ±1 %). |

Read-only (`--dir wr` is refused): a cacheable store to a flushed line is an RFO
whose read leg is already cold, and an NT store never reads at all.

The device-side counterpart is `--repeat-with-setup`, above; `--cold-pass` is
refused for `--actor device` and vice versa.

### Per-phase counting (`--cold-counter-phase`, ds 2026-09-11)

Under plain `--cold-pass --imc` the iMC counters bracket the whole call, so a
cold row's CAS counts cover every flush and every read
(`imc_bracket=wall_incl_flush`). `--cold-counter-phase P` switches to the
windowed loop in `bw_host.c`: every round is `flush | flush_tail | read |
read_tail`, `bw_coldwin.c` enables the home iMC CAS pair and the M2M dir set
in phase `P` of every round (`cycle` = all four), and the same number of
rounds then replays IDLE through the same boundaries. `P = none` is the same
loop with no counter. The counts go to `--cold-out DIR` (`summary.json`,
`rounds.csv`, `snaps.csv`), never into `notes`. Driver and reducer:
`python/experiments/cold_read_window/`. Method:
`doc/specs/2026-09-11-cold-read-window-ds.zh.md`.

## Request ports (`--ports 1|2`)

**One port saturates a one-request-per-PLD-cycle AXI interface at ~398 Mops/s,
so every device bandwidth plateau this project published before 2026-08-13 is
the GENERATOR's ceiling and not the device's.** `--ports 2` splits each task
even/odd across both engines — port 1 takes the even lines, port 0 the odd,
both at stride 128 — so the union of the two streams is bit-for-bit the walk
`--ports 1` would have made. Same lines, same order, same working set,
same hint, same allocation: only the number of request ports differs, which is
what makes a 1-vs-2 pair a controlled comparison rather than two experiments.

Read the RATIO, not the rate. It has exactly three readings:

| ratio | per-port `ar_stall` | means |
|---|---|---|
| ~2.0 | 0 on both | the published number was the generator; the real limit is higher and still unmeasured |
| ~1.0 | high on both | a shared resource behind the ports (this is what the DCOH allocation clamp looks like) |
| ~1.0 | 0 on both | a drain limit downstream of the ports |

Refused, each for its own reason: `--actor host` (a host actor has no ports —
use `--threads`); `--trace-window` (the RTL refuses a two-port start while the
CLST trace runs, because the ring takes one beat per cycle and two engines are
two sources — left to the hardware every cell returns `REFUSED` and looks like
a wedge); `--axi-sample` (`TGEN_DBG_AXI_CHAN` is a live PORT-1 snapshot and
cannot see port 0 even in principle); `--device-bias` (never exercised on
hardware at all, and a first Device-Bias measurement should not also be a first
two-port one). `--serialize` warns rather than refuses: it holds each engine to
one outstanding request, so it measures 2 × latency.

Results and the pair sweeper: `doc/closed_issues/dualport_rerun/`,
`python/experiments/dualport_rerun/`.

## The BSTAT witness (every device row, both port counts)

A device bandwidth number is under-determined without a witness, and the two
this harness carries fail differently:

- `imc_cas_rd_per_op` — *did the traffic reach DRAM?* ~1.00 = yes, ~0.00 = the
  DCOH served it. Hit and miss differ by 3.1×, so a bare GiB/s could be the CXL
  link or a 256 KiB on-chip SRAM the link never sees.
- `bstat_p{0,1}_ar_stall_frac` — *was the generator the limiter?* On the `nc`
  ruler a healthy row is **0 by construction**, because RdCurr at one AR per
  cycle is the AXI handshake maximum. Nonzero there means the row is about
  something other than the ports — usually the host uncore on a host target
  (an idle package backpressures the CXL IP and reads as a shared issue slot,
  stably and convincingly), the media on an HDM target.

BSTAT is armed inside `bw_dev_stream()` immediately after its own
`tgen_reset()` — that reset is folded into `bstat_disarm_strobe`, so an arm
placed before it reads back all zeros — and shuttered once at the end, so
`BAT_CYCLES` spans the whole stream including the host requeue gaps. That makes
`bstat_mops` a WALL-frame lower bound, comparable to `mops_wall` and **not** to
`complete_mops`. `bstat_rd_inflight_max` is a read counter and reads 0 on every
write row; on a read row it is the only tell for a leaked `TGEN_MODE[0]`, which
pins each port to one outstanding request while the batch still reports SUCCESS
and every identity still holds.

## Working set vs allocation (`--window-bytes`)

`--ws-bytes` sizes the **allocation**; `--window-bytes` sizes the **window the
device revisits each pass**. They have to be separable because the generator
walks a linear PA range with no address wrap: keeping one PA-contiguous run
needs a MiB-scale hugetlb allocation, while the working set under test may need
to be far smaller. A window at or below the DCOH capacity plus `--loops N` is
the device-cache-hit case — pass 1 fills, passes 2..N hit. With no window the
two are equal, so every pre-2026-08-06 row is unaffected.

`bw_dev_pass_lines()` and `bw_dev_max_task()` are derived from the real task
generator rather than re-deriving its arithmetic, so the reported working set
and per-task `TIMES` cannot drift from what the engine actually did.

**PA layout is a variable, not a detail.** The device cache is PA-indexed: the
same working set holds at 256 KiB on one hugepage and starts conflict-missing
below 128 KiB when spread over 4 KiB pages. Always record the page size.

## The two time frames (do not mix them)

A device run reports two different "seconds", and conflating them is the easiest
way to publish a wrong number:

- **Hardware frame** — `sum(TGEN_LAST_TASK_DONE[63:32]) / 400 MHz`. This is
  engine *busy* time only. It excludes the host's inter-task requeue gap, so it
  is the honest device **service rate**.
- **Wall frame** — host `CLOCK_MONOTONIC` across the whole stream, gaps
  included. This is the honest **delivered throughput**.

`duty = hw_seconds / wall_seconds` reports how much of the run the engine was
actually working. With `--chain queued` (one task kept queued in the 4-deep
CSR→AXI command FIFO) duty should sit near 1.0; a low duty means the headline
GiB/s is a host-requeue artifact, not a device limit.

`completed_ops` is a **hardware** count, not a software loop count: the engine
only reports `TASK_SUCCESS` after `resp_counter == TIMES`, having drained every
response in `ENG_WAIT_RESP`.

## Safety envelope

- **The device actor MAY target HDM, but only through a proof** (changed
  2026-08-09; it was refused outright before). `target_hdm` (`a{r,w}user[5]`)
  must be 1 for a PA inside the device's HDM range and 0 outside it, and
  misdriving it wedges the DCOH MSHR — only a power cycle recovers it, not even
  a CXL reset. The bit is therefore **derived, never declared**:

  1. `bw_node_pa_ranges()` (`bw_alloc.c`) reads the kernel's own memory-block map
     — `/sys/devices/system/node/node<N>/memory<M>` × `block_size_bytes` — to get
     the HDM node's physical window. `/proc/iomem` cannot do this: on this box it
     reports one undivided "System RAM" span across DRAM and HDM alike.
  2. `bw_run` proves **every chunk** of the buffer lies wholly inside that window
     before a single register is written, and refuses a mixed, out-of-range or
     unreadable case. "Cannot read the window" is treated as failure, never as
     "no constraint".
  3. The reverse is checked too: a host-DRAM device stream is refused if any
     chunk overlaps the HDM window.
  4. `--allow-device-hdm` is an outer gate so the capability cannot be reached by
     accident. **It only enables the check; it never supplies the bit.**
  5. `scripts/hdm_device_smoke.sh` walks 1 op → 64 lines → 4 KiB open loop →
     8 MiB **per hint**, with a `dev_ready.py` FSM gate between every step, so a
     wedge would happen with one outstanding request rather than sixty million.
     Run it before any device→HDM sweep.

  `bw_tgen.c` forwards `cfg->target_hdm` verbatim and does **not** check it — it
  holds the PAs but not the HDM window. The caller owns that invariant.
- **`WR_NC_PUSH` (ItoMWr) is not in the default sweep.** Back-to-back ItoMWr has
  a known wedge (`src/test/tgen_test_back2back.c`); an open-loop stream is its
  worst case. It is reachable via `--hint nc_push` for a deliberate, supervised
  probe.
- Every hardware poll loop carries a 5 s timeout, so an unattended sweep degrades
  to a failed cell plus the reset ladder instead of hanging forever.
- `cha_mon` leaves the uncore frozen on exit (MSR `0x2ff0`); `bw_run` clears it
  on both sockets after a PMON pass so later runs are not silently zeroed.

## Instruments that cannot share the bus

The TGEN trace drain and the AXI sampler both poll the BAR, and CHA MSR
programming perturbs BAR polling (established during the HDM ping-pong work).
`bw_run` therefore refuses `--trace-window` together with `--axi-sample`, and
either of them together with `--pmon-group`. Collect them in separate passes over
the same cell — which is what the sweeper does at plateau points.
