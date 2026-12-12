# Host full / partial non-temporal writes

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

`host_ntw_probe` measures one aligned line operation followed by MFENCE.
`--payload-bytes 64` (default) issues two adjacent32 B NT stores;
`--payload-bytes 32` writes only the low half. Both use64 B address stride.

Paths: P1_M local holder/local home; P2_I no holder/local home;
P3_M remote holder/local home; P4_I no holder/remote home.
The issuer is on S1. CPU/home validation prevents a path name from silently
selecting the wrong topology. The holder handshake uses C11 atomics; target
memory uses the L0 allocator with NUMA verification and explicit4K pages.

`--verify 1` enables post-timing byte and guard checks for smoke only;
performance calls leave it off. Per-sample raw and frame-corrected latency
are emitted separately. No TOR or memory-read event interpretation is made.

Build: `make host_ntw_probe bw_run`.

- Combined design
- [Campaign runner and reduction](../../../python/experiments/host_ntw/README.md)
- Results
