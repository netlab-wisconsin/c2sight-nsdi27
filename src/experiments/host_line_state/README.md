# host_line_state — what coherence state is the host line ACTUALLY in?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## 1. What question does this answer?

Every corner in this project starts by **constructing** a coherence state.
The construction is the part that has been wrong most often.
A device-built "S" that was really E once cost a whole matrix re-run.

These probes are the **discriminators**.
Each builds a state one way, then measures something that only one state can produce.
They do not measure protocol cost; they answer "did the build land where I think it landed?".

`partial_write_postread_probe` tests the first host read after NC/NCP/NCF/NCPF,
without an intervening flush. It pairs a latency phase with a fresh PMON read
phase, on local DRAM with M/I starts and WARM/COLD controls. Method and results:
postread design,
postread results.
Run under the shared rig lock with `sudo bin/partial_write_postread_probe
--rounds 16 --out-dir log/partial_write_postread/<run>/r1`; `--dry-run` is available.
Its small 4 KiB working set and software completion delay constrain the result:
it measures observable residency, not transient-buffer lifetime or persistence.

| probe | builds | discriminator |
|---|---|---|
| `host_s_evict_probe.c` | a clean line, then an L2-sized thrash on the holder core | post-thrash read latency vs a `clflush`+read reference — did the clean victim **leave the socket**, or fall into the 60 MiB LLC? |
| `host_s_build_state_probe.c` | nine builds of "host-S": device-assisted (`RdShared` + device flush), device-free two-core, and the group-C `RdCurr` / `RdOwn` variants | two axes. A keeper **STORE** separates E (silent local upgrade) from shared-class. Within shared-class, an other-socket **READ** separates F (forwards clean) from plain S (home snoop). |
| `host_s_sharer_evict_probe.c` | two sharers of one line, then drops exactly one copy by a silent >LLC eviction (never `clflush` — that is a global broadcast and would drop both) | the same STORE/READ pair on the **survivor**, plus a LOCAL read sanity gate and a DROP check on the evicted core. Answers whether the last remaining sharer is promoted to E, and whether that depends on same-socket vs cross-socket. |
| `host_m_final_state_probe.c` | a host **M** holder, then a device `RdCurr` / `RdShared` / `RdOwn` over the same line | three axes: re-STORE (M/E silent vs S upgrade vs I reclaim), re-READ (copy retained vs lost), and CLFLUSH (a dirty flush exposes the DRAM write, ~+50 ns, so it separates "still dirty" from "writeback already happened"). |

## 3. How to run it

All four need **root** (mlock, `/proc/self/pagemap`, `/dev/cpu/N/msr`).
"BAR" below means the PCIe COMMAND register must have Memory-Space + Bus-Master set
(`sudo setpci -s 0000:bd:00.1 COMMAND=0x006`), or every MMIO access is silently dropped.

| binary | root | BAR | command, with the flags that matter in practice |
|---|---|---|---|
| `host_s_evict_probe` | yes | no | `sudo bin/host_s_evict_probe --node 0 --cpu 0 --other-cpu 32 --thrash-mb 4 --lines 64`. `--cpu` and `--other-cpu` must be on **different sockets** (the defaults 0 / 32 are). Also takes `--out-dir DIR` (writes `manifest.json` + `result.csv` + `report.txt`) and `--dry-run` (prints the plan, touches no hardware). |
| `host_s_build_state_probe` | yes | **yes, always** | `sudo bin/host_s_build_state_probe --home-node 0 --keeper-cpu 32 --thrash-mb 96 --reps 12`. `--keeper-cpu 32` models `S0.S1_S`, `--keeper-cpu 0` models `S0.S0_S`. `--cosharer-cpu` must be a **different core on the keeper's socket** (defaults to keeper+2). `--thrash-mb` must exceed the 60 MiB per-socket LLC. |
| `host_s_sharer_evict_probe` | yes | only with `--build device` | cross-socket: `sudo bin/host_s_sharer_evict_probe --f-cpu 0 --s-cpu 32`; same-socket: `--f-cpu 32 --s-cpu 33`; device control: `--build device --keeper-cpu 32`. `--evict f\|s` picks which copy is dropped. `--gated` adds the stdin FIRE handshake that `python/sr_probe/sharer_evict_run.py` uses to wrap the READ window in CHA PMON. `--thrash-mb` must exceed the LLC. |
| `host_m_final_state_probe` | yes | **yes, always** | `sudo bin/host_m_final_state_probe --home-node 0 --holder-cpu 4 --reps 12`. `--home-node` × `--holder-cpu` selects the corner (`0`/`4` = `S0.S0_M`, `0`/`36` = `S0.S1_M`, …). `--hdm` discovers the CPU-less HDM node **and** sets `target_hdm=1` on every device op — that bit is mandatory for an HDM PA, and getting it wrong wedges the DCOH until a power cycle. |

The FPGA is a singleton: one TGEN task FSM, one set of CLST counters, one uncore-PMON
freeze bit. Check `ps` for another user before running anything with BAR access.

## 4. Known blind spots

**`llc_f` is a dead counter on this part.**
F folds into `llc_s`, so a PMON read-out can never show you an F line directly.
The state has to be inferred behaviourally, which is what these probes do.

**A WRITE cannot tell F from S; a READ can.**
A store from an F holder and a store from a plain-S holder both cost ~149 ns —
both must round-trip the home for ownership, so the write axis collapses them.
A read from the other socket separates them cleanly: F forwards clean at ~119 ns,
plain S makes the home snoop and costs ~155 ns.
Using the write axis alone reads an F line as S.
That is why every verdict here runs **both** axes and only uses the write axis to
split E from shared-class.

**`--s-construct device` never yields plain S.**
The device-assisted build leaves E, F, or S depending on the corner — the deciding
axis is keeper-socket vs *device*-socket, not keeper vs home.
`two_core` (keeper + a second core on the same socket, both kept) is the device-free
default and is the only construction verified to be genuine S.

**Un-ramped cores lie twice.**
The `rdtscp` bracket is a fixed ~89 **core** cycles against an invariant TSC, so the
same bracket reads 22 ns at turbo, 44 ns at base and 113 ns at 0.8 GHz.
Worse, a downclocked *holder* answers a cross-core snoop at DRAM class, so the error
shows up in a **different** thread's number and looks like a coherence finding.
Every core that holds a copy or answers a snoop now gets one `plat_cpu_pin_and_ramp()`
before any measurement, and each probe prints the achieved floor on stderr.
A floor above ~26 ns means distrust the run, not publish it.

**These probes do not pin cpufreq, except `host_s_evict_probe`.**
`plat_cpu_freq_pin()` mutates system-wide governor limits and carries a restore
obligation; only `host_s_evict_probe` has the `exp_finish()` epilogue that guarantees
the restore, so only it takes the pin.
The other three rely on the P-state ramp alone, which the PCU may refuse under an
unfriendly governor.
If a floor reads 44 ns, pin `scaling_min_freq` by hand before blaming the protocol.

**Un-migrated buffer allocation in `host_m_final_state_probe`.**
Its test page comes from `hdm_alloc()` under `--hdm` and from `numa_alloc_onnode()`
otherwise, which `plat_buf_alloc()` cannot express in one call, so that probe still
open-codes the `madvise` + `mlock` + `virt_to_phys` sequence.
It therefore does **not** get plat_mem's per-page NUMA-placement check: a page that
silently landed on the wrong node stays undetected there.
The other three probes were migrated and do get that check.

**Percentile convention changed by at most one rank.**
The reported median is unchanged — `plat_stats`' nearest-rank rule reproduces the old
`sorted[n/2]` exactly. The p25/p75 whiskers use `floor(q*(n-1)+0.5)` where the old code
used `floor(q*n)`, so a whisker can move by one sample position.
That is a sub-sample shift, not a methodology change, but do not diff a new p25/p75
against an old one and call the difference a result.
