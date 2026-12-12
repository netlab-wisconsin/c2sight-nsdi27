# `python/experiments/hitme_bwlat` — campaign driver and reducer

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

None of its own. It drives `bin/hitme_bwlat_probe` through the three phases the
design spec defines and reduces their `result.csv` into the per-rung table the
figure is drawn from. The question itself is in
[`../../../src/experiments/hitme_bwlat/README.md`](../../../src/experiments/hitme_bwlat/README.md).

## How to run it

```bash
./run_hitme_bwlat.sh              # smoke: the spec's minimal first round
./run_hitme_bwlat.sh full         # the formal matrix
BASE=log/hitme_bwlat/v1_<ts> ./run_hitme_bwlat.sh 2      # re-enter one phase
python3 reduce.py log/hitme_bwlat/v1_<ts>                # reduce only
```

Every knob is `X="${X:-default}"`, so a campaign overrides by environment and
never by editing the script. It takes `log/hitme_bwlat/.rig.lock`, refuses to
start while another probe owns the CHA PMON or the FPGA, refuses a leaked
`0x2f` in MSR `0x1a4`, re-arms the PCIe BAR when a device path is selected, and
**stops at the first phase whose gates are not clean** — each later phase reads
a number the earlier one froze.

## Known blind spots

1. **It does not retry.** A phase that fails prints the resume command and
   stops. Retrying a cell whose gates failed would hide the cause; the rig has a
   history where that mattered.
2. **`reduce.py` never deletes a row.** Rows rejected by a gate stay in
   `result.csv` with `admitted=0`; the reducer excludes them from the curve and
   *reports how many*, which is a different act.
3. **The reducer's purity column comes from `raw/windows.csv`, not
   `result.csv`.** On the same-CHA arm the loaded window's `cha_hit` is probe
   plus pressure and is not a purity figure at all; the solo windows are.
4. **The rate rungs are fractions of a Phase-1 ceiling.** With a stale or
   hand-supplied `CEILING` the rung *labels* become fiction. The data do not:
   the x axis is always the achieved verified hit rate.
