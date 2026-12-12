# `tlt_sample` — a whole trace directory, small enough to read by hand

Execution sheet: `2026-09-08-track-less-trace-plan.zh.md` Task 10.

A whole trace directory as plan section 0.1 defines one — the six files
`libtlt_memtrace.so` and the capture driver write, for one 34-record trace:

| file | written by | what it is |
|---|---|---|
| `trace.tlt.zst` | plugin | the record stream (§0.2), the only binary the simulator reads |
| `pcs.csv` | plugin | the static instruction table (§0.3) |
| `plugin_counts.kv` | plugin | the `key=value` counts written at `atexit` |
| `trace_manifest.json` | driver | the manifest of §0.4 — the authority over this directory |
| `stats.json` | driver | `tlt_trace_tool stat` output (§0.5) |
| `capture.log` | driver | the command, the environment, the guest's output, `verify` |

`trace_manifest.json`'s `files` block names all five of the others, so all five
have to be here: a loader written against the manifest opens what the manifest
promises. Only `determinism/` is absent, and correctly so — it appears only
under `--twice`.

It exists so the C model's loader
([Trace model inputs](../../../../doc/trace_model.md) Task 16)
can be written and tested against a real trace without QEMU, without the plugin,
and without a 640 MiB capture.

What it holds: `bin/tlt_synth --pattern hotcold --lines 16` — 16 iterations of
(8 B read of one hot line, 1 B store at offset 7 of a distinct cold line). So
34 records = `ROI_BEGIN` + 32 `MEM` + `ROI_END`, `op_r = op_w = 16`, and
17 unique 64 B lines. Every number is checkable by hand, which is the point.

`pcs.csv` is 481 KB and holds 12,890 rows. That is not padding: `pc_id` is
assigned in first-translation order over the *whole* process, so a dynamically
linked binary interns all of libc's startup before it reaches the ROI, and the
four instructions this trace references are ids 10634–10647. It is kept whole
rather than pruned, because a pruned table is no longer what the plugin writes
and `verify` cross-checks `pc_table_rows` against it.

Regenerated with (from the repo root, after `make tlt_plugin tlt_synth tlt_trace_tool`):

```bash
Q=$TLT_ROOT/toolchain/qemu-8.2.2-install/bin/qemu-x86_64
S=$(mktemp -d)
env -i PATH=/usr/bin:/bin HOME=/nonexistent LANG=C LC_ALL=C OMP_NUM_THREADS=1 \
  $Q -cpu Nehalem \
  -plugin "$PWD/bin/libtlt_memtrace.so,out=$S,zstd=3,roi=marker,roi_skip=0,roi_count=1" \
  "$PWD/bin/tlt_synth" --pattern hotcold --lines 16
./bin/tlt_trace_tool verify $S            # must print verify=pass and an empty failed_gate=
python3 -c 'import json,subprocess,sys; d=sys.argv[1]; json.dump(json.loads(
  subprocess.run(["./bin/tlt_trace_tool","stat",d],capture_output=True,text=True,
                 check=True).stdout), open(d+"/stats.json","w"), indent=2)' $S
```

`stats.json` goes through `json.dump(..., indent=2)` rather than straight from
the tool's stdout because that is what `tlt_capture.py` does for every real
capture; the numbers are the tool's, only the whitespace differs. `capture.log`
is the same file `tlt_capture.py` writes: the command, the environment block,
the cwd, the start time, the guest's own stdout, then the `verify` output.

The QEMU line must run under the source-built QEMU: Ubuntu's `qemu-user`
package is compiled without TCG plugin support and rejects `-plugin` outright
(plan section 11.15). `capture.log` in this directory is the log of one such
run, which reproduced all three plugin-written files byte for byte.

**The capture reproduces.** Neither the plugin's `out=` directory nor the
working directory reaches the guest for this workload, so re-running the line
above gives back the exact `trace_sha256` and `pcs_sha256` in the manifest.
Check that before replacing anything here; if the hashes move, the plugin or
`tlt_synth` changed and the manifest has to be rebuilt with it.

`synth_hotcold_16` is deliberately **not** in the pre-registered workload table:
it is a fixture, not an input to the study. Its `trace_manifest.json` therefore
carries nulls where a real capture records wall time and timestamps.
