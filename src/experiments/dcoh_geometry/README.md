# dcoh_geometry — DCOH host cache geometry: which PA bits pick the bucket, how many ways per bucket

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

The DCOH (the vendor IP's cache for host-memory lines) has a known total
capacity: 4096 lines = 256 KiB. But 4096 = 4 × 1024 = 8 × 512 = 16 × 256, so
capacity alone cannot separate the set count from the way count. The vendor
manual gives a geometry (512 sets × 4 ways × 64 B per slice, `NUM_OF_SLICES` =
2 on this bitstream) but does not say **which PA bits pick the set and which
pick the slice**.

This experiment treats "set selection + slice selection" together as one
mapping `g` from PA bits to a **bucket**, and measures three quantities:

1. **bucket bit set B** — which PA bits change the bucket when flipped alone
   (single-bit flip scan).
2. **rank(g)** — whether any of those bits are XOR-folded onto the same index
   line (pairwise test); `S × slices = 2^rank`.
3. **W** — how many lines one bucket can hold at the same time (the way
   ladder).

**Consistency gate:** `W × 2^rank` must equal 4096. The three quantities have
to mesh; if any one of them is wrong, this gate fails.

Finding the bucket bits needs a bootstrap: a family that is already known to
land inside one bucket, and that family can only be found by measurement.
Two existing bounds from `dcoh_set_assoc` seed it: k = 2 (4 lines sharing one
host SF set, zero PRQ inserts over three rounds) gives **W ≥ 4**; k = 3 (8
lines already missing) together with the vendor's 4-way geometry gives
**W < 8**. Assuming `g` is linear over GF(2) (an affine subspace splits
evenly across buckets), that puts the bootstrap prior at **4 ≤ W < 8**: 8
lines that all miss can only be one bucket (two buckets of 4 would all hit),
and 8 lines that all hit must be at least two buckets (one bucket cannot hold
8). So whether an 8-line family spanned by three PA bits misses or not is the
test for whether those three bits are inside the bucket-bit kernel, with no
prior knowledge of any individual bit required.

**`bitscan` and `pairscan` use 8-line families, not 16** (`F(T*[0..1] ∪ {b})`,
2026-08-25 redesign after smoke #1). The replacement inside the DCOH host
cache is **LRU-like** under this experiment's serialized walker scan: an
8-line one-bucket family and a 16-line one-bucket family both warm at the
same ~853 ns/op (every op misses and evicts), so a 16-line flip family could
not tell "2 buckets × 8" (all hit) from "1 bucket × 16" (all miss) apart —
both looked identical. The 8-line family separates under both replacement
models: LRU gives a hit-vs-thrash step (`e` 0 vs 1), random replacement gives
`e` 0 vs ≈ 0.5. See spec §3.4 and the smoke #1 record in
`doc/opened_issues/dcoh_geometry/README.md`.

## How to run it

```bash
sudo -v && python/experiments/dcoh_geometry/run_geometry.sh --smoke   # calib0 + triple + 3 bits, 1 round, shared+nc
sudo -v && python/experiments/dcoh_geometry/run_geometry.sh           # the whole ds §4 matrix
sudo -v && PHASES="wayscan" TSTAR=29,28,27 KSTAR=29,28,27,26,25,24 \
    python/experiments/dcoh_geometry/run_geometry.sh --phase          # re-run one phase with given inputs
```

`run_geometry.sh` (ds §9 hygiene: the rig lock, the 60 s all-clear window, the
1 GiB hugepage on `--node`) drives `bin/dcoh_geom_probe` **phase-major** (ds
§4): every phase runs all its rounds and hints, then it calls
`analyze_geometry.py --emit` to read what the next phase needs (T* into
`bitscan`; K* and the bucket bits into `ladder` / `pairscan` / `wayscan`).
After a run finishes, read the campaign directory it printed:

```bash
python3 python/experiments/dcoh_geometry/analyze_geometry.py log/dcoh_geometry/geom_<TS> --hint shared
```

`--smoke`'s `--bits 6-8` contains no kernel bit, so with the 8-line family
(2026-08-25) its `bitscan` verdicts are expected to read `bucket` for bits
6-8 (a bucket bit now splits the 8 lines into two 4-line buckets that both
hit, distinguishable from `F(T*)`'s thrash level) — that is normal for a
smoke run, not a bug. The overall campaign verdict still reads `incomplete`,
because `--smoke` only runs `calib0` + `triple` + `bitscan`, not `ladder` /
`pairscan` / `wayscan` (gate G-J); only the `[cell]` acceptance from the
plan's Task 8 is what a smoke run is actually checked against.

## Known blind spots

1. **Bucket bits cannot tell slice bits from set bits apart.** The capacity
   method only sees "the bucket changed". The conclusion has to be worded as
   `S × slices = 2^rank`, W ways per bucket; the "512 sets × 2 slices" split
   comes from the vendor's `NUM_OF_SLICES`, not from anything this experiment
   measures. Never write "the slice bit is PA[x]".
2. **PA[30] and above are never flipped.** A 1 GiB window can only flip
   PA[29:6]. The reasoning in the design spec's §1.2 says the high bits
   cannot **increase** the bucket count, but they can still **participate as
   an XOR term**. Whether PA[30+] participates can only be seen indirectly,
   by changing the window — and changing the window only changes BASE's
   high-order constant, not a bit flip itself. The conclusion has to be
   worded as "within PA[29:6]", never as "the complete hash function".
3. **`e` is a relative quantity.** `t_hit` and `t_thrash` come from the two
   ends of the same run; under random replacement `e` is a fraction, and a
   verdict only holds where `e_ref_thrash` and `e_ref_hit` separate (gate
   G-G). Never compare `e`'s absolute value across runs.
4. **A time-based release.** `bitscan` / `pairscan` are differential designs:
   same line count, same lap length — flipping one bit can only turn a miss
   into a hit, and a time-based release can only turn a hit into a miss, so
   these two phases are immune to it. `wayscan`'s one-lap-one-launch form is
   **not** immune (there is a gap between launches); the N = 1, 2, 4 control
   decides whether that form is usable (gate G-C). The fallback form (the
   `prq` witness) goes back to an open loop, which reopens
   `dcoh_set_assoc`'s request-merging problem — when the two forms disagree
   on W, the SERIALIZE form wins and the disagreement is written down.
5. **`g`'s linearity is an assumption.** The single-bit and pairwise tests
   can only find kernel vectors of weight ≤ 2; a three-bit XOR folded onto
   one index line shows up in the pairwise test as "all three pairs folded"
   and can be identified. Anything stranger — non-linear, or a bucket count
   that is not a power of 2 — only surfaces as gate G-H's `ambiguous` verdict
   (a family whose `t_op` is not close to the nearest of bitscan's two
   measured references, `t(F(T*))` and `t_hit`); this experiment only
   reports `nonlinear`, it does not explain it.
6. **One bitstream, one IP version.** User guide 763328 | 2023.05.15;
   `bitstream_ts`, `walk_id` and `num_of_slices` are the conclusion's
   timestamp.
7. **Only the host-memory cache is measured.** The HDM cache (512 sets × 1
   way per slice) is not covered here; the same probe with `target_hdm = 1`
   could in principle measure it, but that needs its own design spec (see
   design spec §1.3).
8. **Hit detection relies on an order-of-magnitude gap.** `t_hit` is the
   device-internal price, `t_cold` is the price of a CXL round trip, and the
   two differ by an order of magnitude; gate G-C splits them at `t_cold / 2`.
   If the IP ever turns a hit into a round trip too (or a host-LLC hit gets
   compressed down to the device-internal magnitude), this test breaks — but
   the `nc` control still catches it: `nc` never allocates, so its `t_op` is
   always the round-trip's lower bound.
9. **Three BASEs.** Three rounds, three offsets, covering three buckets; if
   `g` differs across buckets (unlikely, but e.g. the way count varying by
   set), the three rounds' W will disagree, gate G-I catches it and marks the
   cell `noisy`, and this experiment does not chase it further.
10. **`pairscan` depends on `bitscan`'s verdict.** `ambiguous` bits do not
    enter `pairscan`; if there are ≥ 2 `ambiguous` bits, rank gets no
    conclusion.
11. **Bootstrapping relies on the prior `4 ≤ W < 8`.** It comes from
    `dcoh_set_assoc`'s k = 2 / k = 3 brackets plus the vendor's 4-way
    geometry (see "What question does this answer" above). `wayscan`
    measures W after the fact; if W falls outside that prior, `triple`'s
    reading has to be reconsidered (at W ≥ 8, 8 lines in one bucket would
    also hit, and `T*` would be picked wrong), and `cap_check` will fail —
    that is handled as the `cap_mismatch` result branch, and no single
    number may be changed in isolation to make it pass.
12. **`t_cold` comes from a single-op task (`TIMES = 1`) and includes the
    TGEN FSM's own start-up cost.** It is only used as the yardstick for
    `miss_raw` and G-C; a slightly longer yardstick makes both gates a bit
    more conservative and does not change the conclusion. Never quote
    `t_cold` as the precise latency of a compulsory miss.
13. **The bitscan/pairscan signal relies on `4 ≤ W < 8` twice.** 8 lines in
    one bucket must miss (`F(T*)`, and any kernel-bit flip of it) and 4 + 4
    must hit (any bucket-bit flip splits it) — both ends of that inequality
    have to hold at once, not just the `triple` bootstrap's `W < 8` half
    (spec §3.4). If `W` turns out to be exactly 4 or below, the "4 lines
    hit" half can still fail (a 4-line family thrashes too), and the
    bucket/kernel split collapses the same way the 16-line design did.
