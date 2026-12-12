# breakdown_tor_residency

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**How long does each bar of the two latency-breakdown figures sit in a CHA's
TOR, and — where the home is on the other socket — how do its TWO entries
nest?**

The figures
([`doc/writing/plots/path1/breakdown/`](../../../doc/writing/plots/path1/breakdown/),
[`doc/writing/plots/path2/breakdown/`](../../../doc/writing/plots/path2/breakdown/))
draw 28 bars over four paths. Each bar's segments are a *model*; beside the bar
the figure prints one *independent observation* in brackets — the request's own
TOR residency, Little's law over one class at one CHA:

```
R_ns = TOR_OCCUPANCY / TOR_INSERTS / f_uncore_GHz
```

Before this experiment, 13 of the 28 brackets were filled and they came from
**five different runs** with different CHAs, rep counts, uncore states and
classes. This run measures all 28 in **one campaign, one pinned CHA (15), one
pinned uncore (2.3 GHz)**, so bar-to-bar differences are a controlled
comparison rather than an assumption.

A Path-4 request (home on the far socket) opens **two** entries — one at the
requester's own socket, one at the far home's RRQ — so those bars get a pair,
and the run checks the pair is nested (`R_req ≥ R_home`).

**This experiment adds no binary.** It drives `bin/cacheline_state_latency`
(built from [`../cacheline_latency/`](../cacheline_latency/)), to which it added
three CHA PMON passes:

| pass | class | closes |
|---|---|---|
| `PASS_P` `tor_occ_rrq_any` | `RRQ`, any opcode | the far home's entry; `PASS_K` is opcode-matched to `RdData` and misses every write |
| `PASS_Q` `tor_occ_ia_any` | `iA`, any request | the host requester's entry; `PASS_J` is demand-read-miss only, so host writes and SF-hit reads had none |
| `PASS_R` `tor_occ_ipq` | `IPQ` | the holder socket's incoming snoop (Path 3's nested pair) |

## How to run it

```bash
python3 python/experiments/breakdown_tor_residency/run_v1.py --dry-run   # no rig
sudo python3 python/experiments/breakdown_tor_residency/run_v1.py --pilot
sudo python3 python/experiments/breakdown_tor_residency/run_v1.py        # 31 cells x 3
python3 python/experiments/breakdown_tor_residency/reduce_v1.py log/breakdown_tor_residency/<run_id>
```

The driver owns the rig: it refuses to start while another probe or rig lock is
alive, refuses a leaked `0x2f` in MSR `0x1a4`, re-arms the PCIe BAR, pins the
governors and the uncore ratio, and restores **the values it read** on exit.

## Known blind spots

1. **A residency is a MEAN, not one op's duration.** It is the average lifetime
   of every entry of that class that landed on CHA 15 during the window. It
   equals "one entry's life" only while `inserts/op ≈ 1`, which is gate G1;
   only a bar that passes it gets a bracket.
2. **It is not a segment of the bar.** A TOR entry can outlive the requester
   (Path 3's posted write-back) or close before the requester has the data
   (FastGO). Never add `R` into the model, never use it to revise a canon
   segment.
3. **A device cell has no IDLE arm.** `main.c` forces RAW (WORK-only) PMON when
   the measured op runs on the device, so nothing subtracts ambient. `PRQ` is
   still clean — the device is its only source — but the `IA` / `RRQ` / `IPQ`
   columns of a device cell carry ambient traffic and are recorded, not quoted.
4. **The timed phase and the PMON replay are not the same lines.** `e2e` comes
   from random whole pages; `R` comes from the bucket's 16 lines. Same class,
   same CHA, different operations.
5. **The requester-side CHA is read as "the same index on the other socket".**
   The PA→CHA hash is one function shared by both sockets
   (`doc/closed_issues/cha_hash_verify/`,
   507/507). Each corner re-proves it with `ins/op ≈ 1` in that column rather
   than assuming it.
6. **`TOR_OCCUPANCY.RRQ` is undocumented** (`plat_msr.h
   TOR_UMASK_RRQ_OCC_UNDOC`) — alive by measurement, not by the manual. Every
   RRQ residency must be quoted with its own `TOR_INSERTS.RRQ/op`. RRQ *rejects*
   are not collected by this run.
7. **The ns depend on the pinned uncore.** WORK−IDLE cancels `CLOCKTICKS`, so a
   cell cannot self-calibrate after the fact; the manifest therefore carries
   `0x620` as-found / pinned / restored, and the reducer refuses to convert
   without them.
8. **The bucket's CHA is checked by measurement, not by a table.** The binary
   hammers each candidate line and keeps only those whose measured home CHA is
   the pinned one; the 16 PAs are printed into `result.rpt` as the audit trail.
   A saved `plat_addr_map` table would be a *weaker* check here — those maps are
   per-boot and per-1 GiB-window.
9. **One CHA (15), one run.** Cross-CHA variation is outside this experiment.
10. **A `hot_floor` of 44 ns means the core downclocked**; that rep's `e2e` is
    void. `R` does not depend on the core clock and stays quotable.
