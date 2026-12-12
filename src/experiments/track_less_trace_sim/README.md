# track_less_trace_sim

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Two halves share this directory. The **trace half** (`trace/`, everything named
`tlt_*`) produces deterministic memory-reference traces from real workloads. The
**C model half** (everything named `tl_*`) replays those traces against
coherence-tracking policies. This README covers the trace half; the C model adds
its own sections when its execution sheet is worked.

Nothing here touches the FPGA, the CXL link, PMON counters or MSRs, and nothing
here needs root. It is offline analysis code.

**Status (2026-09-08): the pilot is captured.** All ten of the execution
sheet's §0.9 workloads sit under `log/track_less_trace_sim/traces/`, about
680 MiB of them, and every hard gate (G-T1, G-T2, G-T5, G-T6) passes on all
ten. Four pre-registered `expect` cells came out different from their
prediction; no gate catches that kind of miss, so they are listed by hand in
the python half's README, blind spot 1.

## What question does this answer

Not a question about the machine — a question about the *inputs* to one.

The track-less argument needs to know what a coherence-tracking structure would
have to hold for a real workload, cycle by cycle, under policies that do not
exist in silicon and therefore cannot be measured. That requires a trace: a
fixed, ordered, reproducible list of the memory accesses one program made, so
that every policy is replayed against **exactly** the same reference stream and
any difference between two policies is the policy, not run-to-run variation.

So the question this half answers is: *what did this workload's ROI actually
access, in what order, and can that be reproduced byte-for-byte?* It deliberately
answers nothing about latency, bandwidth, or the device.

## Historical campaign references

`doc/opened_issues/track_less_trace_sim/README.md`
— the input trace registry. It carries no host numbers.

Methodology, and the authority when this README and it disagree:

- `doc/specs/2026-09-08-track-less-trace-plan.zh.md`
  — the trace execution sheet. Section 0 freezes what a trace *is*: the record
  format, the static instruction table, the manifest keys, the capture
  environment, the ROI markers, the six gates and the pre-registered workloads.
- `doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md`
  — the design spec both halves refine.

## How to run it

The pieces, in the order they depend on each other:

```bash
# 0. once: QEMU 8.2.2 linux-user WITH TCG plugins, and the plugin header it was
#    built from.  Ubuntu's `qemu-user` package is compiled without plugin
#    support -- it rejects `-plugin` outright -- so the pinned 8.2.2 tarball has
#    to be built from source.  No root: glib, the one missing dependency, is
#    staged into $TLT_ROOT/toolchain/sysroot with `apt-get download` +
#    `dpkg-deb -x`.  Full steps, including the .pc rewriting: sheet section 11.15.
export TLT_ROOT="$PWD/log/track_less_trace_sim"
cd $TLT_ROOT/toolchain && tar -xJf qemu-8.2.2.tar.xz
mkdir -p qemu-8.2.2/build && cd qemu-8.2.2/build
../configure --target-list=x86_64-linux-user --enable-plugins --disable-system \
             --disable-docs --prefix=$TLT_ROOT/toolchain/qemu-8.2.2-install
make -j64 && make install
# then record it.  tlt_toolchain.py defaults to THAT binary, not the qemu-x86_64
# on PATH, and refuses to overwrite a good toolchain.json when the binary it
# picked fails its plugin probe.  --qemu <path> overrides the search.
python3 python/experiments/track_less_trace_sim/tlt_toolchain.py

# 1. the container library, the trace tool and the hand-computable workloads
make tlt_trace_tool tlt_synth
make check                                          # runs tlt_format_test, tlt_io_test

# 2. the QEMU TCG plugin (NOT in `make all`: it needs qemu-plugin.h from outside
#    the repo -- QEMU_PLUGIN_INC, which defaults to $TLT_ROOT/toolchain)
make tlt_plugin                                     # -> bin/libtlt_memtrace.so

# 3. the traced workloads: fetch, mark the ROI, build with the frozen flags
python3 python/experiments/track_less_trace_sim/tlt_fetch_build.py

# 4. capture one pre-registered workload, or all of them
python3 python/experiments/track_less_trace_sim/tlt_capture.py --workload synth_scan2_1k --twice
python3 python/experiments/track_less_trace_sim/tlt_capture.py --pilot

# 5. read a trace back
./bin/tlt_trace_tool verify log/track_less_trace_sim/traces/<trace_id>
./bin/tlt_trace_tool stat   log/track_less_trace_sim/traces/<trace_id>
./bin/tlt_trace_tool dump   log/track_less_trace_sim/traces/<trace_id> --limit 40 --split
```

`dump` prints the process-absolute `instruction_seq`, so add `--roi-relative`
before diffing two captures of one workload — otherwise every row differs by the
same constant. Two `stream_copy_small` captures differ in **2** of 131,075 dump
lines with the flag (the `ROI_BEGIN` and `ROI_END` payloads) and in **131,074**
without it.

Traces use `log/track_less_trace_sim/traces/` by default. Set `TLT_ROOT` to an absolute directory on a drive with enough free space. The original pilot traces are external.

Files, by role:

| File | Role |
|---|---|
| `trace/tlt_format.{h,c}` | the `tlt` v1 record and header encoding, the instruction classifier, the cache-line splitter, FNV-1a, and the small hash map the stats pass and the plugin share |
| `trace/tlt_io.{h,c}` | zstd streaming writer and reader; the only code that touches the container |
| `trace/tlt_memtrace.c` | the QEMU TCG plugin — the one writer of a trace |
| `trace/tlt_stats.{h,c}` | verify and stat: the gate checks and the exact LRU stack-distance pass |
| `trace/tlt_trace_tool.c` | `verify` / `stat` / `dump` |
| `trace/tlt_synth.c`, `trace/tlt_marker.h` | workloads whose access counts are computable by hand, and the ROI marker macros every traced workload uses |
| `trace/patches/` | the ROI markers inserted into STREAM and GAPBS, by source anchor |

## Handing a trace to the C model

The C model's loader (`tl_trace_open_file()`, its own execution sheet's Task 16)
reads a trace directory without looking at the plugin's source. This table is
the contract; the frozen definitions are the trace sheet's §0.2 and §0.4.

| the loader needs | this half gives |
|---|---|
| container, version header, field encoding | §0.2. Read it with `tlt_reader_open` / `tlt_reader_next` (`trace/tlt_io.h`) -- do not write a second zstd reader |
| `instruction_seq` counted from 0 at the ROI | the file carries the process-absolute number; subtract the first `ROI_BEGIN`'s `addr`, which is where that absolute number is stored. That marker instruction is seq 0 and is not a memory access. `tlt_trace_tool dump --roi-relative` does the same subtraction |
| `access_seq` over successful accesses only | the ordinal of `MEM` records inside the ROI. `FENCE`, `SYSCALL`, inner `ROI_*` and `ESCAPE` do not consume one |
| cache-line splitting | do it in the loader; `tlt_split()` is the reference, and its test vectors are `(0x103c, 8) -> 2 sub-accesses` and `(0x2020, 128) -> 3` |
| `address_kind` | always `guest_va`. The simulated-PA mapping is the model's job (design spec §3.2), never the trace's |
| special ops, and "this ROI is unsupported" | anything whose `kind` is not `MEM` is not an access: skip it and count it. Refuse to open a trace whose `trace_manifest.json` has `roi.supported == false` |
| manifest fields | `trace_manifest.json`, §0.4. Copy `hashes.trace_sha256`, `roi.*`, `records.*`, `census.*` and `isa` / `abi` / `address_kind` into the run's own `raw/` |
| `thread_id` / `address_space_id` | 0 / 0, in both the header and the manifest |
| `n_instructions` | while reading, `seq_abs(i) - first + 1` is a lower bound; at close it is `roi.last_instruction_seq - roi.first_instruction_seq + 1` |
| a fixture to develop against | [`tests/unit/data/tlt_sample/`](../../../tests/unit/data/tlt_sample/README.md) -- a whole 34-record capture, hand-checkable, no QEMU needed |

Two things the loader must **not** assume. Both were measured on the pilot
captures, not reasoned about:

- **`trace_sha256` is not a content identity.** Two captures of one workload can
  differ in it while every recorded access is identical, because the ROI's
  absolute instruction position moves and the two marker records carry it. In
  the three pilot pairs that differ, that is the *only* record-level difference:
  a field-by-field comparison of the decompressed streams finds no `addr`,
  `insn_delta` or `meta` differing outside the two markers. `pc_id` is assigned
  in translation order and *can* move a record's `meta` too; it did not here
  only because every extra translation landed above the ROI's id range.
  Compare `stats.json`'s `content_fnv1a64` instead.
- **`pc_id` is a per-capture label, not a stable name for an instruction, and
  the PC *table* is not stable either.** Ids are handed out in translation
  order, so a path difference before the ROI renumbers all of them. The table
  can also change length: the two `gapbs_pr_g16` captures hold **25,211** and
  **25,227** rows in `pcs.csv`, 16 PCs appearing only in the second. Those 16
  are carried by no record in either trace — every access record still matches —
  they were merely translated on the second run. Resolve `pc_id` through the
  capture's own `pcs.csv` before comparing anything across traces, and never
  assume the two tables have the same number of rows.

## Known blind spots

These are properties of the trace itself. They bound every conclusion the C
model can draw from one, so they are repeated in that half's blind spots too.

1. **User mode only, one thread.** Kernel-side accesses are not recorded, and a
   second vCPU invalidates the trace rather than being merged into it. Anything
   whose coherence behaviour lives in the kernel or between threads is invisible.
2. **Guest virtual addresses, not physical.** Nothing here knows about page
   colouring, huge pages, NUMA placement, or the address hash that picks a CHA.
   The C model invents a mapping; the trace cannot validate it.
3. **No instruction fetches.** Only data accesses are recorded, so any coherence
   traffic an instruction stream would generate is absent by construction.
4. **`-cpu Nehalem` and `-march=x86-64-v2` are a choice, not a neutral setting.**
   They keep the widest guest-visible access at 16 B, so one plugin callback is
   one architectural access. Real Sapphire Rapids code uses AVX-512 and `rep
   movsb`, and its access *sizes* and per-instruction access *counts* differ.
5. **Atomics are invisible in the access stream.** TCG reports a locked
   read-modify-write as a single store. The only witness that an access was
   atomic is the instruction's class in `pcs.csv`, which is why a trace whose ROI
   contains any `lock` is marked unsupported instead of being replayed.
6. **Fences have no modelled semantics in V1.** They are recorded and counted,
   and their presence marks the ROI unsupported; they are not ordering
   constraints the model honours.
7. **The ROI is where the markers are.** A marker pair inserted at a different
   place is a different experiment, not a longer one, and the two are not
   comparable. The two whitelisted timing syscalls write up to 16 bytes onto a
   stack line that the model then never sees written.
8. **A trace is one execution.** It fixes the interleaving, the allocation
   addresses and the data-dependent control flow. Determinism is a feature here —
   but it means the trace cannot show variance, and any policy that would have
   changed the program's own behaviour is outside what a replay can say.

---

# The C model half (`tl_*`, `bin/tl_sim`)

Execution sheet:
[Trace model inputs](../../../doc/trace_model.md).
Design spec (methodology authority):
`../../../doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md`.

**Status (2026-09-08 evening): built, gated, reads the captured traces, and
NOT yet run as the main matrix.** The execution sheet's Tasks 1–16 are
implemented and `make check` covers all of them, including the `tlt` v1 reader
(`tl_trace_tlt.c`) on the hand-checkable sample directory. The flow table is at
rev 2 (three changes sourced by the event-fingerprint smoke; see the results
doc §6). The anchor calibration is at
`log/track_less_trace_sim/anchor_20260908_0700_flows_rev2/` (3 of 30 outside
tolerance), the smoke re-compares at `smoke_20260908_0831` / `smokeB_20260908_0731_flows_rev2`,
and `run_matrix.py` has run its 48-cell pilot (`matrix_pilot_20260908`). The
results document holds no main-matrix number.

## What question does this answer

At the same workload and the same logical issue rate, how much host resource
does a device's caching policy demand? One run is one cell: one `policy`
(`nc`, `c`, `mix`), one `device_cache_bytes`, one `device_issue_rate`, one
`home` (`LS` or `RS`). It reports SF lookups / inserts / updates / removes and
SF residency, directory lookups and updates, iMC reads and writes, TOR
occupancy and residency per socket, CHA and class, and the device's mean access
latency — absolute and per million ROI accesses.

The model is event-driven, not cycle-driven. Its shape:

| piece | what it is |
|---|---|
| `tl_tick` | integer time. 1 tick = 1/1024 uncore cycle, uncore fixed at 2.4 GHz |
| `tl_heap` | one deterministic event queue, keyed `(tick, priority, sequence)` |
| `tl_fifo` | ds §3.7's unbounded FIFO in closed form: one enqueue and one dequeue per cycle, service pipelined |
| `tl_trace` | the line-access record, the cache-line splitter, and a text DSL that makes a hand-computable trace |
| `tl_trace_tlt` | the `tlt` v1 directory reader: gate 1 (`tl_trace_verify_dir`) then a streaming producer over `tlt_reader_*` |
| `tl_addr` | logical address → simulated PA → CHA / SF set / iMC |
| `tl_predictor` | ds §3.4's `hash_counter`, with lazy epochs |
| `tl_dcache` | the device cache in two layers: a finite logical tag array over unbounded transaction generations |
| `tl_profile` | `modules.csv` + `host_profile.kv` → ticks, with every parameter's evidence level kept |
| `tl_host` | the finite SF with recall reservations, the metadata-only LLC, the directory, the TOR ledger, one FIFO per queue group |
| `tl_flows` | 32 flows as a static C table: which module a transaction visits, in what order, what forks, what joins, and where its counters fire |
| `tl_policy` | ds §3.3 as one decision table |
| `tl_engine` | the loop: issue on the fixed schedule, walk the flow, drain |
| `tl_stats` | every ds §5.1 metric, two windows, the long-form `result.csv` and `gates.json` |

## How to run it

Needs no root, no FPGA, no PMON. `make check` runs a dry run and a three-access
replay on every build.

```bash
make tl_sim

# what the run would consume: profile, flow table, manifest -- nothing simulated
./bin/tl_sim --dry-run --profile src/experiments/track_less_trace_sim/profiles/v1_ideal \
    --trace-synth 'R 0x1000 8' --policy c --home LS --cache-bytes 65536 \
    --rate 400000000 --out-dir /tmp/tl_dry

# one cell on a hand-written trace (the DSL: `R addr size`, `W addr size`,
# `I n` non-memory instructions, `X count R|W addr stride size`)
./bin/tl_sim --profile src/experiments/track_less_trace_sim/profiles/v1_ideal \
    --trace-synth 'X 64 R 0x0 0x40 8\nX 64 W 0x1000 0x40 64' \
    --policy mix --home RS --cache-bytes 1048576 --rate 400000000 \
    --out-dir log/track_less_trace_sim/<run_id>

# one cell on a captured trace: gate 1 (record counts + payload FNV against
# plugin_counts.kv, the s0.4 unsupported formula, roi_complete, one vCPU) runs
# first and refuses with exit 2 and the reason in raw/gates.json; the
# producer's trace_manifest.json is copied into raw/ byte for byte, and
# raw/trace_loader.kv records what the loader saw.
./bin/tl_sim --profile src/experiments/track_less_trace_sim/profiles/v1_ideal \
    --trace log/track_less_trace_sim/traces/stream_copy_small__20260908 \
    --policy c --home RS --cache-bytes 1048576 --rate 400000000 \
    --out-dir log/track_less_trace_sim/<run_id>

# the matrix (ds s4.1): every eligible trace x nc/c/mix x LS/RS x 5 cache
# sizes x 8 rates, cells in parallel, each in its own ds s7.1 directory.
python3 python/experiments/track_less_trace_sim/run_matrix.py --dry-run     # the grid + every command
python3 python/experiments/track_less_trace_sim/run_matrix.py --pilot --workers 8   # 48 cells, two small traces, ~15 s
python3 python/experiments/track_less_trace_sim/run_matrix.py \
    --traces stream_copy_small__20260908 gapbs_pr_g16__20260908 --workers 32 --run-id matrix_<stamp>
python3 python/experiments/track_less_trace_sim/run_matrix.py --resume log/track_less_trace_sim/matrix_<stamp>
# -> matrix.csv (every result.csv, long form, trace_id first), summary.csv (one
#    headline row per cell), cells.csv (rc / seconds / peak RSS), gates.csv,
#    manifest.json.  Exit status = cells that did not complete cleanly.

# gate 9: the model against the ten measured single-operation device corners.
# It exits with the NUMBER of comparisons outside the pre-registered tolerance
# (three, on flow table rev 2 -- see the results doc s6); the optional directory also gets
# an anchor.json a run's gates.json can be checked against.
mkdir -p log/track_less_trace_sim/anchor_$(date +%Y%m%d_%H%M)
make tl_anchor_test && ./bin/tl_anchor_test log/track_less_trace_sim/anchor_<stamp>

# gate 9's OTHER half: the event fingerprint. Reads a breakdown_tor_residency
# run already on disk, replays the twelve block-A device cells, and compares
# module by module. No rig, no root. Exit status = the number of `pmon_hard`
# rows outside tolerance (eight on flow table rev 2 -- results doc s6.1).
python3 python/experiments/track_less_trace_sim/smoke/run_phase_a.py
python3 python/experiments/track_less_trace_sim/smoke/run_phase_a.py \
    --measured-run log/breakdown_tor_residency/<other run> --run-id smoke_<stamp>
```

`smoke/` holds the pieces separately when only one is wanted:
`reduce_measured.py` (a run's `result.rpt` files -> `fingerprint_measured.csv`),
`run_model.py` (twelve `tl_sim` runs -> `fingerprint_model.csv`), `compare.py`
(-> `compare.csv` / `arm_diff.csv` / `verdict.json` / `report.txt`), with
`cells.py` and the frozen `mapping.csv` as their shared tables. Phase B's rig
driver is `run_smoke.py` (block C ran 2026-09-08; the `evict` arm, `--bucket-fresh`
and the iMC paired difference are still open -- `doc/specs/2026-09-08-tl-smoke-plan.zh.md`).

### On another machine

The model, the traces and the runner need nothing from the rig. To run the
matrix elsewhere:

1. **Packages**: `gcc`, `make`, `python3` (3.8+, stdlib only), `libzstd-dev`
   (the reader), `libnuma-dev` (the platform bundle `tl_sim` links). No root.
2. **The tree**: this repo at the same commit, plus the trace directories.
   Copy the traces to
   `log/track_less_trace_sim/traces/<trace_id>/` (each directory is
   self-contained: `trace.tlt.zst`, `plugin_counts.kv`, `pcs.csv`,
   `trace_manifest.json`, `stats.json`, `capture.log`; the ten of the results
   doc §8 total ~1.3 GB). `run_matrix.py --traces-root <dir>` points elsewhere.
3. **Build and check**: `make tl_sim tl_anchor_test`, then the experiment's own
   gates — `for t in tl_tick_test tl_heap_test tl_fifo_test tl_trace_test tl_addr_test tl_predictor_test tl_dcache_test tl_profile_test tl_flows_test tl_host_test tl_engine_test tlt_format_test tlt_io_test; do make $t && ./bin/$t; done`
   and `PYTHONPATH=python python3 -m pytest tests/unit -q -k "tl_ or tlt"`.
   (The full `make check` on a fresh clone stops at two steps that are not
   this experiment's: a doc link into the untracked `.claude/` tree and a
   `dram_rw_bwlat` dry run that reads a `log/` run directory.) Then
   `python3 python/experiments/track_less_trace_sim/run_matrix.py --pilot --workers 8`
   must report `48/48 cells complete`.
4. **Run**: `run_matrix.py --workers <cores/2>` with the traces wanted;
   `--resume` after any interruption. Budget from this box: ~160–330 k
   accesses/s per cell and ~82 MB RSS per `c` cell regardless of trace length,
   so `gapbs_pr_g20` (228 M accesses) is ~15–25 min per cell and 240 cells
   per big trace — spread them over workers; the small traces are seconds.
5. **Bring back** the whole run directory (`matrix.csv` is the long-form
   result, `summary.csv` the first look, `manifest.json` the provenance: git
   sha, profile / flow-table / trace shas, per-cell rc / seconds / RSS).

Two profiles are checked in, and they differ in exactly two rows:

| profile | `dev_lookup` | `dev_install` | used for |
|---|---|---|---|
| `v1_ideal` | 0 ns | 0 ns | the main matrix (ds §3.5's ideal device) |
| `v1_dcoh` | 200 ns | 125 ns | `tests/calibration/tl_anchor_test` only |

Exit status: `0` complete · `1` error (including a synthetic trace that fails
to parse — only a `--trace` DIRECTORY that cannot be opened or fails gate 1
gives `2`) · `2` the trace directory could not be read · `3` an operation cap
fired and the run is **incomplete**.

## Where to change what

| you want to change | edit | and re-check with |
|---|---|---|
| a service latency, a port interval, a queue group | `python/experiments/track_less_trace_sim/build_profile.py`, then rebuild the profiles | `tests/unit/test_tl_profile.py`, then `./bin/tl_anchor_test` |
| which modules a transaction visits, in what order, what forks and joins | `tl_flows.c` (a static C table, D2 — `raw/flows.json` is that table written out, never read in) | `tl_flows_test`, then `tl_anchor_test`, then the smoke re-compares (`smoke/run_phase_a.py`) |
| the matrix grid, the parallelism, what a complete cell is | `python/experiments/track_less_trace_sim/run_matrix.py` | `tests/unit/test_tl_run_matrix.py` |
| what the device does with one access | `tl_policy.c` — one decision table, no state, no clock | `tl_engine_test` cases (a)–(e) |
| the SF, the LLC, the directory, the TOR ledger | `tl_host.c` | `tl_host_test`, then `tl_engine_test`'s fuzz |
| when things happen: issue, parking, waking, draining | `tl_engine.c` | `tl_engine_test` (all 20 cases) |
| which metrics come out and in what shape | `tl_stats.c` | `tests/unit/test_tl_result_schema.py` |
| which model metric a PMON figure witnesses, and how hard that witness is | `python/experiments/track_less_trace_sim/smoke/mapping.csv` (frozen) | `tests/unit/test_tl_smoke_compare.py` |
| which corners the fingerprint smoke covers | `smoke/cells.py` | `tests/unit/test_tl_smoke_cells.py` |
| the host geometry (CHA count, SF/LLC size, page map) | `host_profile.kv` via the builder | `test_tl_profile.py` compares it byte for byte |

The call direction is strictly downward, and nothing below `tl_engine` knows
about time:

```text
tl_sim → tl_engine → { tl_policy, tl_flows, tl_host, tl_dcache, tl_predictor, tl_stats }
                   → { tl_profile, tl_addr, tl_trace }
all of the above    → { tl_fifo, tl_heap, tl_tick, tl_types }
```

## Six rules that are easy to get wrong

Each of these was a real deadlock or a real accounting leak before it was a
rule. They are in the code next to the words *circular wait*, and they are the
first thing to re-read before changing `tl_engine.c` or `tl_host.c`.

1. **Wake a parked SF allocation whenever its set can make progress at all** —
   a free unreserved way *or* a way that is still a legal recall victim — and
   drain the whole pending queue. Waking only on an unreserved free wedges
   every full set, because a way handed straight to its reserver frees nothing
   for anyone else.
2. **A transaction that already holds an evicting reservation must WAIT for
   it**, never take another way. Taking a second way orphans the first
   reservation, and a set whose every way is orphaned can never be allocated
   from again.
3. **Never install a second SF entry for a line whose way is being recalled.**
   `tl_sf_remove` matches on the line alone, so the recall's ack could free the
   *new* entry, return `reserved_for = 0`, and strand the reserver forever.
4. **Host recalls and LLC writebacks bypass the per-line serialisation.** ds
   §3.5's same-address rule orders the *device's* conflicting requests; a
   host-initiated recall queued behind one can end up waiting on the very SF
   way it exists to free.
5. **A recall may not wait for a fill that is itself parked _or still queued_.**
   Both orders are covered: the check runs at `A_DEV_INVALIDATE`, and again the
   moment a fill parks. The recall's wait list is per generation, not one slot —
   two recalls can legitimately park on one generation.
6. **A superseded generation may neither establish nor release tracking.**
   `tl_dcache_peek` (a lookup that does not touch LRU) guards the SF insert and
   a device eviction's SF remove, and a transaction that will never allocate
   gives its reservation back. Without this a fill whose tag was replaced left a
   permanent SF entry for a line the device did not hold.

## What the tests actually pin

`make check` runs all of it and needs no root, no FPGA and no PMON.

| test | what it would catch |
|---|---|
| `tl_tick_test` … `tl_dcache_test` | each leaf module against its own contract: tick arithmetic, event order, the ds §3.7 FIFO in closed form, line splitting, the address maps, the predictor, the two-layer device cache |
| `tl_profile_test` | the frozen 15-column schema and five refusals that would otherwise produce a run that parses and is quietly wrong |
| `tl_flows_test` | the 32-flow table: every branch terminates, every JOIN has two arrivals, every TOR class is paired, and the per-flow counts D8 / D9 / D10 imply |
| `tl_host_test` | the finite SF: recall instead of drop, a locked way never victimised twice, the freed way going to its reserver and nobody else |
| `tl_engine_test` (a)–(r) | eighteen hand-computed latencies and counts against a round-cycle profile — a near NC read is 484 cycles, an LLC hit 373, a far read books 412/232-cycle trackers, a full SF set costs the third access 293 |
| `tl_engine_test` `matrix_fuzz` + `single_cha_conflict` | **the two that find real bugs.** 216 swept cells and three regression traces on a one-CHA host. Every high-severity defect the 2026-09-08 review found was invisible to the eighteen hand cases and visible to these |
| `test_tl_profile.py` | that no number reaches the profile without the source it names, and that the checked-in profile rebuilds byte for byte |
| `test_tl_result_schema.py` | the frozen 21-column `result.csv`, the unit vocabulary, and "an empty value always carries a gate" |
| `test_tl_smoke_cells.py` | that every fingerprint-smoke corner parses in L2's own `corner` vocabulary (scraped from `src/coherence/corner.c`, not copied), that the device hint stays OUT of the corner string, and that every cell's flow name and its trace→opcode mapping match `tl_flows_test --dump` |
| `test_tl_smoke_compare.py` | the comparator's verdict rules: a `none` row is never a pass, a `recorded` row never reaches a verdict, a zero-expectation row is judged against the ambient floor, a broken probe gate makes the whole cell `invalid`, the exit status equals the hard-fail count, and every `model_metric` in the frozen `mapping.csv` is a name `tl_sim` actually emits |
| `tl_trace_test` (Task 16 half) | the two splitters agree on the shared vectors; the sample directory verifies and streams 32 accesses with the right seqs; a kv whose FNV disagrees is `EPROTO`, a missing kv `ENOENT` |
| `test_tl_run_matrix.py` | the ds §4.1 grid, unique cell names, the cell-complete rule (self-check + no false gate), trace eligibility (G-T1/2/5/6), one real cell on the sample trace and a `--resume` that skips it |
| `tests/calibration/tl_anchor_test` | gate 9's TIME half, by hand: the model against the ten measured device corners. **Not** in `make check` — it is a calibration whose answer is recorded, not re-run |
| `smoke/run_phase_a.py` | gate 9's EVENT half, by hand: the same twelve flows' module-visit counts against CHA PMON. Also not in `make check`, and for the same reason |

## Known blind spots

The design spec's §10 list applies in full. On top of it, these are properties
of *this implementation* that a reader of a `result.csv` has to know:

1. **Every latency is the author's 2026-09-04 hypothesis, not a per-segment
   measurement.** `hypothesis_segments.csv` says so itself, and its `status`
   string is copied into `parameter_sources.json`.
2. **`dir_service` costs 0 ns (D6).** A directory access is booked as a CHA
   pipe stage plus an `imc_read`/`imc_write`, so the DRAM time is consumed at
   the iMC instance rather than at the CHA. That is a bookkeeping split, not a
   measurement.
3. **A far home's ingress TOR visit runs in parallel with its directory read
   (D7).** It is what makes `R_home` 97 ns rather than 119; the drawn `hidden`
   branch of the breakdown figure is the only evidence for it.
4. **A device fill writes the home's in-memory directory only at a FAR home
   and only when it takes ownership (D8 as revised 2026-09-08 by tl_smoke
   block C).** `dir_update_on_device_fill = 2` in both profiles. A far
   `shared` fill is undecided on the rig (a read probe cannot tell; a write
   probe is the Phase B item) and is left unwritten; a near fill never writes
   it. The write is booked as one `dir_update` and one iMC write of cause
   `metadata` — an iMC-internal read-modify-write no CHA counter sees.
5. **The four lookups cost 22 ns each and run beside the TOR pipe (D9).** The
   author's number. `path13`'s `rdir` strip is 38 ns; v1 does not use it.
6. **`hitme_service` is in the profile and in no flow.** V1 does not model a
   HitMe hit on a device request.
7. **The RSF is counted, never sized.** `rsf_lookup` / `rsf_insert` /
   `rsf_remove` are reported for a far home; there is no RSF capacity, so the
   model cannot produce an RSF-pressure knee.
8. **Eviction, recall and LLC writeback have no measured chain (D11).** They
   are built out of segments measured elsewhere, and every node of those five
   flows is marked `assumed` in `raw/flows.json`.
9. **A far dirty eviction is modelled as ONE iMC write.**
   `device_evict_destination.md` §5 measured 1.96 CAS writes and 0.98 CAS reads
   per far dirty eviction, so this under-counts that path's memory traffic.
10. **The flows are a C table, not data.** Changing one is a code change and a
    rebuild; `raw/flows.json` is the table written out, not read in.
11. **A far dirty eviction, the WritePull and the far no-data grant are the
    three chains that moved after the first anchor run.** The WritePull's
    `dev_push` runs BESIDE its return link (a `beside_hidden` leg), the far NC
    write forks it from the requester's own TOR visit, and the far no-data
    ownership grant walks a serial home visit rather than the D7 data fork.
    Each is what the figure and `hypothesis_provenance.json` say; each moved an
    anchor residual, and none was chosen by looking at one.
12. **Host recalls and LLC writebacks bypass the per-line serialisation.** The
    ds's same-address rule orders the *device's* conflicting requests; putting
    a host-initiated recall behind one is a circular wait, because the device
    request it would queue behind may itself be parked on the very SF way the
    recall is meant to free.
13. **A recall does not wait for a fill that is itself parked or still queued.** Same reason.
    The tag is dropped immediately and the late fill finds nothing to revive —
    which is the ds §3.5 rule about generations, applied earlier than usual.
14. **Peak occupancy is per instance only.** A socket-wide or all-socket
    `.peak` is emitted blank with `gate_flags=peak_not_synchronous`: summing
    per-instance peaks would invent a simultaneity the model never recorded.
15. **The `CLEANUP` window of ds §4.2 is not implemented.** `window` only ever
    takes `issue` and `issue_drain`. At the end of a `c` or `mix` run the device
    still holds lines and the host still holds their SF entries; the cost of
    tearing that down is counted nowhere, and only `sf_live.end` records the
    residue. Comparing an `nc` total (nothing resident) against a `c` total is
    therefore comparing a complete cost against an incomplete one.
16. **No per-set SF occupancy distribution.** ds §5.1 asks for one;
    `result.csv` carries only per-CHA `sf_live.{mean,peak,end,area}`. A CHA-wide
    mean hides a single fully-thrashing set, which is exactly the difference
    between a capacity limit and a conflict limit.
17. **TOR metrics are not split by opcode.** `txn_class` carries only the
    class (`PRQ`/`RRQ`/`IPQ`), so `tor_residency.mean` cannot be read as "a
    RdShared holds an entry X ns, a WOWrInvF Y ns".
18. **The `CleanEvict` (E victim) flows are unreachable.** A device line is only
    ever S (a read fill) or M (a store), never E, so `clean_evict` always means
    an S victim with no data. Half of D11 and `evict_dst_clean_far` are
    therefore untested.
19. **`itomwr_far` carries no RSF strip.** Every other far flow does. The
    `--nc-push --home RS` arm reports `rsf_lookup = rsf_insert = 0` while all of
    its lines land in the LS LLC.
20. **`llc_wb_far` books a home TOR entry; D11 says an LLC writeback books
    none.** Latent — the modelled LLC is ~60 MiB, so no synthetic trace has
    reached it — but it will fire on a real trace.
21. **`sf_way_wait.count` counts park EVENTS, not transactions that waited.**
    A woken allocation that still cannot proceed re-parks and is counted again,
    and it also re-enters that CHA's `sf` FIFO.
22. **The SF and LLC lookup strips join AFTER the memory read, not before it.**
    D9 says "join before dir/imc". At v1 latencies nothing moves (44 ns of strip
    against 89 ns of chain), but under SF-FIFO contention the DRAM read hides
    the SF queue wait instead of preceding it.
23. **`host_profile.kv`'s VALUES are not gated.** `make check` rebuilds and
    compares `modules.csv` byte for byte, but only a handful of kv values are
    asserted, so an edit to `n_cha_*`, `llc_ways`, `pa_bits` or
    `imc_interleave_bytes` changes every per-CHA and per-iMC row with the tests
    still green.
25. **Two deliberate deviations from the execution sheet's letter, both
    recorded here so they can be reverted.** (a) `tor_residency`'s histogram
    uses D12's 2^(1/8) bins, not the `res_hist[64]` log2 bins the sheet's Task
    10 header prescribes: a log2 bin puts p95 on the next power of two, which
    over-reported it by up to 2x (213 ns against a true 120 ns on a
    single-sample run). (b) The five `evict_dst_*` keys are provenance records
    the flow table bakes in, so `tl_sim` now REFUSES a profile whose value
    disagrees with what the table implements rather than accepting it and
    producing the unchanged main-line numbers.
26. **Every near request now books an OSB snoop entry at the other socket
    (flow table rev 2), on a branch that dangles.** The IPQ entry and its
    residency are counted; the request's own latency is NOT lengthened by the
    snoop response, because the drawn path-2 chain reproduces the measured
    540 ns without it. Whether the snoop response ever sits on the critical
    path is a question the breakdown cannot answer; the matrix's TOR demand
    is right either way, its latency only if the fitted chain is.
27. **The far home's partial OSB (0.1–0.6 per op, opportunistic) is not in the
    table.** A deterministic flow either snoops or does not; rev 2 leaves the
    far flows without the node, so the far socket's IPQ demand from far-home
    device traffic is under-counted by that fraction.
28. **The reader trusts the trace's own accounting and one whitelist.**
    `tl_trace_verify_dir` compares the record stream with `plugin_counts.kv`
    (counts and FNV) and applies the trace plan's s0.4 formula, in which the
    timing syscalls (`gettimeofday`, `clock_gettime`) are allowed: each may
    write up to 16 B onto a stack line the trace never records. `instruction_seq`
    counts REP iterations as instructions, so `--issue-clock instruction`
    paces by the trace's instruction stream, not the ISA's.
29. **`run_matrix.py` runs cells, it does not reduce them.** `summary.csv` is a
    per-cell headline pull from `result.csv` (socket `all` / `na`, window
    `issue_drain`); the ds §5.1 tables and figures are still to be written
    from `matrix.csv`.
