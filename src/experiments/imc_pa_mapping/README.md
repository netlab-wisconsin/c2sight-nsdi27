# `imc_pa_mapping` — which memory controller does a given PA go to?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

This rig can already say which **CHA slice** a physical address homes to
(`plat_addr_cha_of`) and which **set** it lands in (`plat_addr_set_of`). It
could not say which **memory controller** serves it: `bw_imc_read()` sums every
`uncore_imc_*` box of a socket, so a socket aggregate is all there was.

Four questions, in the order the run answers them:

1. Is a PA's `imc_box` **stable** and repeatably decidable on this boot?
2. How do Linux's `uncore_imc_N` compose into a physical `imc_id` / `channel_id`?
3. Are `cha_id` and `imc_id` independent, partly coupled, or **bound 1:1**?
4. Are the four `same/diff CHA × same/diff IMC` address pools **constructible**?

Question 4 is the one downstream work needs: the GDIR/DRAM bw–lat experiments
want to separate the *home CHA* from the *memory-side target*, and that is only
meaningful if `same CHA, diff IMC` addresses exist. If question 3 comes back
"bound 1:1", the four-cell placement matrix is physically unidentifiable and the
run must say so rather than substitute a CHA at a different distance.

The instrument: one candidate line at a time, a classifier drives many DRAM
reads at it and the **per-box `CAS_COUNT.RD` vector** says where they landed.
`purity` (dominant box / total) is the classification confidence.

- Primary classifier — the FPGA issues `RdCurr` at the candidate's PA with
  `target_hdm = 0`. `RdCurr` does not allocate in the DCOH, so read number two
  is not a device-cache hit, and no host core is in the loop.
- Cross-check — a pinned host core runs `clflush; mfence; load`. It confirms the
  **label** only. The two actors take different paths, so their CAS *counts* may
  never be compared.

Every window is WORK minus a matched-wall-time IDLE window, read from the same
per-box handles, so ambient DRAM traffic is subtracted rather than assumed away.

## Historical campaign references

`doc/opened_issues/imc_pa_mapping/README.md`.

Method authority (read it before changing anything here):
`doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md`.
**No measured number may be quoted from the spec or from this file.**

The run freezes a machine-readable mapping artifact — `addr_imc_map.csv`,
`reachability.csv`, `mapping.json` — and those are what downstream experiments
consume. They are valid for **one `mapping_epoch`** only: boot id + SNC mode +
the PA→CHA map they were fitted beside. They do not survive a reboot, a BIOS
change, a DIMM repopulation, or an SNC/cluster-mode change.

## How to run it

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006          # the BAR, or all MMIO is silent

# 1. the signal pilot first: how many classifier ops buy one clean label?
sudo ./bin/imc_pa_map_probe --nodes 1 --windows 1 --pilot-only \
     --out-dir log/imc_pa_mapping/pilot_$(date +%Y%m%d_%H%M%S)

# 2. the full census, with --ops frozen from the pilot.
#    This is the 2026-08-27 invocation; it takes about a minute.
sudo ./bin/imc_pa_map_probe --nodes 0,1 --windows 2 --ops 20000 \
     --reps 5 --cands-per-cha 8 --pool-n 24 \
     --phases ABCD --classifier dev \
     --map-in log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt \
     --out-dir log/imc_pa_mapping/$(date +%Y%m%d_%H%M%S)

# 3. fit the model, validate it on a holdout window, rebuild the tables
python3 python/experiments/imc_pa_mapping/fit_imc_map.py log/imc_pa_mapping/<stamp>
```

`--classifier host` swaps in the host actor everywhere, which is how the census
runs when the FPGA is unavailable. `--no-m2m` drops the M2M cross-check and
therefore **cannot** pass `G_BOX_MAP` — the run then speaks only in `imc_box`.

**Do not hand-pick `--pool-cha-y` without reading `reachability.csv` first.** On
this machine a CHA reaches only half the controllers (results doc §4.3), so a
companion CHA from the wrong half makes the `DS` and `SD` pools unbuildable in
principle. The default picker chooses a `Y` the census shows reaching the
victim's box; an explicit `--pool-cha-y` bypasses that check.

The probe needs root (MMIO via sysfs `resourceN`, `/proc/self/pagemap`,
`/dev/cpu/*/msr`, `mlock`, hugetlb) and it disables the classifier cores'
prefetchers, restoring them on exit and on SIGINT/SIGTERM.

## Known blind spots

- **`imc_box` is a perf PMU target, not a DIMM channel.** The physical
  `imc_id` / `channel_id` columns are empty unless `G_BOX_MAP` passed, and the
  gate's second evidence (the measured M2M pairing) still assumes that
  `uncore_m2m_N` is enumerated in controller order. What is *measured* is the
  pairing and the active-box count; the controller **number** is inherited from
  the kernel's enumeration.
- **One `mapping_epoch`.** See above. A stale artifact is not detectably stale
  from its contents alone — check the epoch string.
- **A stable target is not a static schedule.** The classifier sees which
  controller answers a line's reads. It says nothing about rank, bank or row,
  and nothing about the memory scheduler's policy inside that controller.
- **The device and host actors take different ingress/return paths.** They agree
  on the label by construction of the experiment; they are not expected to agree
  on CAS counts, and a run that compared them would be comparing two traffic
  classes.
- **The GF(2) model covers only the bits the run flipped.** A 1 GiB window pins
  `PA[63:30]`, so the in-run model answers inside its own window and returns
  `unknown` for anything above bit 29. The Python fitter can extend that across
  windows, but only over bits that actually varied — never by extrapolation.
- **Aggregate `bw_imc_*` history cannot be back-filled.** A socket sum does not
  contain the per-box distribution; no earlier run gains a target label from
  this one.
- **If `cha_id` and `imc_id` turn out to be bound 1:1**, `SD` and `DS` are
  unconstructible in principle. The run reports `UNREACHABLE`; it does not
  substitute a different CHA and call it a control.
