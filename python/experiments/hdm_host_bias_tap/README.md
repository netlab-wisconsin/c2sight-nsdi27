# What question does this answer

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Reproduce host HDM M/I/E saturation and inspect the media tap under each initial state.

# Which doc owns the results

`doc/opened_issues/hdm_host_bias_saturation/tap_rerun_20260908.md`.
Methodology: `doc/specs/2026-09-08-hdm-host-bias-tap-rerun-ds.zh.md`.

# How to run it

Build `make hb_tap_probe`, then run `sudo python3 python/experiments/hdm_host_bias_tap/run_tap.py --phase main --readers 7,8,16`.
The runner holds the shared rig flock, records the loaded tag and binary hashes, and restores as-found prefetch MSRs.
`--phase baseline` uses the original `bw_run`; `--phase twins` pairs tap on/off; `--phase samples --offsets 524288,1572864,7864320` samples other locations.
All output stays under `log/hdm_host_bias_saturation/`; each campaign keeps an immutable copy of both binaries.

# Known blind spots

The existing trace sees aximm0 only and its BEAT_DONE logic can discard queued events.
The default single-line sample measures the first-request fingerprint, not a lossless media census.
I uses untimed serial CLFLUSH setup rather than the original parallel cold-pass setup; baseline and tap-off twins check throughput compatibility.
