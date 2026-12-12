# `src/tools/` — operational tools

Nothing here produces measurement data. These are the diagnostic and operating
entry points: dump a config-space structure, drive the traffic generator by
hand, run a monitor in the foreground.

Keeping them out of `src/experiments/` is what makes "everything under
`experiments/` is an experiment" a true statement — and therefore what makes
`src/experiments/` a useful place to look.

| binary | what it does | root? | BAR armed? |
|---|---|---|---|
| `cxl_dvsec_dump` | Walk the device's PCIe DVSEC capability list and print each structure. The first thing to run when a device stops answering. | yes | no |
| `pmon_dvsec_dump` | Dump the CXL PMON DVSEC (the device-side performance-monitor capability). | yes | no |
| `clst_monitor` | Foreground CLST monitor: arm the ingress filter, stream coherence beats from the four internal AXI-stream interfaces. One per machine — the counters are static globals. | yes | yes |
| `cha_monitor` | Foreground CHA uncore PMU sampler. Programs the events and prints per-CHA counts. | yes | no |
| `tgen_run` | Drive the traffic generator by hand: one task, chosen hint, chosen address. The manual counterpart of what the experiments automate. | yes | yes |
| `cha_sieve` | Build a group of cache lines that share one CHA slice and one local-SF set with a victim line X, and report `k` — the load of a walk that first evicts X. Produces a pool file for the `sf_evict_ack` experiment, not measurement data. | yes | only with `--holder dev` |
| `run_algo1a` | Run the vendor Algorithm-1a compliance sequence against the CAFU. | yes | yes |

## Before you run any of these

**Arm the BAR.** The PCIe COMMAND register must have Memory-Space and
Bus-Master set, or every MMIO access is silently dropped — reads return 0,
writes vanish, and nothing reports an error:

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006
```

A PCIe reset clears it back to 0, so it re-breaks on its own. `plat_preflight()`
checks it and records the value in the run manifest.

**One owner at a time.** There is one traffic-generator task FSM, one set of
CLST counters, and one uncore-PMON freeze bit — all global state. Two
processes driving the device concurrently have wedged it past every software
recovery path, requiring a physical power cycle. Check that nothing else is
running before you start (`scripts/dev_ready.py` is a read-only health probe
that is safe even when another process owns the device).

**64-bit MMIO only** for traffic-generator and CLST registers. A 32-bit access
to a 4-byte offset produces `byteenable=0xF0` and is dropped without a word.
`include/device/avmm.h` carries the rule next to the accessors.

## `cha_sieve` in more detail

Method authority: `doc/specs/done/2026-08-21-cha-sieve-ds.zh.md`. Results index:
`doc/closed_issues/cha_sieve/README.md`. Read both before reading a pool file.

**What question it answers.** Given one victim line X, can we collect lines that
sit in X's CHA slice *and* X's local-SF set, with hardware evidence for every
membership rather than a hash formula? Per-set pressure is the only way to make
the CXL device a victim — its 4096-line host-memory cache is under one line per
(CHA, set) bucket, so aggregate pressure can never evict it.

**How to run it.**

```bash
# the default pipeline: node 1, one 1 GiB page, device holder, PA[16:6] heuristic
sudo bin/cha_sieve --out-dir log/cha_sieve/$(date +%Y%m%d_%H%M%S)

# host holder instead of the device (no FPGA, no BAR needed)
sudo bin/cha_sieve --holder host --hold-state E --out-dir log/cha_sieve/...

# argument handling only, no root, no FPGA, no allocation
bin/cha_sieve --dry-run --out-dir /tmp/cs
```

It needs a **1 GiB hugetlb page** on `--node` and hard-fails without one — it
does not fall back to 2 MiB, because a 2 MiB page holds 16 lines of the PA[16:6]
family and about one after the CHA hammer. Reserve the page early, before the
machine fragments:

```bash
echo 4 | sudo tee /sys/kernel/mm/hugepages/hugepages-1048576kB/nr_hugepages
```

With `--holder dev` it owns the traffic generator **and** the CLST monitor, both
singletons — check nothing else is driving the device first.

**Known blind spots** (from the design spec §10; do not re-derive them):

1. **It does not know the hash and does not deliver one.** What it delivers is
   "walking these lines in this order evicts X from the SF". Another X, another
   page, or another machine means running it again.
2. **`pool_set` is neither 1-minimal nor the whole set.** How many of the first
   `k` lines are truly congruent and how many are passengers is not separated —
   and under random replacement there is no answer to separate out.
3. **PA[16:6] is a heuristic, not a fact.** It comes from a paper on a different
   SKU. The 2026-08-21 run says it is wrong here: the tool reports that (S4
   FAIL) but it will not go find the right bits by itself.
4. **The hammer reads `TOR_INSERTS.IA`,** i.e. the home CHA of *host* requests.
   That device requests hash the same way is a separate result
   (`cxl_pa_cha_hash.md`), cited here, not re-measured.
5. **A `SnpInv` at the oracle only proves the host's SF believes the device
   holds X** — not that the device still has the data.
6. **The background occupancy of X's set is unknown,** so `k` is not a way
   count. Repeatable `k` (gate S5) says replacement is deterministic, not that
   the set was empty.
7. **SNC state decides 16 vs 32 CHAs per cluster.** The manifest records
   `snc_on`; pool files do not carry across it.
8. **Prefetchers must be off.** Adjacent-line prefetch inserts into the
   neighbouring line's CHA and inflates the hammer's runner-up. `exp_init`
   handles it and records MSR 0x1a4 as `msr_1a4_before_run`.

**`--heur set_hammer` is declared but refuses.** The per-line set classifier is
being written separately; the tool has exactly one call site for it, marked
`TODO(set-hammer)` in `build_candidates()`. It refuses rather than falling back
to PA[16:6], because a pool built by a different rule than its manifest claims
is unreadable.

## What is not here

`dvsec.c` and `pmon_dvsec.c` are libraries, not tools — they live here because
their only callers are the two dump binaries above.

`cha_monitor` is a shim over `src/platform/plat_pmon_sampler.c`, the L0
free-running CHA sampler. That is a different module from
`plat_pmon_cha` on purpose: the sampler runs on its own clock and totals as it
goes, while `plat_pmon_cha` measures a window the caller brackets. Neither
replaces the other.
