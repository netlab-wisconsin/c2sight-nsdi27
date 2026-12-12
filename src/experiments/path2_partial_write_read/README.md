# path2_partial_write_read

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

This probe compares the Path2 (host-DRAM, no-holder) partial/full write pairs:
host NTW/NTWF, and device NC/NCF and NCP/NCPF. The methodology and frozen
vocabulary are in doc/specs/2026-09-12-path2-partial-write-read-ds.zh.md.

Results belong in doc/opened_issues/path2_partial_write_read/README.md, never
in this README or the design document.

Run the campaign through python/experiments/path2_partial_write_read/run.py.
It serializes use of the shared rig lock, establishes a fresh flushed 4 KiB
host-DRAM pool before every measured operation, and restores the TGEN byte
strobe to full64 on exit. The latency phase emits one raw sample per
independently rebuilt line. The PMON phase emits raw WORK, matched IDLE and
signed-difference rows per PMU event; setup and byte verification are outside
the counter window.

Blind spots: iMC CAS counters do not have an address or payload tag, PMON
replay is not a per-transaction protocol trace, and host TSC versus FPGA timer
are separate clock domains. imc_buffer is deliberately not exposed until the
requested WPQ-hit encodings have a positive control; a silent-zero counter is
not evidence that an activity is absent.
