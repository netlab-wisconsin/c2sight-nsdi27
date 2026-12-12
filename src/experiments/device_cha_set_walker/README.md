# device_cha_set_walker — `walker_probe` (M3, the PMON witness)

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Does a CXL.cache request the device issues for a PA land on the CHA the
host's **measured** slice hash (`plat_addr_map`) says it should? The TGEN
walker (`fpga_spec.md` §4.13) makes the device enumerate the affine family
`BASE ⊕ span{K_0…K_{m-1}}` that the host solved for one `(CHA, set)` bucket
(`plat_walk_solve`). M2 (`tests/smoke/tgen_walk_shadow_test`) proved the
hardware reproduces the family address by address without issuing anything;
this probe is the other half: solve a real family on a real 1 GiB window,
shadow-check it again, ISSUE it, and ask every CHA of the socket who saw the
inserts (`TOR_INSERTS.PRQ_NON_IOSF`, WORK−IDLE).

Three rows only (the minimal form the ldir_sf_busy device rows need, ds
2026-08-21 §4.3 step 0 (c)): `g0_calib` (stride-mode read of one known line —
which CHA and which queue a *device* request lights up), `single` (25
addresses of the family) and `full` (all `2^m`). The walker ds §7 rows
`split` / `wrap` / `owned` / `free_set` are **not run** here.

## How to run it

```bash
ps -eo comm= | grep -E 'home_interf_pro|device_bw_lat|tgen|walker_probe|coh_runner'   # must be empty
sudo rdmsr -a 0x1a4 | sort -u                                                        # record as-found (0x20 here)
sudo setpci -s 0000:bd:00.1 COMMAND=0x0146
echo 2 | sudo tee /sys/devices/system/node/node1/hugepages/hugepages-1048576kB/nr_hugepages
sudo bin/walker_probe --bdf 0000:bd:00.1 --node 1 \
     --map-in log/cha_hash_verify/full64_20260822_032209/addr_map.txt \
     --rows g0,single,full --reps 3 \
     --out-dir log/device_cha_set_walker/$(date +%Y%m%d_%H%M%S)_m3 ; sync
sudo rdmsr -a 0x1a4 | sort -u        # must equal as-found
sudo ipmitool sel list | tail -3
```

Verdict: `report.txt` ends with `G0 ok …` and `matrix: N cells, 0 failed a
gate`; exit code 0. `result.csv` is the walker ds §10 schema (31 columns,
pinned by `tests/unit/test_walker_csv_schema.py`); `raw/cell.*.log` has the
family dump, the spot checks and the shadow/issue comparison per cell.

## Known blind spots

1. **The witness sees CHA, not set.** PMON has no per-set counter; "set == Y"
   rests entirely on `plat_addr_set_of()` (a verified bit field), and the
   hardware offers no independent evidence for it.
2. **`ACC` is degenerate on a `full` row.** `2^m` with `m ≥ 8` is a multiple
   of 128, so the digest is identically 0 there and only `cnt == req_counter`
   is judged; the per-address proof is the `shadow_step` phase (32 addresses)
   and the `single` row's 25-address digest.
3. **Only `rd_nc` is issued.** `RD_SHARED` / `RD_OWNED` allocate in the DCOH,
   so a second lap would not reach the CHA; what the witness would then
   under-count is device behaviour, not a walker fault — and it is not
   measured here.
4. **The G0 calibration is one line.** It fixes which queue (`PRQ_NON_IOSF`)
   and confirms the map's CHA for that line; it does not survey other
   windows or other hints.
5. **The map is rebased, not re-measured.** `plat_addr_map_rebase()` moves the
   loaded map onto the run's window through the fitted high table; the
   assumption that the low table is window-invariant is cha_hash_verify's
   result (2026-08-22), re-checked here only by 8 hammered spot checks per
   family.
6. **`split` / `wrap` / `owned` / `free_set` are not run**, so two-port coset
   splitting, pressure-wrap laps and the allocating hints are unverified on
   silicon by this probe.
7. The first `plat_cha_program()` of a run prints one `write_msr … EIO` line
   per absent CHA slice (the documented census in `plat_pmon_cha.c`); they are
   not failures.
