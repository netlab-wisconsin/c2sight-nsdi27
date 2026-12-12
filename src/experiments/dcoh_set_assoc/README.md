# dcoh_set_assoc — how many lines of ONE host SF set can the device hold?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

**This directory holds no C code.** The experiment is a mode of
`src/experiments/home_interference/home_interf_probe.c` — `--press-release
assoc` — because it needs exactly the device pressure, walker family, PMON
passes and CSV that `ldir_sf_busy` already built, and one new gate. The
directory exists so that the four sections below sit where CLAUDE.md says an
experiment's README sits.

## What question does this answer?

**Can the CXL device fill one host snoop-filter set?**

Take N host-DRAM lines that share a single SF set of CHA X — same slice, same
`PA[16:6]` — and have the device read them in a loop with an allocating hint
(`RdShared` / `RdOwn`). **How many of them can the DCOH (the vendor IP's
host-memory cache) hold at the same time?** Call that number **N\***.

The host's local SF has **25 ways per set**. So:

- **N\* < 26** — the device *physically cannot* occupy a whole SF set, whatever
  it does. The SF will never pick a device entry as its capacity victim, and
  `ldir_sf_busy`'s `alloc.dev(victim)` cell is not constructible on this
  machine. That is a hardware-structure conclusion, not a failed experiment.
- **N\* ≥ 26** — it can, and `ldir_sf_busy`'s quick-campaign failure needs a
  different explanation.

The vendor documents the geometry as **512 sets × 4 ways × 64 B per slice**,
`NUM_OF_SLICES` = 2 on this build (4096 lines total, which is the capacity the
`dcoh_allocation_rate_and_eviction` knee measured). What the vendor does *not*
document is **which address bits pick the DCOH set and the slice**. If they all
sit inside `PA[16:6]`, one host SF set maps to one DCOH set and N\* = 4.

## How do I run it?

```bash
sudo -v && python/experiments/dcoh_set_assoc/run_assoc.sh --calib   # pick + pin CHA X, build the lists, no cell
sudo -v && python/experiments/dcoh_set_assoc/run_assoc.sh --smoke   # 1 round, k = 0/2/4, RdShared, pass 5
sudo -v && python/experiments/dcoh_set_assoc/run_assoc.sh           # the matrix: k = 0..8 x 2 hints x 3 rounds
python3 python/experiments/dcoh_set_assoc/analyze_assoc.py log/dcoh_set_assoc/assoc_<TS>
```

The runner takes the same two locks every other campaign on this box takes
(`log/gdir_bw_lat/.rig.lock`, plus a 60 s all-clear window) and **waits**. That
is not politeness: `plat_cha_program()` re-programs every CHA box on *both*
sockets and the PMON freeze bit (MSR `0x2ff0`) is package-scoped, so two probes
cannot share the machine by using different CHAs.

One invocation is **one rung**: one `k`, one hint, one round, rungs `0` and `10`
Mop/s, PMON passes 1/4/5. `--arena-lines` and `--arena-band-k 1` are required
under `--press-release assoc`, and `CHA_X` is pinned for the whole campaign —
`auto` would pick a different slice per invocation and the k ladder would stop
being a ladder.

## Known blind spots

1. **N\* belongs to one family, not to "the DCOH".** The measurement fixes a
   CHA, a set (`PA[16:6]`), and a 1 GiB window; the family's other address bits
   are whatever the walker solved. If the DCOH indexes on a bit this family
   pins, another set or another CHA can give a different N\*. Say "for lines
   that share one host SF set, the DCOH holds at most N\*", never "the DCOH is
   N\*-way".
2. **`ins/op` > 0 means "gone before the next lap", not "evicted on capacity".**
   The 10-vs-25 Mop/s control was supposed to separate a capacity limit from a
   time-based release, and on this rig it **cannot**: the device only reaches
   25 Mop/s at k ≤ 3, where a lap (320 ns) is shorter than a DCOH miss
   (~870 ns), so the walker re-asks for a line while its own fill is still
   outstanding and the two requests merge. Request merging and a time-based
   release move `ins/op` the same way. N\* itself is unaffected — it is
   0.0000 vs clearly non-zero at both rates.
2b. **On a `diff` cell the witness is CHA Y, not CHA X.** CHA X is that cell's
   quiet control, and reading it reports every rung as a hit — a quiet control
   and a DCOH that held everything look identical. `analyze_assoc.py` switches
   on `cha_rel`.
3. **The witness is host-side and one-sided.** CHA X's PRQ inserts can see a
   miss; a DCOH *hit* is inferred from the *absence* of a second insert. The
   device-side second witness (port 1 `SERIALIZE` over the same family, p50
   hit vs miss) is not implemented — the ring has no band option yet.
4. **A power-of-two ladder brackets N\*, it does not measure it.** The answer
   is an interval `[2^k, 2^(k+1))`. Only `k_hit = 4` — the interval `[16, 32)`
   — fails to decide the 26-way question; every other outcome does.
5. **Three rate rungs cannot identify a replacement policy.** Whether the
   hit→thrash transition takes one k step (LRU under a cyclic scan) or several
   (random / pseudo-LRU) is recorded and not concluded from.
6. **`NUM_OF_SLICES` is a build parameter.** The conclusion holds for the
   bitstream whose `TIMESTAMP` the manifest records. Changing the slice count
   changes the geometry and can change N\*.
7. **The host probe on this row is scenery.** `sfb_intraC`'s latency columns
   exist only because `dev_ops_per_s` is published on a host-probe row. They
   measure nothing here and must not be quoted.
8. **`assoc` rows share `ldir_sf_busy`'s schema and must never be pooled with
   it.** `press_release` is the discriminator; `extract_sfb.py` must not be
   pointed at `log/dcoh_set_assoc/`.
9. **G7 is weak on a tiny arena.** It hammers `min(N, 256)` sampled lines, so a
   1- or 4-line family gives it 1–4 samples and one unlocalized hammer drops
   purity to 0.50 — that measures the hammer's argmax noise, not the list. At
   those rungs the aim is really established by `plat_walk_verify()` over the
   whole affine subspace plus G-B's per-set histogram; treat G7 there as a
   warning and let the analyzer drop the row (it happened once in the
   2026-08-24 campaign).
