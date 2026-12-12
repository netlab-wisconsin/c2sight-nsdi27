# `path3breakdown` — the direct-data-return counters, and the derived tables

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Two things live here. `derive_tables.py` is the read-only analysis over existing
runs that produced `doc/opened_issues/path3_breakdown.md` T1–T10. The
`d2c_witness` trio is a **new measurement**, and the four sections below are
about it.

## What question does this answer?

`doc/opened_issues/path3_breakdown.md` §5's surviving hypothesis **H5**
says a request's last step inside the home CHA's entry is "the home handles the
response and issues the completion", and that three requesters differ in whether
they wait for it:

| requester | how the data arrives | does it wait for the home's completion? |
|---|---|---|
| host read | a **direct** path — M2M Direct2Core on Path 2, the remote holder's forward on Path 3, Direct2UPI + the local M3UPI's D2C on Path 4 | no, it finishes when the data lands |
| host write (RFO) | it needs ownership, so it waits for GO | yes |
| device | GO **and** data both come from the home's CXL agent; there is no Direct2-device | yes |

On Path 2 that direct path is already counted (M2M `DIRECT2CORE` 0x16 reads
0.995/op for the host and 0.012/op for the device — `d2c_return_path/README.md`
§2.5b). **On Path 3 and Path 4 it is not.** The only evidence there is the time
relation between the e2e latency and the CHA TOR residency, which is indirect.

This experiment reads the counter itself: M3UPI `D2C_SENT` (0x2B) and `D2U_SENT`
(0x2A), with `RxC_INSERTS_VN0.BL_RSP` / `.BL_WB` as the proof the data really
crossed UPI, M2M's D2C-taken / D2C-not-taken-dirstate / IMC_READS beside them,
and UPI `DIRECT_ATTEMPTS` as a second witness. Fourteen corners: **five
controls** (Path 1 and Path 2, where the answer is already known — three host
and two device), six on Path 3, three on Path 4.

It can **kill** H5 — if a host read on Path 3 does not take the shortcut, or if
a device read does — and it can support it, if the host's count exceeds the
device's at the same corner and does not where no data crosses UPI.

**What it cannot do, measured:** deliver "≈ 1 per op". These counters are
machine-wide, and this box idles at **1.18 `d2c_sent_s1` per 64 000 ops** — 59×
the design's ambient budget and the same size as the signal. So the readable
quantity is a **difference**, not an absolute count. See the design's §12 and the
results doc's §11.2.

Design (methodology authority, and where a disagreement gets resolved):
`../../../doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md`.
Its §11 records what the pre-run encoding check against the vendor manual
changed.

## How to run it

Needs root and the FPGA BAR armed (the driver arms it). It takes the box-wide
rig lock for the whole run and refuses to start beside another probe.

```bash
python3  run_d2c_witness.py --dry-run                    # plan + every command, touches nothing
sudo python3 run_d2c_witness.py --phase 0                # dry-run every cell, check its corner name
sudo python3 run_d2c_witness.py --reps 9                 # Set A: 14 cells x 9 reps, ~14 min
sudo python3 run_d2c_witness.py --sets B,C --run-id <id> # the CHA sets, into the same run dir
python3  reduce_d2c_witness.py log/path3breakdown/<run_id>   # re-reduce without re-measuring
```

| file | role |
|---|---|
| `d2c_witness_cells.py` | the matrix, the three event sets, ds §6.1's expectation table, the G7 reference latencies. Everything else reads this one copy. |
| `run_d2c_witness.py` | the driver: rig gate, governor + uncore pin, one `bin/cacheline_state_latency` per cell inside a `perf stat` bracket, the matched idle bracket, then the reducer |
| `reduce_d2c_witness.py` | `result.csv` (one row per set/cell/rep, ds §7's frozen schema) + `summary.csv` (median over reps, gates, `verdict`) + **`families.csv` (the judgement: the same-construction host-vs-device contrast and its rep-paired double difference)** + `paired.csv` + `perf_events.csv` (raw / ambient / net per label) + `report.txt` |
| `derive_tables.py` | unrelated: the read-only tables T1–T10 over older runs |

The perf bracket, the `cat`-on-a-pipe window and the uncore-freeze thaw are
`d2c_return_path`'s, reused through optional parameters rather than re-typed;
`tests/unit/test_path3breakdown.py` asserts those defaults are unchanged.

Order is fixed and never randomised: **W8, W9, W10, W13, W14** (the controls, so
a dead counter or a dirty ambient is found first) → W1, W2, W3, W4, W11, W12
(Path 3) → W5, W6, W7 (Path 4). A rep is a whole round, not the same cell N
times, and each cell is followed immediately by its own idle bracket of exactly
its own length (`<cell>/r<k>/amb/perf.csv`) — the shared per-rep bracket drifted
9.4 → 1.8 per op *within one rep* on the pilot run.

Outputs land in `log/path3breakdown/<run_id>/`.

## Known blind spots

**A counter says which path the data took, never how long it took.** H5's
30–45 ns stays an inference from the e2e-vs-residency relation.

**The difference is not a per-op count.** The window carries the page build and
the state construction as well as the timed ops — a control corner that moves no
data over UPI still reads 1.2–9.0 BL beats per op — and `D2C_SENT` has one
manual sentence and no unit mask, so whether it counts packets or flits is
unknown. Direction and sign are what this instrument establishes; a magnitude
quoted as "N direct returns per op" is an over-read.

**The perf window is not the whole process.** It opens just before the binary
starts and closes at the `CASE case=` marker, because the binary programs the
M2M and CHA boxes itself and leaves the uncore global freeze (MSR `0x2FF0`) set
on exit. So the window holds the page build, the state construction **and** the
timed loop — every per-op column is diluted by whatever the construction did.

**Which is why half the columns are recorded and never judged.** The
construction's data flows S1 → S0 (the S0 core's RFO fetches from the S1 home),
so it fires exactly the S0-side D2C columns and the S1-side D2U columns. Those
are in `POLLUTED_BY_CONSTRUCTION` and no gate touches them. A Path-4 cell has no
construction data flow at all, so both sides are clean there.

**`D2C_SENT` / `D2U_SENT` have one manual sentence each and no unit mask.**
"Direct to core" means the data packet bypasses the CHA on its way to the core.
Whether the **GO** also bypasses it, the counter does not say — so "the read
does not wait for the completion" still rests on the timing evidence, not on
this run.

**`d2u_taken` (M2M 0x19) is a scan column, not a witness.** The event is absent
from the SPR uncore guide, its umask is borrowed from a sibling event's table,
and it has already been measured near zero on this host. A zero there cannot be
told from a counter that never fires. The documented D2U witness is `d2u_sent`
(M3UPI 0x2A). Same caution, milder, for `d2c_taken` (0x16): undocumented on SPR,
but alive by measurement at 0.995/op.

**`upi_d2c` counts attempts, not successes.** The manual says "the number of DRS
packets that we **attempted** to do direct2core/direct2UPI on", and its two bits
name the destination, not the outcome. `upi_d2c ≈ 1` beside `d2c_sent ≈ 0` is
"asked and refused" — a result, not an instrument fault.

**G4 and G5 rest on a reading of `BL_RSP` vs `BL_WB` that the manual does not
force, and the 2026-09-05 run confirmed the manual's reading, not the gates'.**
`BL_WB` reads the same 1.11–1.16 per op on the dirty-holder device bar (W3) and
the CLEAN-holder one (W12), so it does not separate a writeback from a
cache-to-cache forward — exactly what Table 2-392's "or cache to cache
transfers" says. **G5 is therefore not a holder-state discriminator**; the
holder state is established by the e2e reproduction instead (§11.3 of the
results doc). G4 fails on 13 of 14 cells for the same kind of reason: the
controls' own floor is 1.2–9.0 per op, so its band is meaningless in this window
shape. Both were written down as a risk before the run.

**Two clocks.** A host median is the host TSC; a device median is the FPGA's
400 MHz transaction clock. This run compares counts, never latencies across the
two.

**The host e2e drifts 10–25 % run to run.** G7 therefore *gates* a device cell
at ±3 % (a miss means the rig is not in the state this experiment assumes) and
only *marks* a host cell against its recorded cross-run span.

**Set B / C are symbol inference.** The uncore guide gives CHA `DIRECT_GO_OPC`
(0x6D) and `DIRECT_GO` (0x6E) a bit position and a symbol and **no description at
all**. They are recorded; they may be read as a witness only where host and
device split cleanly (≥ 0.8 against ≤ 0.2), and never as a counter-argument.
