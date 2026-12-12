# python/experiments/remote_sf — device HDM directory / host Remote-SF analysis

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Analysis + plotting for the investigation **"does the device keep a coherence directory for
HDM lines?"** — concluded: **no device / in-HDM directory; the host tracks HDM copies (host SF,
CXL spec A.3.1); the ~18 MiB remote cap is the host Remote Snoop Filter.**

Issue doc: `doc/opened_issues/device_hdm_directory.md`
Probe:     `src/experiments/remote_sf/dcoh_dir_probe.c` → `bin/dcoh_dir_probe`
Results:   `results/dcoh_hdm_directory/`

## Main-line tooling (the capacity / Remote-SF result)
- `plot_dcoh_4corner.py <run.txt> <out.png>` — 4-corner {victim,writer}×{S0,S1} latency-vs-N chart.
- `plot_dcoh_sf.py <run_dir> [out.png]` — dual-axis: victim latency + `SF_EVICTION` + `LLC_VICTIMS`
  vs N (the SF-vs-LLC discriminator; expects `s0.txt`/`s1.txt` in the dir).

## Side-branch tooling (earlier phases — per-op traces & PMON Probe A/C)
- `hdm_trace_lib.py` — HDM/CLST unified-trace loader (DATA/OTHER/NOADDR classification).
- `analyze_hdm_perop.py` / `hdm_perop_summary.py` — per-op same-line multi-AR analysis (Phase 1).
- `hdm_pmon_lib.py` / `analyze_hdm_hostdir.py` / `run_hdm_hostdir.sh` — host-directory PMON Probe A/C.
- `test_hdm_trace_lib.py`, `test_hdm_pmon_lib.py` — unit tests (run from this dir: `python3 -m pytest`).

Same-dir imports (run scripts from this dir): `hdm_perop_summary`→`analyze_hdm_perop`→`hdm_trace_lib`;
`analyze_hdm_hostdir`→`hdm_pmon_lib`.
