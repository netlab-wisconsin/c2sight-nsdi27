# `cacheline_latency` — what does one coherence transition cost?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer?

One **corner** at a time: a cache line with a known home, held by a known
agent in a known state, then one operation against it from a known place.
Five axes — `home . start_node _ start_state . op_node _ op` — written as e.g.
`S0.S1_M.S0_R` (socket-0 home, socket-1 M holder, socket-0 read).

The point is not a single latency number but a *matrix* of them, dense enough
that the differences between corners identify which structure each cost comes
from. Four instruments run around every corner: host TSC timing, the FPGA's
own cycle counter for device operations, CHA uncore PMON, and the CLST trace
of what the device actually saw.

## How to run it

Needs root. Device and HDM corners also need the BAR armed
(`sudo setpci -s 0000:bd:00.1 COMMAND=0x006`).

```bash
# one corner
sudo ./bin/cacheline_state_latency --home S0 --start-node S1 --start-state M \
     --op-node S0 --op R --op-cpu-s0 4 --op-cpu-s1 36 --freq-pin \
     --out-dir log/csl_one

# the whole matrix
sudo python3 python/experiments/cacheline_latency/cacheline_state_lat_sweep.py \
     --op-cpu-s0 4 --op-cpu-s1 36 ...
```

`--m-construct fwd` (M start state only) puts a HOME-socket store in front of
the start-node store, so the start node's RFO is served by a forward and the
home CHA allocates a HitMe entry; `dram` (default) is the plain store, served
from memory, no entry. Design: `doc/specs/2026-08-28-fwd-hitme-breakdown-ds.zh.md`.

`--i-construct plain|read|write` (I start state only) chooses how the I state is
built. `plain` (default) is the historical CLFLUSH, and it does **not** control
the home's in-memory directory: a flush of a line this core does not hold, or
holds clean, has nothing to write back, so it reaches the home with no directory
update and the physical frame keeps whatever its previous owner left. `read`
puts a start-node LOAD in front of the flush, which is what writes the
directory — so the START NODE'S SOCKET becomes the directory lever
(`--start-node S0` on an S1-homed line ends dir=A, `--start-node S1` ends
dir=I). `write` uses a store instead; it was tried and does not separate the
arms. Design: `doc/specs/2026-09-04-d2c-return-path-ds.zh.md`, results
`doc/opened_issues/d2c_return_path/`.

`--dry-run` prints the plan and touches no hardware. It needs no root and is
what `make check` uses to smoke the argument handling.

**`--op-cpu-s0 4 --op-cpu-s1 36` is not optional in practice.** See the blind
spots below.

## Known blind spots

**Two clocks, and they must never be mixed.** Host operations are TSC-timed in
the host frame. Device operations (`op_node=CXL`) are timed by the traffic
generator on the FPGA's 400 MHz clock, transaction-only. A device read
therefore has **no `T_floor` and no host request leg**. Decompose a device
number by differencing device corners against each other — never by
subtracting host legs from it.

**Device-cell PMON is RAW, not WORK−IDLE.** For a device corner the counters
run over one long FPGA window, so the figures balloon to 1e4–1e5 and are not
attributable per operation. Use the latency and the CLST trace for device-side
truth, not the PMON columns. A related trap: a device corner's PMON replay
converges to device-E after the first cycle, and RdShared/RdOwn on E hit
internally with no wire traffic — so `imc_reads ≈ 0` is **not** evidence that
no DRAM read happened.

**A diagonal corner measures an L1 hit, not a snoop.** When
`start_node == op_node` the seed core and the op core default to the same CPU.
Pass `--op-cpu-s0 4 --op-cpu-s1 36`. The tell is a median near the timing
bracket floor — or a "cross-socket read at 25 ns", which is physically
impossible. This cost a full re-run once.

**The state construction here is a second implementation.**
`../coh_matrix/coh_cell.c` carries a parallel one, so "the S state" can
currently mean two different things in the two experiments. Merging them is
gated on a hardware discriminator; see
[`../../../doc/testing.md`](../../../doc/testing.md) Tier 3a. Until then, do
not compare an S corner from this tool against an S cell from `coh_matrix`
without checking how each was built.

**`--s-construct` matters more than it looks.** `two_core` is the default and
is device-free, verified genuine S. `device` never yields plain S — it gives
E, F or S depending on the corner. `mature` has contaminated PMON, because its
thrash lands on the home socket; use it only for the *latency* of
non-invalidating device reads.

**A downclocked core reads as protocol cost.** Check the hot floor first: 22 ns
means turbo and a trustworthy number, 44 ns or more means the core was
downclocked and the bar is not a measurement.

**`--m-construct` names a construction, not a regime.** Whether the timed op
hit HitMe is read from the home CHA's `hitme_hit` / `dir_lookup_*` per-op
figures (`--pmon-cha-calib --cha-pin X --cha-bucket N`), never from the flag.

**A device write-fence number carries a ~30 ns barrier floor.** The fenced
per-op time is the write's own AW→B plus the barrier task's, and the barrier
waits for nothing on host-memory `WOWrInvF`/`ItoMWr`/`RdOwnNoData` — its own
AW→B is 27.5 ns idle (TGEN trace, `log/wowrinvf_breakdown/v1_20260903`). Read
bars have no such constant. `--trace` gives the write-alone number per op.

**Device-write TOR residency is readable** (PASS_N: `TOR_OCCUPANCY /
TOR_INSERTS .PRQ_NON_IOSF`, PASS_O: PRQ rejects). Pin the uncore (MSR `0x620`)
for the run, or `tor_occ_prq / tor_ins_prq` has no ns conversion.

**The bucket only covers the PMON replay — and the two can be in different
COHERENCE STATES, not just on different CHAs.** The timed phase uses whole
random pages, so the latency median is averaged over every CHA while the
counters come from CHA X. Worse, the bucket's N lines are allocated once and
reused for every window, so anything sticky about them — the home's in-memory
directory bits above all — is a property of those lines and not of the timed
phase. Measured 2026-09-04 (`doc/opened_issues/d2c_return_path/` §2.3): on the
same cell the bucket read `dir_lookup_snp` ~0.85 while a perf bracket over the
timed phase itself showed the timed lines were dir=I. Do not explain a median
with a counter without first showing the two populations are in the same state.

## Layout

Split out of a single 1923-line file. `csl_internal.h` holds the shared types
and every cross-file declaration; it is private to this directory.

| file | owns |
|---|---|
| `main.c` | CLI, corner dispatch, the repetition loop |
| `host_arm.c` | page allocation, state construction, the timed host operation |
| `device_arm.c` | the traffic-generator side and its FPGA-frame timing |
| `pmon_figs.c` | the CHA / M2M / iMC pass schedule and counter plumbing |
| `report.c` | CSV columns, the brief, and the stdout prose |
