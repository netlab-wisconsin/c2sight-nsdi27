# `hitme_s1_batch` — A-entry allocation vs lookup pressure on an S1 home CHA

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Fix a host-DRAM physical address whose home is **socket 1**, and fix its home
slice to one **S1 CHA X**. Build a batch of lines into `M@S0` with an
`A(S0)` HitMe entry at that CHA, then drive **one** of the two directions at a
time and ask what happens to the added latency of a *single* S1-local
ownership write:

| pressure action | what the counted window runs | main x axis |
|---|---|---|
| `alloc`  | socket-0 holders write a batch that is `M@S1` | surviving A entries per second |
| `lookup` | socket-1 workers write a batch that is `M@S0` | net `HITME_HIT` per second |

and for two requesters of that timed write:

| name | requester | path |
|---|---|---|
| `IntraC`  | a pinned socket-1 core | S1 core → S1 CHA X → (snoop S0 over UPI) |
| `IntraCD` | the S1-attached CXL device, `WR_OWNED` | device → CXL into S1 → S1 CHA X → (snoop S0) |

`Intra` constrains the **requester and the home** to socket 1. It does **not**
mean there is no cross-socket traffic: the A entry points at a socket-0 owner,
so servicing the probe still snoops S0 and returns data over UPI.

**Why this is not `hitme_bwlat` (v1) relabelled.** v1 ran the two sockets'
writers asynchronously against one shard, so allocation and consumption could
not be varied independently and its x axis was honestly named *turnover*. Here
a barriered batch state machine — `RESET_S1 → ALLOC_S0 → LOOKUP_S1` — runs
exactly one side at a time, and the PMON shutter is open only for the target
phase. v1's S0-home Inter results stand on their own and must not be
re-labelled with this document's vocabulary.

**Why the allocation axis is indirect.** `HITME_UPDATE` is dead on this part
(it reads 0 through millions of guaranteed allocations), so allocation is
counted by its consequence: the entries that survive to be hit in the drain
that immediately follows. Above the capacity knee that number under-counts
allocation, which is why `G_ALLOC_SURVIVAL` gates the ALLOC x axis and rows
that fail it are written with `admitted=0` instead of being fitted.

## How to run it

The rig is a singleton — the FPGA **and** the CHA PMON. `plat_cha_program()`
rewrites all 64 boxes on **both** sockets, so "I'll use another CHA" is not
isolation. Check `ps` first (truncate names to 15 characters — `comm` is 15
bytes, so this binary prints `hitme_s1_batch_`), and check `rdmsr -a 0x1a4`
for a leaked `0x2f`.

```bash
MAP=log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt

# Phase 0 — the go/no-go oracle. Nothing downstream is interpretable until
# both probe paths and the batch oracle pass.
sudo ./bin/hitme_s1_batch_probe --phase 0 --paths IntraC,IntraCD \
     --map-in $MAP --out-dir log/hitme_bwlat_s1_batch/$(date +%Y%m%d_%H%M%S)_p0

# Phase 1 — the d ladder, the rate ceiling and the insertion point.
sudo ./bin/hitme_s1_batch_probe --phase 1 --depth-ladder 4,8,12,16,20,23 \
     --map-in $MAP --out-dir log/hitme_bwlat_s1_batch/<ts>_p1

# Phase 2 — the formal matrix at the frozen d and ceiling.
sudo ./bin/hitme_s1_batch_probe --phase 2 --depth <d_bw> \
     --ceiling-mops <from phase 1> --actions alloc,lookup \
     --paths IntraC,IntraCD --rels same,diff \
     --rates parked,0.25,0.5,0.75,1.0,unpaced --reps 5 \
     --map-in $MAP --out-dir log/hitme_bwlat_s1_batch/<ts>_p2
```

Everything needs root (MSR, `/proc/self/pagemap`, `mlock`) and one free 1 GiB
hugepage on node 1. `IntraCD` additionally needs the BAR armed:
`sudo setpci -s 0000:bd:00.1 COMMAND=0x006`.

Exit status: `0` all gates passed, `2` at least one gate failed (the rows are
still written with `admitted=0`), `1` refused before measuring.

## Known blind spots

1. **Neither action is a HitMe SRAM micro-op.** `alloc` carries a lookup miss,
   a cache-to-cache forward, a snoop, a UPI crossing and an ownership
   acquisition; `lookup` carries a remote snoop/forward and a UPI data return.
   A knee in either curve cannot be attributed to the HitMe tag RAM, the hit
   read-out, or any particular internal port from these curves alone.
2. **The two x axes are not one axis.** `surviving_alloc_mops` and
   `lookup_hit_mops` come from different counters and different transactions.
   The main figure keeps them in separate panels and their Mops/s values may
   never be compared as one "HitMe bandwidth".
3. **`surviving_alloc_mops` under-counts near capacity.** An entry allocated
   and then replaced inside the same phase is invisible to it. It represents
   allocation throughput only inside the high-yield region the gate admits.
4. **A entries only.** Nothing here measures an S-state HitMe entry, and
   nothing licenses the claim that the two share an allocation or lookup port.
5. **`PA[16:6]` × 2048 classes is apparent conflict geometry.** The
   `2048 × 24 = 49,152` line figure is an address-planning upper bound, not a
   measured HitMe capacity, and excluding one `PA[16:6]` value does not prove
   every alias was excluded.
6. **The local snoop filter shares the candidate geometry.** A lookup converts
   the A entry into local state, and the SF's own indexing is a confound this
   experiment does not separate.
7. **Micro-batch, not steady state.** Barriers and phase transients differ from
   a continuous workload. The insertion-point ladder quantifies that
   sensitivity; it does not remove it.
8. **Ownership writes only.** Nothing here extrapolates to reads or to shared
   requests.
9. **The two estimators are different.** `IntraC` is a host TSC bracket around
   one store; `IntraCD` is the traffic generator's own 400 MHz counter. Compare
   each curve against its own matched solo — never one path's absolute latency
   against the other's.
10. **UPI and iMC columns are not instrumented in this build.** `upi_data`,
    `imc_reads` and `imc_writes` are written as `-1` — "not measured", never
    "measured zero". The CHA-side snoop and TOR counters are available through
    `--passes S`.
11. **On the `same` arm the probe's own hit purity cannot be measured under
    load.** A probe hit and a pressure hit at CHA X are the same event to the
    counter, so the A-entry oracle is frozen in Phase 0 with the pressure
    parked and carried forward; the `diff` arm's loaded window is the control
    that shows it survives the load.
