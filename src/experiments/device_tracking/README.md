# device_tracking — how the host tracks a CXL device's cached lines

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## 1. What question does this answer?

A CXL device caches lines of **host** memory over CXL.cache.
The host must record that somewhere, or it could never snoop the device back.

Where is that record kept?
There are three candidate answers:

1. the **home socket's in-memory directory** — tracking bits stored in DRAM ECC, so an update is a DRAM write;
2. the **device socket's CHA snoop filter (SF)** — an on-die structure that registers the device as one more local caching agent;
3. **both**, on different sockets.

Every probe here is one discriminator for that question.
The T-numbers are the test log in `s_r_insights.md` §5.

| tool | test | what it discriminates |
|------|------|------------------------|
| `sf_dir_fingerprint.c` | T4 | iMC CAS **write** fingerprint. A directory update lands in DRAM ECC, so a read-only stream shows `WR ~= RD`; an on-die SF writes no DRAM, so `WR ~= 0`. |
| `stale_bit_probe.c` | T1 / T2 | Device takes a line S, then loses it — by device-cache capacity eviction (T1) or by host cache pressure (T2). A later LS host read shows whether the host's record was cleared or went stale. |
| `t3_snoop_source.c` | T3 | Per-socket CHA **SF-hit vs directory-lookup** on the forced-snoop corners. Locates the structure by socket: it is LS's CHA SF. |
| `sf_flush_target_probe.c` | T6 / T6b | Host `CLFLUSH` of a line under six holder sets. **Targeted** tracking predicts h2d>0 only when the device holds; **broadcast** predicts the same fan-out in every case. |
| `cha_hash_probe.c` | T7 | Per-CHA (not socket-summed) readout. Is the PA→CHA hash the same for device requests and device-tracking snoops as for host cores? Result: yes, 16/16, and S0 and S1 share one hash. |

Answer in one line: **both structures are real, and they sit on different sockets** — the home's in-memory directory plus the device socket's CHA snoop filter, the latter being what forces the device snoop on any LS-mediated access.

## Historical campaign references

- `doc/opened_issues/s_r_insights.md` — the primary write-up: hypotheses H1/H1.1/H1.2/H2/H3, the latency matrix, and the T0–T7 test log. Every probe here is cited from it.
- `doc/closed_issues/cxl_pa_cha_hash.md` — T7's own write-up (`cha_hash_probe`). Closed: the hash is identical for device and host.
- `doc/closed_issues/host_s_read_home_asymmetry.md` — reuses `sf_dir_fingerprint` as a T4 cross-check and `cha_hash_probe`'s freeze-shutter technique.
- `doc/closed_issues/device_hdm_directory.md` — cites `cha_hash_probe`'s M3 single-op shutter method as the rigorous shape for a follow-up.

## 3. How to run it

All five need **root**: MSR (`/dev/cpu/N/msr`), `/proc/self/pagemap`, `mlock`, and BAR MMIO through sysfs `resourceN`.
Arm the BAR first, or every MMIO silently fails: `sudo setpci -s 0000:bd:00.1 COMMAND=0x006`.
Clear a leftover global PMON freeze before any run that reads counters: `sudo wrmsr -p 0 0x2ff0 0; sudo wrmsr -p 32 0x2ff0 0`.

| binary | command | BAR armed? | driver |
|--------|---------|-----------|--------|
| `sf_dir_fingerprint` | `sudo bin/sf_dir_fingerprint [BDF] --mode devread --hint shared [--pages N] [--node 0] [--pin-cpu 40]` | yes for `--mode devread`/`seedread`; no for `idle`/`hostread` | [`python/experiments/device_tracking/sf_dir_fingerprint.py`](../../../python/experiments/device_tracking/sf_dir_fingerprint.py) — **stdin FIRE gate**, brackets the window with iMC CAS perf events |
| `stale_bit_probe` | `sudo bin/stale_bit_probe [BDF] [--ntest T] [--scratch-lines N] [--node 0] [--s1-cpu 40]` | yes | none; run it directly |
| `t3_snoop_source` | `sudo bin/t3_snoop_source [BDF] --corner cxl_s --read-cpu 40 [--pages 16] [--rounds 64]` | yes for `--corner cxl_s`; no for `baseline` | [`python/experiments/device_tracking/t3_snoop_source.py`](../../../python/experiments/device_tracking/t3_snoop_source.py) — **stdin FIRE gate**, per-round `SEEDED`/`READROUND` handshake gating CHA perf |
| `sf_flush_target_probe` | `sudo bin/sf_flush_target_probe [BDF] [--ntest N] [--lines 32] [--flush-cpu 40] [--holder-s0 2] [--holder-s1 34] [--cases dev,s0]` | yes | none |
| `cha_hash_probe` | `sudo bin/cha_hash_probe [BDF] [--mode host\|dev\|sf\|all] [--nlines 8] [--cpu-s0 1] [--cpu-s1 auto] [--k 20000] [--csv P]` | yes, except `--mode host` (no FPGA needed — it is the known-answer test) | not driven by a wrapper; the CSV is analysed after the fact by [`python/experiments/device_tracking/cha_hash_analyze.py`](../../../python/experiments/device_tracking/cha_hash_analyze.py) |

For the original T6 comparison, pass `--cases none,dev --lines 1 --node 0
--flush-cpu 1 --ntest 8` to `sf_flush_target_probe`. Compare `h2d` across
the two cases and check `dev_inval` on the device-held line. This version
requires CHA PMON access and writes one row per case and round.

Only `sf_dir_fingerprint` and `t3_snoop_source` use the stdin FIRE gate (`plat_cli_wait_stdin`).
They print a token, flush, and block until the wrapper has armed perf and writes a line back.
Their stdout format is a machine-readable surface the wrappers regex-parse — treat it as a contract.

## 4. Known blind spots

**Instruments.**

- The **CLST ring drops about half of all beats** (IP errata p45). Use the beat census in the `.clst` log, never the raw counter, and never assume both halves of a same-address pair survived. `sf_flush_target_probe` and `stale_bit_probe` read `clst_mon_snoops()` as a *presence* signal (>0 vs 0), which survives the drop; a per-beat count from it does not.
- **CLST is a state-change notification port, not a wire tap.** It is silent on events that change no device state — `RdCurr`, an S→S clean hit — and on `I->I` beats while the noise filter is on.
- **`SF_EVICTION` (CHA event 0x3D) measures the LOCAL per-CHA snoop filter, not the Remote SF in the home agent.** T2's back-invalidation question is about a different structure than that counter reports, so a flat 0x3D is not evidence either way. `LLC_VICTIMS` cannot discriminate them either.
- `SNOOP_RESP` (0x5C / 0x5D) is read here with the full `0xFF` umask. The narrow mask is **0x3C, not 0x1C** — every run before 2026-07-24 that used 0x1C undercounts M-holder responses.
- **One process on the device at a time.** The TGEN task FSM, the CLST counters and the PMON freeze bit are all singletons. Two tools on the same BDF wedged the device past every software reset on 2026-08-08; only a power cycle recovered it.

**Left un-migrated, on purpose.**

- `stale_bit_probe`'s **`--host-thrash-mb` buffer is still a bare `numa_alloc_onnode` + `memset`** (R3 not applied). It has no `madvise`, no `mlock`, and no physical address is ever taken from it, so it does not do the root-requiring dance `plat_buf_alloc` replaces, and its page size is not an experiment variable. Migrating it would have added a hard failure mode for no gain. The scratch buffer next to it *was* migrated (`PLAT_PAGE_4K`).
- `sf_flush_target_probe` and `cha_hash_probe` allocate their test page through `coh_alloc`, not a bespoke block, so R3 does not apply to them.
- `cha_hash_probe` **keeps its own pair of MSR fds for the freeze shutter**, instead of `plat_cha_shutter()`. Two reasons, both load-bearing: the M3 method must freeze *one* socket at a time, and the freeze write must run on the same cpu as the store, or the `smp_call_function` IPI ping-pongs shared cachelines once per round and swamps a 1-snoop/round signal. That is what `--cpu-s0` / `--cpu-s1` select. Everything else in that file (program / snapshot / delta) is `plat_pmon_cha`.

**Numbers that moved in this migration.** Re-check any of these against the run directories cited in `s_r_insights.md` before comparing old and new output.

- Every core that is timed, holds a line, or answers a snoop now goes through `plat_cpu_pin_and_ramp()`. The old `sr_warmup_op_cpu()` spun 1 ms; the PCU grants the top P-state only after about 2.5 s of sustained load, so it never ramped anything. Latencies from `stale_bit_probe` (`S1_read`), `t3_snoop_source` (`median_ns`) and `sf_flush_target_probe` (`flush_ns`) should now be **lower and less bimodal**. Each of those tools prints a `[warn] ... bracket floor` line on stderr when the core did not reach turbo class (26 ns); a run with those warnings is not publishable.
- `sf_flush_target_probe`'s medians use the repo's one percentile definition (nearest rank). For an **even** number of samples it now reports `v[n/2]` instead of the midpoint of `v[n/2-1]` and `v[n/2]`. The defaults are even (`--ntest 6`, `--lines 32`), so `flush_ns_med` and the summary table will differ slightly from pre-refactor output.
- `t3_snoop_source`'s `median_ns` and `p25_ns` are **bit-identical** to before; `p75_ns` moves down by exactly one rank (old `3n/4`, new nearest-rank `floor(0.75(n-1)+0.5)`), which for the default 65536 samples is index 49152 → 49151.
- CHA counter deltas are now masked to 48 bits and clamped at 0 by `plat_cha_delta()`. This only changes a figure that was already garbage: a read-back with bit-55 junk used to produce a ~10^16 delta. `cha_hash_probe`'s test-minus-control residual is still allowed to go negative (it is a difference of two deltas, not a counter difference).
- `plat_buf_alloc()` **fails hard** where the old code continued: a page landing on the wrong NUMA node, or an `mlock` that the memlock limit refuses, now aborts the run. `t3_snoop_source` previously ignored its `mlock` return entirely.

**Limits the migration did not fix.**

- `sf_flush_target_probe`'s "holders" are the **same single thread migrating** between cores. Once it leaves, that core idles and drops a P-state, so ramping it cannot keep its snoop response fast at flush time. A real fix needs dedicated pinned holder threads that stay alive for the whole burst, the way `bw_run`'s holders do.
- In `cha_hash_probe`, `plat_cha_snap()` reads through fds on the first cpu of each package, so each snapshot costs one IPI per counter read. That is harmless — snapshots are taken with the counters frozen, outside every measured window — but it makes a run slightly slower than before.
