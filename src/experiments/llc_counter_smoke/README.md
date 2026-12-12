# llc_counter_smoke

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**Which LLC-side CHA counters are alive on this Sapphire Rapids, and what do
they mean here — before any breakdown pass relies on one?**

The latency/breakdown experiments never programmed `LLC_VICTIMS`,
`SF_EVICTION`, `WB_PUSH_MTOI`, `MISC`, `MISC2`, the request-type filter bits of
`LLC_LOOKUP` (DRd / **writes** / flush / RFO / CRd), `LLC_LOOKUP.I`, or the TOR
ISMQ victim opcodes. This box already has three "in the manual, dead on the
machine" events (CHA `0x12`, `HITME_MISS`/`HITME_UPDATE`, `IMC_READS_COUNT`).
So each (event, umask, xtra) gets one row in `verdict.csv`:

- **alive** — ≥ 0.5/op on every load row where it must fire, ≤ 0.1/op where it
  must not, and its addition laws hold;
- **dead** — < 0.01/op on every row and an idle-arm raw count < 100;
- **ambient_only** — < 0.02/op on every row but > 1000 counts in the idle arm;
- **unexplained** — anything else.

Only `alive` counters may enter the breakdown pass tables
(`doc/specs/2026-09-11-llc-breakdown-counters-ds.zh.md` §6).

**This experiment adds no binary.** It drives `bin/bw_run --pmon-group` over 15
load rows × 15 CHA groups: the canaries `src` (3), `src_clean` (4),
`sfb_q_sf_state` (71), and twelve new groups 117–128 appended to
[`../../bandwidth/bw_pmon.c`](../../bandwidth/bw_pmon.c), whose encodings come
from new L0 macros in
[`../../../include/platform/plat_msr.h`](../../../include/platform/plat_msr.h)
(each with its uncore-guide table and page). `bw_run` gained one output key,
`pm_<slot>_idle` (the idle arm's raw count), which the `dead` and
`ambient_only` rules need.

## How to run it

```bash
make bin/bw_run bin/bw_pmon_group_test && ./bin/bw_pmon_group_test
python3 python/experiments/llc_counter_smoke/run_smoke.py --dry-run --bw-dry-run   # no rig
sudo python3 python/experiments/llc_counter_smoke/run_smoke.py                     # tier 1 + repeats
python3 python/experiments/llc_counter_smoke/smoke_read.py log/llc_counter_smoke/<run_id>
```

The runner owns the rig: it takes the box-wide flock, waits for 60 s with no
rig process, reads MSR `0x1a4`, the node 0/1 2 MiB hugepage pools and the
device's PCIe COMMAND, changes them for the run, and restores **the values it
read**. It refuses to start on a leaked `0x2f` or a partial-write byte mask
(`bin/tgen_pw_probe`). Tier 2 (T1/T2) is refused: amendment A9.

## Known blind spots

1. **A verdict is about this machine and this encoding.** `dead` means "this
   SPR reads 0 for this (event, umask, xtra) on these loads", not "SPR has no
   such event".
2. **`LLC_LOOKUP` counts lookups, not lines.** The guide says a request that
   looks up the cache several times increments several times; 1.5/op is a
   request looked up twice, not a bad number.
3. **The sums are socket totals over all 34 CHAs of both sockets.** They cannot
   be compared with the breakdown's single-CHA `calib` columns, and a far-homed
   row can count one lookup on each socket.
4. **A counter with no pre-registered positive row cannot be `alive`** (ds
   §5.4, literally). `llc_wr_m`, `llc_drd_miss`, the MISC2 events and several
   others are in that set; promoting one needs a ds §6 amendment first, never a
   post-hoc reading of the numbers.
5. **WORK − IDLE does not remove a one-off burst** from another process. The
   verdict rules work on a ≈1 vs ≈0 contrast that one burst cannot flip;
   `unexplained` cells are repeated twice and the median is reported.
6. **Only one host core runs.** LLC fill/eviction ratios under many cores
   (e.g. `--share-window`) are outside the smoke; a bandwidth-side use of these
   groups needs its own calibration.
7. **Tier 2 is not run** (A9), so `MISC.WC_ALIASING` and `MISC.RFO_HIT_S` can
   only be judged dead or not; their positives need a load `bw_run` cannot
   express together with a PMON window.
