# cold_read_window — per-phase counting of the host cold-pass read

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

`HDM.coldsat.s1.dram_s0.rd.*`, the host→DRAM control of the HDM bandwidth
family, repeats *flush → read once* and divides bytes by the read time alone.
Its iMC CAS counts, however, bracketed the whole call — flush **and** read
(`imc_bracket=wall_incl_flush` in every old row). This experiment asks two
things that the old row cannot answer:

1. In which phase — flush, the idle gap after it (`flush_tail`), the read, or
   the idle gap after the read (`read_tail`) — do the extra CAS writes and the
   M2M `DIRECTORY_UPDATE.ANY` events actually occur?
2. What are the read-only CAS read / write counts and the read bandwidth?

It assumes neither that the writes come from the flush nor that a new window
changes the bandwidth.

## How to run it

```bash
make bin/bw_run bin/bw_coldwin_test && bin/bw_coldwin_test    # no root, no PMU

D=log/cold_read_window/$(date +%Y%m%d_%H%M%S)
P=python/experiments/cold_read_window/run_cold_read_window.py
sudo -n python3 $P --stage smoke  --run-dir $D --wait --build   # ~1 min, look first
sudo -n python3 $P --stage A      --run-dir $D --wait           # boundary check
sudo -n python3 $P --stage B      --run-dir $D --wait           # tails + cross-process G5 (kept as a record)
sudo -n python3 $P --stage B2     --run-dir $D --wait           # paired rounds: the G5 that gates C (ds §4 revision)
sudo -n python3 $P --stage C      --run-dir $D --wait           # refused unless B2's paired G5 is stable
sudo -n python3 $P --stage legacy --run-dir $D --wait           # old construction, reproduction only
python3 python/experiments/cold_read_window/reduce_cold_read_window.py $D   # re-reduce any time
```

`--dry-run` prints every replay's command and touches nothing. Each stage
takes the box-wide rig flock for its whole life and restores MSR 0x1a4,
MSR 0x620, the 2 MiB hugepage counts and the worker cpufreq settings to the
values it found.

One replay is one `bin/bw_run` process:

```bash
sudo bin/bw_run --actor host --dir rd --target dram:0 --op-socket 1 --cold-pass \
  --setup none --ws-bytes 536870912 --hp 2M --cpus 32,...,47 --conductor-cpu 48 \
  --duration-ms 3000 --cold-settle-us 200 --cold-read-drain-us 200 \
  --cold-warmup-ms 3000 --cold-counter-phase read --cold-out DIR
```

`--cold-counter-phase none` is the same loop with no counter opened (the
`timing_only` construction of ds §4). Without `--cold-counter-phase`, `bw_run
--cold-pass` is the historical loop, unchanged.

## Known blind spots

- **A disabled counter does not stop a transaction.** The window switch is
  `PERF_EVENT_IOC_DISABLE/ENABLE` on 32 fds, one after another, with every
  worker parked. A write the flush posted and the memory controller finishes
  later is counted in whatever window is open then, or in none. Two tails,
  the settle/drain sweep (stage B, G5) and the phase-sum check (G6) expose
  this; they do not remove it. A count of 0 in a window is not proof that no
  operation happened.
- **The gate is the package freeze, and it is package state.** By default a
  window opens and closes with one write of MSR 0x2ff0 on the home package,
  so every iMC and M2M box switches at once, and the window length is the
  conductor's clock between the two writes. The gate is proven when the
  counters open (frozen, nothing moves; open, the ambient reads count). A
  `bw_run` killed mid-run leaves that package frozen. The driver clears
  0x2ff0 on both packages on every exit; after a replay run by hand, do the
  same (`sudo wrmsr -p 0 0x2ff0 0; sudo wrmsr -p 32 0x2ff0 0`), or every later
  uncore read on the box is a silent zero.
- **The ioctl switch opens the boxes one by one.** `--cold-counter-switch
  ioctl` leaves no package state, but it enables 32 fds one after another,
  and each enable edge then takes milliseconds (measured in the first smoke;
  numbers in the results document). A read replay's real flush→read gap is
  then that edge, not the settle. Under either switch `rounds.csv` records
  every edge and the real gap (`flush_to_read_s`), the IDLE replay passes the
  same edges, and G4 compares the read bandwidth with the no-PMON
  construction.
- **Each process has its own directory-write fraction.** On a far-home read,
  the fraction of lines whose directory is written on each flush and each
  read is fixed for the life of one `bw_run` process and differs between
  processes (the 2026-09-11 run; numbers in the results document). A median
  over three separate processes can therefore land on either level, which is
  why B's cross-process G5 failed. Compare two settings INSIDE one process
  (stage B2, `--cold-alt-settle-us` / `--cold-alt-drain-us`), never medians
  across processes. What sets the fraction is not measured here.
- **Phase replays are separate processes.** Each phase is counted in its own
  3 s replay; the phases are never counted in the same round. G6 checks that
  they add up to the `cycle` replay; it does not make them one measurement.
- **Warm steady state, not a first touch.** Every replay first runs ≥ 3 s of
  the same rounds. The result describes repeated cold passes after that
  warm-up, not the first I-state read of freshly allocated pages. "The host
  caches are flushed" is not "the directory state is I": this experiment
  neither sets nor reads the per-line directory state.
- **A per-read-op write count is not a cause.** Even a read window with
  CAS writes and directory updates does not prove that those writes cost
  bandwidth, nor that nested tracking is the bottleneck (ds §6).
- **Stage C without tails.** C samples `read`, `flush` and `cycle` only,
  unless `--c-tails`; its G6 then adds up the phases it has.
