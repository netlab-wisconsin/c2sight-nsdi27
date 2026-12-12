# osb_upi_bwlat — UPI directional pressure × OSB probability

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Fix one host-DRAM line whose home is **socket 1** and whose only copy is
Modified on **socket 0**, then time a socket-1-local read of it.

With UPI idle, this machine does not wait for the in-memory directory (GDir)
before snooping: the home CHA issues an **OSB** (Opportunistic Snoop
Broadcast) to the one peer socket in parallel with the directory read, so the
directory is read but is not on the critical path. That is the standing
explanation for why a HitMe hit and a HitMe miss cost the same on this part
(`event_05_hitme_lookup.md` §5.3).

This experiment asks whether **loading UPI in a chosen direction** makes that
broadcast back off, and whether the directory then becomes visible in the
latency.

**The pressure is a peer-memory COLD READ** (design spec §3.2, rewritten
2026-08-29). `fwd` / `rev` name the **request** direction; the 64 B response
comes back the other way:

| direction | readers | memory read | request | returned data | x axis |
|---|---|---|---|---|---|
| `fwd` | S1 | node 0 (S0) | S1 → S0 | S0 → S1 | S0 Tx `ALL_DATA` |
| `rev` | S0 | node 1 (S1) | S0 → S1 | S1 → S0 | S1 Tx `ALL_DATA` |
| `bidir` | both, on disjoint pools and cores | | | | |

The clean-E cache-to-cache forward this probe used to drive is a **retired**
traffic class. Its `result.csv` is schema v1 and the reducer refuses it: v2
keeps some v1-shaped column names while reading the **other socket's**
counter, so the two may not be merged, paired or plotted together.

**The verdict is a conjunction of three facts, and no one of them is enough.**

```
  p_osb falls              the broadcast really did back off
  AND p_snoop stays ~1     the snoop was DELAYED, not cancelled: the same
                           transaction, differently scheduled
  AND exposed_gdir_ns      the extra time lands on the GDir arm and NOT on
      rises                the matched HitMe arm
```

UPI pressure queues the snoop request and the data response under *every*
hypothesis, so a bare latency slope under load proves nothing about OSB. The
**HitMe control** — the same holder, the same snoop, the same UPI crossing,
built so that the home has a HitMe entry and does not have to read the
directory — is what subtracts the queueing the two arms share.
`exposed_gdir_ns = delta_gdir − delta_hitme` is the headline number, and it is
a difference of two differences.

**And that difference is not sufficient on its own.** A peer-memory read loads
the **target socket's memory controller** by construction, and for `rev` the
target is S1 — the socket whose DRAM holds the directory. The HitMe arm never
reads the directory, so a busy S1 iMC makes the GDir arm pay and the HitMe arm
not: `exposed_gdir_ns` rises with no OSB involved at all, and the
difference-in-differences cannot tell that apart from backoff.

| observed | the only thing you may write |
|---|---|
| `exposed_gdir` ↑ with `p_osb` **flat** | iMC / link **queueing** — never "backoff" |
| `p_osb` ↓ ∧ `p_snoop ≈ 1` ∧ `exposed_gdir` ↑ | backoff and GDir exposure **covary** |

`p_osb` is the only discriminator, because memory-controller occupancy cannot
move an OSB count.

This is **not** a substitute for a BIOS `OSB=off` ablation (that arm is
`osb_disable/`, and it is
currently unreachable on this board). UPI pressure changes link queueing,
credits, power state and transit time all at once, so even a cell where
`p_osb` reaches zero may not be written up as "equivalent to OSB off".

Host-only: no FPGA, no BAR, no traffic generator, no BIOS or CSR write.

## How to run it

The CHA PMU and the uncore perf boxes are **shared, singleton hardware** —
check no other experiment is running and take the repo-wide lock:

```bash
ps -eo comm,args | rg '_probe|pcm|coh_runner|cacheline_state_latency'
sudo rdmsr -a 0x1a4          # RECORD the as-found value; this host reads 0x20
ls -d /sys/bus/event_source/devices/uncore_upi_*     # must list three
```

**If you kill the probe from outside, check 0x1a4 afterwards.** `exp_init`
restores the as-found prefetch setting on a clean exit and on SIGINT/SIGTERM
delivered *to the probe*, but a `pkill -f osb_upi_bwlat_probe` also matches the
`sudo` / `timeout` / `flock` wrappers, and the probe can end up killed without
its handler running. Measured 2026-08-28: 44 logical cpus were left at
`0x2f` (prefetchers disabled) after such a kill. The fix is one line, and it
writes the value you recorded above — **not** `0x0`, which on this host would
*enable* the L2 AMP prefetcher that is off in the as-found state:

```bash
sudo rdmsr -a 0x1a4 | sort -u          # anything but 0x20 is left-over state
sudo wrmsr -a 0x1a4 0x20               # the as-found value for THIS host
```

**Do not build, test or run anything else on this box while a campaign is
running.** The runner's preflight refuses a conflicting *probe*; it cannot see
a compiler. Measured 2026-08-28: a `make all tests` overlapping a Phase-0 block
made the five windows of one cell diverge in length, so the probe collected
12803 samples in one window and 2774 in another, the solo latency rose from 163
to 176 ns, and the per-op figures came out at `p_hit = -77869`. `G_DATA` now
carries a duration match across the five windows and names that failure, but
the cell is still lost.

**Phase 0 — the go/no-go oracle.** Pressure parked or unpaced, all three
counter passes, so the Tx side can be cross-checked against the peer's Rx:

```bash
MAP=log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt
RUN=log/osb_upi_bwlat/$(date -u +%Y%m%d_%H%M%S)_p0
sudo flock -n /tmp/cxl_hw.lock ./bin/osb_upi_bwlat_probe \
  --map-in "$MAP" --cha-x 15 --cha-z 31 \
  --regimes gdir,hitme --dirs off,fwd,rev,bidir --rates parked,unpaced \
  --passes O,Q,C --reps 2 \
  --press-lines-per-reader 65536 --micro-windows 40 --micro-window-us 360 \
  --out-dir "$RUN"
python3 python/experiments/osb_upi_bwlat/reduce_osb_upi_bwlat.py --run "$RUN"
```

**Phase 1 — calibration.** Sweep the **reader count** (`--fwd-reader-cpus` /
`--rev-reader-cpus`, at 4 / 8 / 16 / 24) — this is the axis the previous
campaign skipped, and it is why that campaign could not load the link — plus
`--press-lines-per-reader` and `--micro-window-us`, to find the longest
one-shot window that still ends with `press_exhausted = 0`. Read each
direction's unpaced ceiling out of `raw_data/windows.csv`; those two numbers
become `--ceiling-fwd-mops` / `--ceiling-rev-mops`, which is what the
fractional rungs scale. Re-freeze `--gate-osb-iso` here too, and write
`traffic_class: peer_memory_cold_read` into the calibration JSON — the runner
refuses a calibration without it, because the retired clean-E ceilings are an
order of magnitude lower and would collapse the whole ladder onto one x point.

**Phase 2 — the formal matrix**, one rep per process:

```bash
sudo python3 python/experiments/osb_upi_bwlat/run_osb_upi_bwlat.py \
  --map-in "$MAP" --cha-x 15 \
  --dirs off,fwd,rev,bidir --rates parked,0.10,0.25,0.50,0.75,0.90,unpaced \
  --passes O,Q --reps 7 \
  --ceiling-fwd-mops <phase1> --ceiling-rev-mops <phase1> \
  --out-dir log/osb_upi_bwlat/$(date -u +%Y%m%d_%H%M%S)_formal
python3 python/experiments/osb_upi_bwlat/plot_osb_upi_bwlat.py --run <that dir>
```

`--dry-run` needs neither root nor hardware and prints the matrix, the window
order and every programmed counter — that is what `make check` smokes.

## Known blind spots

1. **`fwd` / `rev` name the REQUEST direction, not one-way link traffic.**
   The 64 B response travels the other way, so the request witness
   (`NON_DATA` at the reader's socket) and the data axis (`ALL_DATA` at the
   target's socket) are **different sockets**, and a caption must say which is
   which. And `TxL_FLITS.ALL_DATA` opens all three flit slots at once: one
   data flit may add 0–3 counts (uncore guide Table 2-230). The column is a
   **raw event rate** — never relabel it flits/s or bytes/s.

2. **The pressure is a peer-memory cold read, and that is one traffic class.**
   How OSB responds to it need not be how it responds to a cache-to-cache
   forward, a writeback storm, or application traffic.

3. **The target socket's iMC is loaded by construction, and the HitMe control
   does NOT subtract it.** `rev` reads node-1 memory, which is the DRAM
   holding the probe's directory. The HitMe arm never reads that directory, so
   S1 iMC queueing lifts `exposed_gdir_ns` on its own, looking exactly like
   backoff. Only `p_osb` separates them. This is a **property of the traffic
   class**, not a bug: to load S1's Tx data path at all the data has to come
   out of S1, and the only sources are S1 DRAM (this) or S1 cache. An
   S1-LLC-resident working set read from S0 would have the direction without
   the confound; it is registered in design spec §10 item 12 and **not
   implemented** — if `rev` returns a positive result the iMC confound cannot
   resolve, that is the next traffic class to try, *not* a looser gate.

4. **Both pressure pools are sieved against CHA X and Z, and the two sieves
   are judged on DIFFERENT SIDES.** `rev`'s node-1 lines are sieved on their
   **home** CHA; `fwd`'s node-0 lines are sieved on the **requester-side (S1)
   proxy** CHA, because a core reading peer memory goes through its own
   socket's hash-selected CHA first. "node 0 and node 1 are physically
   disjoint" does not prevent the second collision — the collision is in the
   hash, not the address. Unsieved, a 16-reader `fwd` stream pushes on the
   order of a hundred million requests per second into CHA X against the
   probe's own half-million; and because that pollution hits `fwd` and not
   `rev`, "fwd is slower" would be true by construction — which is precisely
   hypothesis H1. Two independent `base_cha` calibrations produce the two
   sieves, and both, with both CHA histograms, are in the manifest.

5. **`p_osb` and latency are window aggregates.** Neither can label an
   individual sample "this one broadcast". At an intermediate probability the
   two-mode split is *mixture* evidence, not a per-op correlation, and the
   mode detector requires three things at once — separation, a real minority
   share, and a genuinely EMPTY band between the modes — before it says so.

6. **UPI pressure is not a randomised intervention on OSB.** It also queues
   the snoop and the response. The HitMe control and the
   difference-in-differences weaken that confound; they do not remove it.

7. **The HitMe control changes more than scheduling.** It also removes the
   GDir memory access and may change how the home CHA classifies the request.
   `exposed_gdir_ns` is the difference of two complete paths, not the latency
   of one SRAM-versus-DRAM event.

8. **The two arms have different OSB baselines and must never be compared to
   each other on `p_osb`.** The HitMe construction issues an extra S1-local
   request of its own, so its parked baseline is about 2 per op against GDir's
   1. Backoff is always a fall relative to *that regime's own* parked value.

9. **This is a 2-socket machine.** OSB has one peer to guess at. Nothing here
   extrapolates to the directed-snoop choice a ≥3-socket part has to make.

10. **The measured CHA has bursty ambient traffic from the rest of the
   machine.** An unrelated process touching a line homed on CHA X adds a whole
   transaction to the window. It is why the windows are long, why `rep` is 7,
   and why the reducer takes the **median** and never the mean.

11. **A ceiling that `p_osb` never leaves is a bounded statement.** "No
    backoff was observed on this machine, for this traffic class, up to the
    load actually admitted" — not "OSB never backs off".
