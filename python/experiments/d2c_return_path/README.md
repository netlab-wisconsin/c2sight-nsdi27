# `d2c_return_path` — is the Path-2 device-read residual the Direct2Core shortcut?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer?

`doc/writing/plots/path2/breakdown/`'s Path-2 **device read** bar has a residual
its model cannot account for. The residual is not in the link-crossing constant
and not in the home CHA's own TOR residency, so it is on the **return leg,
after the home**. One mechanism is left standing: **Direct2Core** — the M2M can
push memory data straight to a requesting core, bypassing the home CHA, and
there is no Direct2-device. If that is the whole story, the model is not
"the device is slower", it is "the figure gave a device bar a constant measured
on a requester that had a shortcut".

Two arms, and neither answers alone:

| arm | tool | what it can do |
|---|---|---|
| `ARM_B` | `bin/cacheline_state_latency`, a 2×2 of corners | the only arm that can *establish* the mechanism — but its difference has a snoop mixed into it |
| `ARM_A` | `bin/imc_cas_corner` under `perf stat -a` | can only *kill* a hypothesis: `DIRECT2CORE_NOT_TAKEN_DIRSTATE` says when D2C was refused, never when it was taken |

Design (methodology authority, and the place a disagreement gets resolved):
`../../../doc/specs/2026-09-04-d2c-return-path-ds.zh.md`.

## How to run it

Needs root and the FPGA BAR armed (the driver arms it). It takes the box-wide
rig lock for the whole run and refuses to start beside another probe.

```bash
python3  run_d2c_return_path.py --dry-run          # plan + every command, touches nothing
sudo python3 run_d2c_return_path.py --phase 0      # ds §4 phase 0 only: dry-run every cell
sudo python3 run_d2c_return_path.py                # phases 0..3, ~20 min
python3  reduce_d2c.py log/d2c_return_path/<run_id>   # re-reduce without re-measuring
```

Four phases, in the ds's fixed order (never randomised: the I build is
sensitive to what touched the page before it, so every cell is a fresh process
with a fresh buffer):

0. `--dry-run` every ARM_B cell and check the corner string and the I
   construction the binary *plans* against the ones this driver asked for.
1. ARM_B — the 2×2 plus the forward baselines, both holder families.
2. ARM_A — six sustained single-corner windows under one perf bracket.
3. ARM_B's B1/B2 again with the M2M events bracketed outside the process.

Outputs land in `log/d2c_return_path/<run_id>/`: `manifest.json`,
`result.csv` (the ds §7 frozen schema), `summary.csv`, `perf_events.csv`,
`report.txt`, `raw/`.

## Known blind spots

**The gate that decides whether the experiment happened is G1.** The ds's lever
is the home's in-memory directory bit, and `--start-node` is supposed to move
it. If the dir=I cells do not read `dir_lookup_nosnp ≥ 0.8`, the directory was
never a controlled variable and **"no difference" is not a result** — the arm is
void. Read `report.txt`'s gate block before any number in it.

**A plain CLFLUSH does not write the home's directory.** A flush of a line this
core does not hold, or holds clean, has nothing to write back, so the physical
frame keeps whatever directory bits its previous owner left. That is why
`--i-construct` exists (`plain` | `read` | `write`, `plain` being what every
corner in this repo used before 2026-09-04) and why the run carries the 2×2
twice. It is also why a cell can look like a controlled dir=A/dir=I pair and
not be one.

**`DIR_LOOKUP.SNP` is not a directory dump.** It answers "must the *other*
socket be snooped for this request". For a **remote** requester the other socket
is the requester itself, so the counter reads NO_SNP whatever the directory
holds — which is why G1 is exempt for ARM_A's remote arm (A6) and why that arm's
`dir_expected` column must not be read as a measurement.

**`d2c_nt_dir` is NOT_TAKEN, not TAKEN.** It cannot separate "asked and refused"
from "never eligible", so a zero on the device side says nothing at all. The
run carries `DIRECT2UPI_NOT_TAKEN_DIRSTATE` and a remote-requester arm beside it
for exactly that reason: without them, a zero cannot be told from a counter that
never fires on this machine.

**Two clocks.** A host median is host TSC; a device median is the FPGA's 400 MHz
transaction clock. Every subtraction in `summary.csv` stays inside one frame.
The ds's "host dir=A exposure ≈ device exposure" line crosses frames and is
circumstantial only.

**One CHA for the counters, every CHA for the latency.** `--cha-pin 15` steers
the PMON replay's bucket; the timed phase still walks whole random pages. So the
counter columns are CHA 15's and the median is not — this run cannot make a
per-CHA claim, and the device's residual is known to vary by ~25 ns across CHAs
(`doc/closed_issues/events_verify/device_dram_residual_mesh_route.md` Part B).

**Phase 3's perf window is not the whole process.** It opens just before the
binary starts and closes at the `CASE case=` marker, because the binary programs
the M2M boxes itself (PCICFG counters 0/1, plus a box reset per replay window)
and would otherwise destroy the counts. So the window holds the page build, the
state construction and the timed loop — `m2m_imc_rd_per_op` is above 1 by
construction there, and the numbers to read are the rates in `report.txt`.
