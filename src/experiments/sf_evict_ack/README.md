# `sf_evict_ack` — does the inserter wait for the SF back-invalidation?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

When a host CHA evicts a snoop-filter entry for capacity it must send a
back-invalidation to whoever held the line — an H2D `SnpInv` when the holder is
the CXL device. **Does the request that caused the eviction wait for the answer?**

- **H0 fire-and-forget** — the inserter takes the entry and leaves.
- **H1 waits, on the critical path** — the inserter's latency carries a whole
  snoop round trip.
- **H2 waits, off the critical path** — the core sees nothing; the CHA's TOR
  entry lives until the response lands.

It is the **inserter** side of "the device occupies host SF". The victim side is
already costed (`open_issues.md` §13); this side had never been measured, and
under H1 an ordinary host miss would pay for the device's presence.

The shape: the device takes X first, so X is the oldest entry of its
`(CHA, set)`. Helper cores hold N congruent lines. One probe core then issues a
**single timed load** of the (N+1)'th congruent line — that load is the
inserter. The CLST monitor, filtered in hardware to X's 64 bytes, says per trial
whether X died during the fill, during that load, or not at all.

## How to run it

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006          # the BAR, or all MMIO is silent
sudo ./bin/sf_evict_ack_probe --node 1 --probe-cpu 36 \
     --rows none,dev_e,dev_m --fill-ladder 0,22,23,24,25,28 \
     --trials 800 --reps 3 --uncore-ratio 23 \
     --out-dir log/sf_evict_ack/<stamp>
python3 python/experiments/sf_evict_ack/analyze.py  log/sf_evict_ack/<stamp>
python3 python/experiments/sf_evict_ack/plot_d_ack.py log/sf_evict_ack/<stamp>
```

Root, the MSR device and the FPGA BAR. ~95 s for 43 200 trials. It holds the
FPGA (TGEN + the one CLST monitor a process may own), so check `ps` first.

Three defaults that are measurements, not taste:

- `--oracle-wait-us 200` — the CLST beat needs ≳ 100 µs to reach the poll
  thread's counter. At 20 µs a fill-caused snoop lands in the insert segment and
  the trial is misclassified as "the timed load did it".
- `--uncore-ratio 23` — `TOR_OCCUPANCY` counts UNCORE cycles, so an unpinned
  uncore makes the H2 witness a number with no unit.
- `--l2-set-cap 12` — congruent lines all land in one 16-way L2 set on whichever
  core holds them, so a helper given more than 12 evicts its own fill.

## Known blind spots

1. **The `core_*` rows are not implemented.** The host-holder comparison comes
   from the `none` row's own overflow (at N ≥ 25 the timed load evicts a helper's
   private-E line), which changes the fill by one line at the same time. Its
   eviction term is an estimate with a wide bar, and device-vs-host is **not**
   separable at this resolution.
2. **An `SnpInv` reaching the device does not prove the device still held data.**
   The DCOH may have silently evicted X from its small cache; it answers
   `RspIHitI`, still a round trip, no data. So `dev_e` ≈ `dev_m` is consistent
   with both "the wait does not depend on data" and "it was already gone".
3. **The PMON window spans the fill AND the insert.** A snapshot between them is
   ~64 preads of dead time next to a set that is exactly full. So the TOR figure
   is the extra aggregate IA occupancy at `cha_X` attributable to the one
   evicting request, not an observed lifetime of one entry.
4. **The set-index bit range is a hypothesis here** (`--set-lo/--set-hi`,
   default `PA[16:6]`). It was measured on `host-2`; on this rig the
   in-run evidence is the ladder's own step, which a pool scattered across sets
   could not produce.
5. **Gate A7 under-reports and must not be used as a gate.** Its cut comes from
   the probe core's hot/LLC ruler and separates L1 from L2, not private from
   shared. The fill's real control is the ladder: `p(fill) = 1` above the way
   count is only possible with a resident fill.
6. **One inserter, one quiet machine, DRAM-homed lines only.** The conclusion is
   mechanical — whether the CHA makes the requester wait — not a statement about
   behaviour under load, about HDM-homed lines, or about a *device* inserter
   evicting a host core's entry (a PRQ-sourced request may complete under
   different rules).
