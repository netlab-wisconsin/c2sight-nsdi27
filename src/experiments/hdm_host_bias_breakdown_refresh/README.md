# hdm_host_bias_breakdown_refresh — the HDM Host-Bias device-demand breakdown

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

For a **device demand on the device's own HDM under Host Bias**, per corner:

1. How long does the LS **request** TOR entry live, and how long does the RS
   **snoop** TOR entry live? Both sides, both as `occupancy / inserts`, in the
   same pass and window — the seven-pass September census had the RS IPQ
   *inserts* only, and an insert count is not a lifetime.
2. Does the request produce an **OSB** broadcast, separately from ordinary
   snoops, with a same-opcode no-holder twin, a matched null and a host-DRAM
   positive control in the same run?
3. Do `RS E RdC` and `RS S Rd` snoop the remote socket at all, and is there any
   far RRQ / directory / memory activity behind them — i.e. is the LS deciding
   from its RSF, or is a remote home being asked?
4. Where does the extra time of the `RS M` corners sit: before the request
   reaches the host, inside the LS TOR entry, inside the RS snoop entry, or in
   the HDM media tail?
5. With the model's fence removed, what is the actual timing boundary? The main
   write actor is **unfenced** (`plain`), and the historical fenced actor is
   kept as its own four cells rather than subtracted as a constant.

The matrix is 7 holders (`S0_I`, `S1_E/M/S`, `S0_E/M/S`) x 4 opcodes (RdCurr,
RdShared, ItoMWr, WOWrInvF) = 28 corners, of which nine are the figure's bars,
plus the controls the ds makes preconditions: the RS address-history ladder
(`never_rs` / `rs_flush` / `silent_evict`), four host-DRAM positives, three
device-cache-hit calibrations, four single-line HDM flushes with their empty
floor, and four legacy fenced write twins.

## How to run it

```bash
# the campaign, phase by phase, under the box-wide rig lock
sudo python3 python/experiments/hdm_host_bias_breakdown_refresh/run_refresh.py \
     --phases A,B,C --run-id v1_20260909

# one phase by hand
sudo bin/hdm_hb_refresh_probe --phase B --blocks 5 --pairs 30 \
     --passes mem,dir,sf,tor_ins,tor_prq,tor_rrq,tor_ipq,snoop_split,snoop_resp,prq_reject \
     --out-dir log/hdm_host_bias_breakdown_refresh/<run>/phaseB

# no hardware at all: writes matrix.csv (49 rows) and stops
bin/hdm_hb_refresh_probe --dry-run --phase C --out-dir /tmp/x

# reduce one phase directory to summary.csv + coverage.csv
python3 python/experiments/hdm_host_bias_breakdown_refresh/reduce.py \
     --run-dir log/hdm_host_bias_breakdown_refresh/<run>/phaseC
```

Output under `--out-dir`: `manifest.json`, `matrix.csv`, `pools.csv`,
`windows.csv`, `latency.csv`, `state_witness.csv`, `trace_events.csv`, and
after `reduce.py`, `summary.csv` and `coverage.csv`. Schema version 1; a column
or measurement-semantics change bumps `HHB_SCHEMA_VERSION`.

`--device-bias` exists only to refuse, in the probe and in the driver. A
`--passes` list without `tor_ipq` is refused as well.

## Known blind spots

- **Two TOR lifetimes are not an end-to-end decomposition.** `R_req` (LS) and
  `R_snp` (RS) overlap in time and are measured in different passes. They
  constrain an interval; they may not be added into a bar.
- **A clean corner may have no identifiable IPQ entry at all.** Then the
  honest output is a counting upper bound, never a residency of 0 ns.
- **Host cache I is not "the RSF has no entry".** That is what the
  `rsf_history` ladder exists for, and `never_rs` needs its own pool the RS has
  never touched — including never having been CHA-hammered from the RS.
- **The media tap is a capture LOWER BOUND.** The 0x300 frame's `BEAT_DONE`
  pop suppresses the next latch (reproduced in RTL simulation on 2026-09-08),
  so a zero AR does not mean "no HDM read" and one AW does not mean "one
  write". Reloading the RTL is out of scope for a normal run.
- **`cafu_b` is not the media commit.** It is when the CAFU saw B. The plain
  and fenced numbers are different boundaries and are never merged.
- **An HDM line has no host iMC box**, so the memory witness constrains *host
  DRAM* traffic only. It says nothing about the device's own DDR.
- **A pool that could not be grouped onto one (LS, RS) CHA pair is diluted.**
  `pools.csv` records `validation_status`; a `per_pa` pool's per-CHA counts are
  a group aggregate, not one slice.
- **Device Bias is not measured here** and the figure's two DB anchors stay
  explicitly historical.
