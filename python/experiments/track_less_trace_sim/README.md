# `track_less_trace_sim` — the Python half

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Two execution sheets share this directory, and each owns its own files.

| half | files | execution sheet |
|---|---|---|
| **trace** | `tlt_*.py` | `2026-09-08-track-less-trace-plan.zh.md` |
| **C model** | `build_profile.py` | [Trace model inputs](../../../doc/trace_model.md) |

Both refine one design spec (the methodology authority):
`2026-09-08-track-less-trace-sim-ds.zh.md`.

No root, no FPGA, no PMON. Python 3.12 standard library only — no `pandas`, no
`yaml`, and deliberately no plotting stack.

## What question does this answer

### Trace half — *is this trace reproducible, and may the model replay it?*

A trace is only useful if a second capture produces the same bytes, and if
everything that could make it different is written down. So `tlt_*` does three
things: freeze the capture environment (compiler flags, `-cpu` model,
environment variables, working directory) and record it; pre-register what each
workload is expected to produce **before** it is captured; and run six gates
over the result — integrity, supportedness, determinism, coverage, access size,
and ROI closure.

The gates answer "may the model use this", not "what did we learn". Nothing in
the trace half measures the machine.

### C model half — nothing on its own

`build_profile.py` freezes the **inputs** of the C model (`bin/tl_sim`): the
per-module service latencies, port intervals and queue groups (`modules.csv`),
and the host geometry (`host_profile.kv`). The model then answers the
experiment's question — at one `(policy, device_cache_bytes,
device_issue_rate, home)` cell, how much host SF / directory / iMC / TOR
resource does the workload demand, and what is the device's mean access
latency.

Two profiles come out of one build:

| profile | `dev_lookup` | `dev_install` | used by |
|---|---|---|---|
| `v1_ideal` | 0 ns | 0 ns | the main matrix — ds §3.5's ideal device |
| `v1_dcoh` | 200 ns (`hmc_rd` 120 + `hmc_miss` 80) | 125 ns (`hmc_fill`) | `tests/calibration/tl_anchor_test` only |

Every other row is byte-identical between them, which is what makes the device
pipeline's cost separable from the host's.

## How to run it

### Trace half

Step 0, once per box: **QEMU must be built from source.** Ubuntu's `qemu-user`
package is compiled without TCG plugin support — it rejects `-plugin` outright —
so the pinned 8.2.2 tarball in `$TLT_ROOT/toolchain/` is configured with
`--target-list=x86_64-linux-user --enable-plugins --disable-system` and
installed into `$TLT_ROOT/toolchain/qemu-8.2.2-install/`. No root is needed: the
one missing dependency is glib, and it is staged into
`$TLT_ROOT/toolchain/sysroot` with `apt-get download` + `dpkg-deb -x`. The exact
steps, including the `.pc` prefix rewriting that `PKG_CONFIG_SYSROOT_DIR` must
**not** be used for, are in the execution sheet's section 11.15.

```bash
# record the toolchain.  Defaults to the SOURCE BUILD under $TLT_ROOT/toolchain,
# not the qemu-x86_64 on PATH, and refuses to overwrite a good toolchain.json
# with a binary that fails its plugin probe.  --qemu <path> overrides the search.
python3 python/experiments/track_less_trace_sim/tlt_toolchain.py [--qemu PATH]

# fetch STREAM + GAPBS, insert the ROI markers, build with the frozen flags,
# generate the GAPBS graphs natively.  Idempotent.
python3 python/experiments/track_less_trace_sim/tlt_fetch_build.py [--only stream|gapbs]

# capture.  --twice adds the determinism check (gate G-T3).
python3 python/experiments/track_less_trace_sim/tlt_capture.py --list
python3 python/experiments/track_less_trace_sim/tlt_capture.py --workload stream_copy_small --twice
python3 python/experiments/track_less_trace_sim/tlt_capture.py --pilot
```

Exit codes from `tlt_capture.py`: `0` every hard gate passed (G-T4 is
informational and may be false), `1` a hard gate failed — the trace directory is
kept so the failure can be read, `2` the capture itself failed.

| Module | Role |
|---|---|
| `tlt_workloads.py` | the pre-registered workload / ROI table and the frozen build + capture environment. The `expect` column is written before any capture and **never** edited afterwards |
| `tlt_toolchain.py` | records the QEMU binary, its version, the plugin header hash and the `-cpu` model into `toolchain.json` |
| `tlt_fetch_build.py` | fetch, mark, build, and hash every traced workload; writes one `build.json` per workload tree |
| `tlt_manifest.py` | reads the plugin's `plugin_counts.kv`, applies the six gates, and builds `trace_manifest.json` |
| `tlt_capture.py` | one deterministic capture: run QEMU under the frozen environment, verify, stat, write the manifest |
| `tlt_expect_check.py` | the strict pre-registration comparator: every `expect` cell against its manifest, one branch per key, an unknown key or value form is `UNHANDLED` and exit 2 — never a silent skip. Reports misses; never edits `expect` |

Traces use `log/track_less_trace_sim/traces/` by default. Set `TLT_ROOT` to an absolute directory on a drive with enough free space. The original pilot traces are external.

### C model half

```bash
# rebuild the two frozen profiles in place (then review the diff before keeping it)
python3 python/experiments/track_less_trace_sim/build_profile.py \
    --out src/experiments/track_less_trace_sim/profiles --n-cha 32 --n-imc 8

# the schema / provenance gate
PYTHONPATH=python python3 -m pytest tests/unit/test_tl_profile.py -q
```

`--n-cha` defaults to `len(glob /sys/devices/uncore_cha_*)` on the build host
and is an error when that is empty, so a laptop build must state it. `--n-imc`
defaults to 8.

The builder **checks** every `Seg(...)` / `P1(...)` value against the segment
CSV it claims and exits non-zero when the value moved. That is the point: the
checked-in profile is the simulator's frozen input, so upstream drift has to
fail at build time rather than inside a `result.csv` months later.

## Known blind spots

### Trace half

1. **`expect` is a prediction, not a check.** `gates()` never reads it. Comparing
   the pre-registered expectation with what was measured is a human step, and its
   outcome is written into the registry doc — not back into the table. The pilot
   found **four** cells that did not match, and all ten traces still passed every
   hard gate:

   | workload | cell | pre-registered | measured |
   |---|---|---|---|
   | `stream_iter_small` | `footprint_bytes` | 3,145,728 | 3,146,112 — +384 B, exactly 6 non-array cache lines: five of timer glue around the six in-ROI `mysecond()` calls (three stack lines, the `gettimeofday` GOT slot, the `1e-6` constant) plus the `scalar = 3.0` vector constant Scale and Triad load |
   | `stream_iter_large` | `footprint_bytes` | 402,653,184 | 402,653,568 — the same +384 B, the same six lines, at a 128× larger array |
   | `gapbs_bfs_g20` | `unsupported` | `gt0`, G-T2 expected to FAIL | `0`, G-T2 passes — `SERIAL=1` compiles the non-atomic fallback |
   | `gapbs_pr_g16` | `syscalls_addr_space` | `ge1` — sheet §0.9 predicted at least one `mmap` and one `munmap` from the in-kernel `pvector` allocation | **no syscall of any kind in the ROI**: `census.syscalls_in_roi == {}` and `records.syscall == 0` |

   All four are errors in the prediction, not in the trace, so per the rule no
   `expect` value was edited. The last row's mechanism is *not* established: the
   ROI is the second trial (`roi = skip 1, count 1`), so the first trial's
   `pvector` allocations plausibly left a heap the second one reuses without
   calling the kernel. That is a hypothesis, not a measurement.

2. **Determinism is checked where it is cheap.** `--twice` doubles the capture
   cost, so it is run on the small variants and the synthetic workloads. A large
   trace inherits its confidence from its small twin; that is an argument, not a
   measurement of the large trace.
3. **Coverage (G-T4) never fails a trace.** A workload whose footprint is smaller
   than twice the modelled cache is a legitimate input — it is how the
   below-the-knee regime gets exercised. The gate records the fact and moves on.
4. **The gates cannot see a wrong ROI.** They check that the markers closed and
   that nothing unsupported ran between them. Markers placed around the wrong
   loop pass every gate and produce a clean trace of the wrong thing; only
   reading the patch and the disassembly catches that.
5. **The frozen environment is frozen by convention, not enforcement.** Nothing
   stops a capture run by hand with different flags. The manifest records what
   was used, which makes the mistake findable afterwards — not preventable.
6. **The two `build="repo"` workloads are not built with the frozen flags.**
   `synth_scan2_1k` and `synth_hotcold_4k` come from `bin/tlt_synth`, which the
   root `Makefile` builds with the repo's own `CFLAGS`, so their manifests carry
   no compiler provenance. They are calibration workloads whose expected counts
   are hand-derived and asserted in `tests/unit/test_tlt_e2e.py`; they are not
   evidence about a real workload's access pattern.
7. **The workload set is small and C-benchmark shaped.** STREAM is streaming with
   no reuse, GAPBS PageRank is irregular with real reuse, and the two synthetic
   patterns are hand-computable checks. Nothing here is a database, a JIT, or
   anything with a large instruction footprint.

### C model half

1. **Every `ns` here is the author's 2026-09-04 hypothesis, not a per-segment
   measurement.** `hypothesis_segments.csv` carries its own `status` field
   saying so, and it is copied verbatim into `parameter_sources.json`. The
   residual against the frozen measured column is the test, not the segment.
2. **No source at all for four service latencies.** LLC hit service, SF
   insert/update/remove, LLC deposit and the whole recall / eviction chain are
   `assumed` — mostly "= the lookup". They are marked `assumed` in every row and
   listed in the run manifest's `assumptions`.
3. **The four lookups at 22 ns are the author's number (D9), not a fit.** The
   path13 `rdir` strip is 38 ns; v1 does not use it.
4. **`dir_service` at 0 ns is a bookkeeping split (D6),** not a measurement: the
   67 ns directory read is booked on `imc_read` so the DRAM bandwidth is
   consumed at the iMC instance rather than at the CHA.
5. **The SF and LLC geometries are ds §3.2.1's simplification** (2048 × 24,
   2048 × 15), *not* a reverse-engineered SPR structure. `sources` in
   `host_profile.kv` says so.
6. **The anchor clock conflict is recorded, not resolved.** The TOR residency
   anchors were taken with `uncore_ghz: 2.3` in their provenance while the model
   runs at 2.4 GHz. The `ns` are imported as physical time and never rescaled;
   `parameter_sources.json` carries the conflict string.
