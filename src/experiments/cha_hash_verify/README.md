# `cha_hash_verify` — does the reverse-engineered PA→CHA hash hold everywhere?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

`plat_addr_cha_of()` (`include/platform/plat_addr_map.h`) predicts which CHA
slice a physical address homes to, from a 24-entry XOR delta table over
PA[29:6] plus one constant, `base_cha`, that belongs to the 1 GiB window the
table was measured in. Every published check of that model — 532/532
compositions, 6565/6565 `cha_sieve` lines, 8/8 `cha_hash_probe` lines — lives
inside one window. This binary asks the three questions that leaves open:

| arm | `--mode` | question |
|---|---|---|
| A1 | `windows` | One hammer per 1 GiB window of installed DRAM, so every window's `base_cha` is a measurement rather than an assumption. The `(win_id, base_cha)` pairs are what `python/experiments/cha_hash_verify/fit_hi_delta.py` fits a GF(2) table to, and whether that fit closes is the answer to "is the hash XOR **above** bit 29 too". |
| A2 | `random` | Predict, then measure, on random lines in random windows on 4 KiB pages — the delta table applied where it was never tested. `base_cha` comes from A1's **measured** value, not the fit, so this tests the low table alone. |
| A3 | `requester` | The same PA hammered from a socket-0 core and from a socket-1 core. The hash is a function a requester applies to a PA to pick a CHA on **its own** socket; whether the two sockets apply the same one decides whether an SF-busy `interC` row can enumerate one pool and use it on both sides. |

`--mode all` runs all three. The device requester arm is `bin/cha_hash_probe
--mode dev` scored by `dev_arm_vs_model.py`; it is not rewritten here.

Design doc: `doc/specs/done/2026-08-22-cha-hash-verify-ds.zh.md`.

## How to run it

Host-only. Needs root (CHA PMU via MSR, `/proc/self/pagemap`, `mlock`) and an
idle machine — localisation works by every other CHA being quiet.

```bash
sudo rdmsr -a 0x1a4                      # RECORD the as-found value first
free -g                                  # --gib-per-node <= MemAvailable/2

sudo flock -n /tmp/cxl_hw.lock ./bin/cha_hash_verify \
    --map log/addr_map/<slice-scan-run>/addr_map.txt \
    --nodes 0,1 --gib-per-node 64 --per-win 64 --pages-per-win 16 \
    --a3-lines 256 --out-dir log/cha_hash_verify/<run>

python3 python/experiments/cha_hash_verify/fit_hi_delta.py \
    --windows log/cha_hash_verify/<run>/csv/windows.csv \
    --out     log/cha_hash_verify/<run>/hi_delta.txt \
    --map-in  log/addr_map/<set-nail-run>/addr_map.txt \
    --map-out log/cha_hash_verify/<run>/addr_map.txt

python3 python/experiments/cha_hash_verify/check_cha_hash_verify.py \
    --run log/cha_hash_verify/<run>
```

The device arm (tier 2, needs the FPGA; `bin/avmm_test` first to confirm the
BAR answers):

```bash
sudo flock -n /tmp/cxl_hw.lock ./bin/cha_hash_probe --mode dev --nlines 32 \
    --node 0 --csv log/cha_hash_verify/dev_arm/dev_n0.csv
python3 python/experiments/cha_hash_verify/dev_arm_vs_model.py \
    --map log/cha_hash_verify/<run>/addr_map.txt \
    --dev-csv log/cha_hash_verify/dev_arm/dev_n0.csv --socket 0 \
    --out log/cha_hash_verify/dev_arm/dev_vs_model_n0.csv
```

Then pass each `dev_vs_model_*.csv` to `check_cha_hash_verify.py --dev-csv` so
H4 is scored instead of skipped.

`--gib-per-node` is the only knob that costs anything: the pages are `mlock`ed
by `plat_buf_alloc()`, one node at a time, freed before the next node starts.

## Known blind spots

1. **Coverage stops at the PA range that has DRAM in it.** ~245 windows here,
   so the high table is identified over roughly PA[37:30] and **nothing above
   it**. `plat_addr_base_cha_of()` returns −1 for a PA that sets an
   unidentified bit; do not read that −1 as "the model is broken", and do not
   patch around it.
2. **The fit's identifiability depends on which windows were covered, not on
   how many lines were hammered.** A window bit that never varies over the
   covered set is unknowable however long the run is; `fit_hi_delta.py` lists
   those bits and `check_cha_hash_verify.py` carries the list into the verdict.
3. **A2 tests the (window, delta-table) COMBINATION, not the delta table on
   its own.** Single-bit flips need a 1 GiB hugepage, which is
   `re_addr_map_probe --mode slice-scan`'s job; this binary never re-measures
   the 24-bit scan. "0 mismatch" here means the model predicts correctly across
   the machine, which is what an enumerator needs — it is not a second
   derivation of the table.
4. **Requester-independence is tested for three requesters only** — an S0
   core, an S1 core, and the device. No IO/DMA requester is tested.
5. **The verdict is for this boot's BIOS configuration.** SNC mode and the
   memory interleave both change the hash. The manifest records the node count
   and the map it tested; a reboot with different settings invalidates the run,
   not just the numbers.
6. **A1 measures one line per window.** Everything a window contributes to the
   fit rests on that single hammer, gated only by the argmax dominance rule and
   3-rep majority. A window whose hammer was wrong would show up as a fit
   residual — which is exactly why the residual, not the fit itself, is the
   result.

7. **node 2 (the device HDM) is a different memory type, not just another
   window.** `--nodes 2` hammers it like DRAM, but whether the DRAM table
   predicts it is the question of
   `doc/specs/done/2026-08-22-cha-hash-hi-mechanism-ds.zh.md`, and the answer lives
   in `doc/closed_issues/cha_hash_hi.md` — do not read a node-2 run of this
   tool without that document's hold-out verdict.
