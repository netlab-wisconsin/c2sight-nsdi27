# What question does this answer

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Do host HDM M reads issue media AR requests like cold I reads, or show a different AR/AW fingerprint?
Design: `doc/specs/2026-09-08-hdm-host-bias-tap-rerun-ds.zh.md`.

# Which doc owns the results

`doc/opened_issues/hdm_host_bias_saturation/`, with all raw runs in `log/hdm_host_bias_saturation/tap_<timestamp>/`.

# How to run it

Build `make hb_tap_probe`; run through the campaign wrapper holding the rig flock and prefetch bracket.
Single-cell arguments: `bin/hb_tap_probe --state M --readers 8 --rounds 50 --tap-lines 1 --tap-offset 524288 --out-dir log/<run>/<cell>`.
`--no-tap` is the bandwidth twin. Every round rebuilds state and reads exactly once.
`--idle-control` keeps the same state construction but opens a 2 ms idle capture window without a measured read.

# Known blind spots

The tap samples a narrow address window. AR wins same-cycle arbitration; AW/R/B are lower bounds.
The ring has no overflow flag, so small-window bounds and cold-read coverage are essential.
The current tap sees aximm0 only: an even-only cold walk is visible and the odd-only twin is not.
Observed stride 2 is not proof of a 128 B media granule.
BEAT_DONE can discard the next queued event (reproduced with the existing RTL); a missing AR after an AW is not proof of no read.
Use a one-line filter for the first-request fingerprint; larger bursts undercount even without overflow.
Media AR proves an accepted read at this interface; it does not prove the returned data was used by the CPU or locate the throughput limiter.
