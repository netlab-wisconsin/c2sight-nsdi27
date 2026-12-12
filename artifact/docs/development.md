# Host development

[Manual](../../README.md) · [Experiment index](experiments/README.md) · [Trace model](../../doc/trace_model.md)

Use Linux x86-64, GCC with C11 support, GNU Make, development headers for NUMA and Zstandard, and the [Python environment](start.md). Install Poppler utilities for PDF page and font checks. On Debian-family systems the host packages include `build-essential libnuma-dev libzstd-dev poppler-utils`.

```sh
make -j4 all tests
make coh_runner
python3 scripts/check_doc_links.py
PYTHONPATH=python python3 -m pytest tests/unit -q
python3 -m pytest python -q
make check
```

The root makefile builds operational tools with `all` and experiments and tests with `tests`. It discovers declarations in `module.mk` files. Shared bundles are in `src/layers.mk`. Objects go in `build/` and executables in `bin/`. Use a separate checkout for simultaneous check runs because some dry runs use fixed temporary names.

- [C architecture](../../src/README.md) covers platform, device, coherence and experiment layers. [Bandwidth](../../src/bandwidth/README.md), [mapping probes](../../src/re/README.md) and [tools](../../src/tools/README.md) have separate guides.
- [Python](../../python/README.md) describes drivers and reducers. [Unit tests](../../tests/unit/README.md) and CLI dry runs are distinct from [device smokes](../../tests/smoke/README.md) and [calibration](../../tests/calibration/README.md).
- `make check` exercises the host project. Some dry runs inspect local topology and report missing MSR privileges. They can print preflight warnings. Run unprivileged and check the exit code. Optional QEMU and toolchain tests may skip. Use the artifact runner for the portable plotting workflow.
- The iMC dry runs select a test-only reachability table from campaign `20260901_040113`. Only the epoch is replaced. Its synthetic two-socket topology cannot satisfy the live boot check. A real run needs its own address and controller maps.

The experiment notes retain some historical campaign names, section references and `log/` paths to identify prior work. Internal plans and log directories are excluded. Start with the linked experiment index for the maintained entry points.

## Focused evaluation

Run `make -j4 artifact-check` from the activated environment or set `PYTHON=.venv/bin/python` on the make command line. This builds the 11 host unit programs and the RSF planning helper, then runs the host units, selected experiment tests and replay regression tests. It uses synthetic fixtures and saved inputs only. Keep the environment separate from the system interpreter.
