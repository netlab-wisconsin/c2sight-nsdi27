# hdm_coherence — coherence on device-attached memory

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## 1. What question does this answer?

Coherence rules on **HDM** (the device-attached memory, NUMA node 2) differ
from host-attached memory: the home is the device, the host tracks its own
copies, and data does not always cross the link at all.
The four probes here answered the numbered open questions (OQ1/OQ3/OQ4) left
by the coherence-matrix report. All three questions are **closed**.

| binary | OQ | question | answer |
|---|---|---|---|
| `hdm_owner_probe` | OQ1 | After a host cacheable load of a device-Modified HDM line, does the host end up with an ownership-capable copy? | Watches CLST for a host-sourced `IP S->I` beat on the follow-up store. |
| `hdm_owner_store_timing` | OQ1 | Timing companion: a store that must SnpInv a device sharer costs hundreds of ns; a local E→M upgrade is single-digit ns. | The store-latency discriminator for the same question. |
| `hdm_xsocket_snoop` | OQ3 | When two host sockets fight over an HDM line, is the cross-socket snoop **directed** (fine host tracking) or **broadcast**? | Origin of the "oq3" CHA-PMON methodology — see below. |
| `hdm_pingpong_perf` | OQ4 | Saturated bandwidth + per-handoff latency of host↔host HDM ping-pong vs DRAM controls. | **No HDM penalty for the cache-hot path** — the handoff resolves inside the host, peaking in the high-80 GiB/s range, with zero device-visible beats. |

**`hdm_xsocket_snoop` is the repo's reference CHA-PMON methodology.** 4 passes
× 4 counters = 16 figures, per-CHA WORK−IDLE net, PMON frozen during seeding,
reported as `mean[min,max]`. Copy this shape for any new CHA-PMON experiment;
`cacheline_state_latency` already reuses it.

## 3. How to run it

All four need **root** (MMIO via sysfs, `/dev/cpu/*/msr`, pagemap).

| binary | BAR armed? | driver |
|---|---|---|
| `hdm_owner_probe` | yes (drives the traffic generator) | run directly |
| `hdm_owner_store_timing` | yes | run directly |
| `hdm_xsocket_snoop` | **no** — pure host side: HDM NUMA node + MSR, no TGEN | run directly |
| `hdm_pingpong_perf` | yes, for the CLST device-visibility control arm | [`python/experiments/hdm_coherence/hdm_pingpong_sweep.py`](../../../python/experiments/hdm_coherence/hdm_pingpong_sweep.py) — `--mode bw` (thread-pair saturation ladder) and `--mode lat` (randomized ping-pong latency) |

`hdm_pingpong_bw_ladder.py` in the same directory is the older ladder driver
and still a live dependency (`hdm_pingpong_sweep.py` imports `reduce_point`,
`find_plateau`, `chown_to_sudo_user` from it).

History: these files were renamed on 2026-06-11 from the original
`oq1_*`/`oq3_*`/`oq4_*` names. Old run artifacts under `log/`, `saved_log/`
and `results/` keep the old names (e.g. `log/oq3_xsocket_20260603_050846/`).

## 4. Known blind spots

- **The HDM monitor sees only the DRAM side**: read/write address, `wstrb`,
  timestamp. It cannot see the requester, the coherence intent, or any
  device-cache hit that never reaches DRAM.
- **The DCOH accesses HDM DRAM at 128 B granularity** (every other 64 B line),
  so N sequential line-operations produce about N/2 DRAM operations. Do not
  read a per-op DRAM count of ~0.5 as "half the ops skipped memory".
- **There is no in-HDM directory.** The per-line state is the device's Meta0,
  on-chip in the hard DCOH IP, and **unobservable in Host Bias** — which is the
  only bias this build has (the traffic generator ties `aruser[4]=0`).
- **A device HDM read is `MemRdFwd`**: the host resolves coherence and replies
  with no data; the device reads its own media. Results are therefore
  holder-independent, and "no CXL.cache data transfer" is normal, not a bug.
- **CLST is a state-change notification port**, silent on events that change no
  device state, and its ring drops about half of all beats (errata p45) — use
  the beat census, never the raw counter.
- **`hdm_pingpong_perf`'s historical numbers deserve one re-verification.**
  It pins one core per worker thread, and the old `freqpin` table held only
  two entries — every pin past index 1 was silently dropped, leaving those
  workers un-pinned. The migration to `plat_cpu_pin_and_ramp()` fixes that,
  so compare one fresh run against the high-80 GiB/s anchor in
  `hdm_pingpong_bandwidth_latency.md`
  before mixing old and new curves.
