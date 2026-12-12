# The host code, in four layers

This is the map of `src/`, `include/` and `tests/`. Read it before adding
code. For *running* things, read [`../doc/testing.md`](../doc/testing.md).
For what the platform *is*, read [`../doc/design_spec.md`](../doc/design_spec.md).

## The one rule

**A layer may only use layers below it.** No exceptions, no back-doors.

```
   L3   experiments/   one directory per investigation      <- the science
        tools/         operating and diagnostic entry points
   ------------------------------------------------------------------
   L2   coherence/     this project's experiment vocabulary
   ------------------------------------------------------------------
   L1   device/        the FPGA and the CXL link
   ------------------------------------------------------------------
   L0   platform/      the host machine
```

If you catch yourself wanting `platform/` to know what a "corner" is, or
`device/` to read a NUMA node, the code is in the wrong layer. The rule is
worth its inconvenience: it is what keeps a change to one experiment from
quietly changing another one's numbers.

Why it is a rule and not a preference: before this split, every probe carried
its own copy of the median, the CPU pin, the buffer allocation and the CHA
PMON block. Nine copies of the CHA block existed and **eight of them were
missing the 48-bit counter mask**. The bugs were not in the science — they
were in the copies.

---

## L0 — `platform/` : the host machine

Everything about this x86 box, carrying no experiment semantics. Header
comments here are long on purpose; several encode a fact that cost a day.

| module | what it owns | the constraint worth knowing |
|---|---|---|
| `plat_timer` | TSC calibration, `host_tsc_begin/end`, ticks to ns | must be calibrated before anything ramps a core |
| `plat_ops`   | the timed host cache primitives (load / store / clflush) | |
| `plat_stats` | `plat_dist_t` = min/p25/p50/p75/max/mean/n | nearest-rank percentiles, so `p50` reproduces the old `sorted[n/2]` exactly. Never modifies the caller's array |
| `plat_cpu`   | pin, frequency pin, **ramp**, prefetcher control, topology | `plat_cpu_pin_and_ramp()` is the entry point for any thread that is timed **or that holds a line** — an un-ramped holder answers snoops at DRAM class |
| `plat_mem`   | the only allocator: mmap, mbind, touch, mlock, node verify, PA | **`page` has no default.** A failed hugepage request is an error, never a silent 4 KiB fallback |
| `plat_msr`   | raw MSR access plus the PMON encodings | the encodings, not the manual's, are authoritative here |
| `plat_pmon_cha` | CHA uncore PMU, caller-bracketed **windows**: open, program, shutter, snap, delta, sum | `plat_cha_delta()` masks to 48 bits and clamps negatives. Do not mask again |
| `plat_pmon_sampler` | CHA uncore PMU, free-running **timeline**: a background thread that samples on its own clock and totals as it goes | use it when the region is not yours to bracket (a whole coh_matrix cell). One per machine |
| `plat_cli`   | the declarative option table | rejects an unknown option instead of ignoring it, and never uses `atoi` |
| `plat_report`| the run-artifact contract (see below) | `plat_report_say()` writes stdout **verbatim** |
| `plat_preflight` | root / MSR / BAR / PMON-freeze checks, recorded into the manifest | clears a leaked PMON freeze bit rather than failing the run |
| `plat_log`   | `DEBUG` / `DEBUGn` | stderr only — stdout is a machine-readable surface |

Two of these encode a mistake this project actually made:

- `plat_mem`'s mandatory `page` argument exists because sizing a working set
  by shrinking the allocation forces 4 KiB pages below 2 MiB, and that is how
  the DCOH host cache was measured as 128 KiB when it is 256 KiB.
- `plat_cpu`'s combined pin-and-ramp exists because pinning without ramping
  leaves a core near 800 MHz, where the ~89-cycle timing bracket reads 113 ns
  instead of 22 ns — and the number still looks plausible.

## L1 — `device/` : the FPGA and the CXL link

| module | what it owns |
|---|---|
| `avmm` | BAR mmap and config-space access. Also the `rd*`/`wr*` MMIO accessors, and the "**64-bit only** — a 32-bit access to a 4-byte offset is silently dropped" rule, stated where they are declared |
| `traffic_generator` | the device-side actor: single-beat 64 B reads/writes with a 4-bit coherence hint |
| `clst_mon`, `clst_monitor_host` | the device-side observer: per-channel ring buffers on a shared timestamp |
| `hdm_discover` | find the HDM NUMA node |
| `hdm_drain` | the two TIMESTAMPED device frames (HDM-AXI monitor + TGEN self-report), drained by one thread into a filterable capture. `clst_mon` is the right tool when the CLST channels are the point; this one is for a loaded cell, where the TGEN ring floods and only the HDM frame's hardware address filter can keep a victim's beats separable |
| `compliance_test_algo1a` | the vendor compliance sequence |
| `cafu_cfg.h`, `clst_trace.h`, `hdm_monitor.h` | register maps and trace formats |

`target_hdm` (`TGEN_CACHE_HINT[6]`) is mandatory for any PA inside the device
HDM range. Getting it wrong wedges the DCOH MSHR, and only a power cycle
recovers it — not even a CXL reset.

## L2 — `coherence/` : the experiment vocabulary

Built 2026-08-09, each module behind its own gate:

| module | what it owns | its gate |
|---|---|---|
| `corner` | the 5-axis corner name (`S0.S1_M.S0_R`): parse, format, and the machine (`s0`/`s1`) vs display (`RS`/`LS`) namespace split | `tests/unit/corner_test` — 486 round trips, format bit-identical to the historical `case_name()` (runs in `make check`) |
| `line_state` | THE start-state construction: seed I/E/M, the four host-S builds (`two_core` default / `evict` / `mature` / `device`), Sd | `tests/smoke/line_state_test` — state **discriminators**, not code trust: an S keeper-store must pay the upgrade (measured 159 ns vs 23 on E, ratio 6.9) |
| `cha_sieve` | the CHA hammer: read one line's home CHA out of `TOR_INSERTS.IA` (hammer K times, argmax, clarity gate), the PA[16:6] candidate list, and the oracle walk. It never derives or emits a PA→CHA / SF-set hash — the CHA comes from a counter, set membership only from the walk | `tests/unit/cha_sieve_test` — the pure half: 8191-line candidate list with X excluded, no silent truncation, the argmax gate incl. the `min_ratio = 0` escape, `gate_flags` / `k_spread` (runs in `make check`) |
| `instruments` | one WORK−IDLE window over the CHA PMU, with the 2026-06-15 IDLE definition in the header | `tests/smoke/inst_test` — a known-answer window: one line's forced DRAM reads must net ~2 TOR inserts/op on its home CHA (measured 2.02–2.06), a spin-vs-spin null must net ~0 |

**Run `line_state_test` after ANY edit to `line_state.c`.** A wrongly-built
state does not produce an obviously bad number — it produces a plausible
number for a different corner.

Two things the build taught, both now controlled by the gates and recorded in
[`../doc/testing.md`](../doc/testing.md):

- a SEQUENTIAL store sweep with the HW prefetchers on measures the
  prefetcher, not the coherence upgrade — the RFO prefetch runs ahead and the
  median collapses to E-class (23 ns) while the true cost is 174 ns;
- a holder core left idle a few ms sheds its clean lines (C6 flush), so
  discriminators must keep holder cores awake.

**A finding that corrected the plan**: the refactor plan assumed
`cacheline_latency` and `coh_matrix` carried two parallel construction
implementations that had to be merged. They never did — `coh_matrix` derives
its start states from op1-then-op2 ordering and owns no construction code.
`line_state` is the ONE implementation, extracted verbatim from
`cacheline_latency`'s `host_arm.c` (which now adapts onto it; verified
byte-identical dry-runs, hardware anchors, and the discriminator gate).

## L3 — `experiments/` : one directory per investigation

Each directory answers one question and owns its own `README.md` with exactly
four sections: **what question / which doc owns the results / how to run it /
known blind spots**. The blind-spots section is not optional — it is what
stops the next person over-reading a number.

| directory | question |
|---|---|
| `cacheline_latency/` | what does one coherence transition cost, for every corner? |
| `coh_matrix/` | which host/device operation pairs generate snoops? |
| `latency_breakdown/` | where does a latency number go — which leg is which? |
| `device_tracking/` | how does the host track a device-cached host line? |
| `host_line_state/` | what state is the host line *actually* in? |
| `host_directory/` | the host's in-memory directory and the HitMe cache |
| `hdm_coherence/` | coherence on device-attached memory, where the rules differ |
| `remote_sf/` | the ~18 MiB cap on remote-socket caching of device memory |
| `../bandwidth/` | sustained throughput (still at `src/bandwidth/` — see below) |

## `tools/`, `compat/`, `tests/`

- **`tools/`** — operational entry points. They produce no measurement data.
  See [`tools/README.md`](tools/README.md).
- **`compat/`** — one file left, `freqpin.c`, linked only by `src/bandwidth/`.
  It is not merely old, it is broken; see [`compat/README.md`](compat/README.md).
  Do not call anything from here.
- **`../tests/unit/`** — logic tests. No root, no MSR, no BAR. They must pass
  on a laptop with a fresh clone; that constraint is what makes `make check`
  a gate rather than a ritual.
- **`../tests/smoke/`** — hardware smokes. Each expresses its verdict in its
  **exit code**, not only in printed numbers.
- **`../tests/calibration/`** — "what does this instrument actually measure?"
  The answers are *recorded* in that directory's README, not re-measured.

## `src/bandwidth/` is not migrated

It still lives outside `experiments/` and still links the `compat/` modules.
A separate active workstream owns those files and has uncommitted work in
them; moving them would collide. Four shim headers at the old include paths
keep it building, each carrying its own deletion trigger.

---

## Adding a new experiment

Before any of the below: the **design doc**,
`doc/specs/<YYYY-MM-DD>-<name>-ds.zh.md`, written in Chinese and written
before the code. It fixes the question, the vocabulary, the matrix, the
counters, the frozen CSV schema and the blind spots while they are still
cheap to change. The convention is `../doc/specs/README.md`.

1. `src/experiments/<name>/` and `python/experiments/<name>/`, same name as
   the `doc/opened_issues/<name>/` that will hold the results.
2. Declare the program in that directory's `module.mk`:
   ```make
   PROG_<name>_SRCS := src/experiments/<name>/<name>.c $(PLAT_FULL_SRCS)
   PROG_<name>_LIBS := -lnuma
   $(eval $(call make_prog,<name>))
   TESTS += <name>
   ```
   Nothing in the root `Makefile` changes. The shared source bundles
   (`$(PLAT_*)`, `$(DEV_*)`, `$(COH_*)`) are in [`layers.mk`](layers.mk); the
   machinery is in [`../build.mk`](../build.mk). A `module.mk` holds
   declarations only — if you are writing a tab-indented recipe in one, it is
   in the wrong file.
3. Use `exp_init`/`exp_finish` ([`../include/exp.h`](../include/exp.h)). It is
   a library, not a framework: it parses, calibrates the TSC, opens the run
   directory, dumps every option's *resolved* value into the manifest, and
   preflights — then hands control back. Your experiment stays in your
   `main()`. `src/experiments/host_line_state/host_s_evict_probe.c` is the
   worked example.
4. Write the four-section `README.md`.
5. Output goes to `log/`, **never** `results/`. The user picks good runs by
   hand and promotes them.

### The run-artifact contract

With `--out-dir D`, an experiment writes:

| file | content |
|---|---|
| `D/manifest.json` | git sha, full argv, **every option's resolved value**, hostname, kernel, date, and the preflight findings (BAR COMMAND, PMON freeze on entry, root, MSR) |
| `D/result.csv` | one row per cell, header first |
| `D/raw/*` | traces and per-rep samples |
| `D/report.txt` | a verbatim mirror of stdout |

Without `--out-dir`, stdout only — interactive debugging keeps its feel.

The manifest matters more than it looks. This project keeps a list of claims
that had to be retracted, and several were retracted because a stale CSV could
not be audited months later: nobody could tell whether the core was pinned,
which page size the working set used, or which default was in force at the
time. The resolved option values are the part `argv` cannot give you — `argv`
records what was typed, the manifest records what actually took effect.

### Things not to hand-write again

`cmp_u64` · a median · `sched_setaffinity` · a cpufreq pin · `numa_alloc_onnode`
+ `madvise` + `mlock` · a CHA PMON program/snap/delta block · an argv `strcmp`
chain · `atoi`.

L0 has all of them. A tenth copy of the CHA block is not a style problem; it
is the next missing 48-bit mask.

### Naming

`s0` / `s1` are **machine-readable** and never change: CLI flags, CSV columns,
corner strings, C and Python identifiers, and anything printed to stdout.
`RS` / `LS` are **display only**: chart text and doc prose. RS is the remote
socket (socket 0); LS is the local socket (socket 1, the one the CXL device
attaches to). Renaming the machine namespace would break every committed CSV
in `results/` and every analysis script at once, for nothing.
