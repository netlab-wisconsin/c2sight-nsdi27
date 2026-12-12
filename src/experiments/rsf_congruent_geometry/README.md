# `rsf_congruent_geometry` — is the host Remote SF sliced per CHA and indexed by set?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

There is **no `.c` here.** The mode lives in
[`src/re/re_rsf_probe.c`](../../re/re_rsf_probe.c) as `--ways-geometry`,
because it reuses that probe's saturating reset, victim scan, runs test and
CSV plumbing verbatim; the only new code is the L2 enumerator
[`src/coherence/congruent_pool.c`](../../coherence/congruent_pool.c) and its
unit test [`tests/unit/congruent_pool_test.c`](../../../tests/unit/congruent_pool_test.c).

## What question does this answer

What is the **geometry** of the host Remote Snoop Filter (RSF — the structure
in the home socket's HA that records which lines of its memory a *remote*
socket holds)? Three sub-questions:

| # | question | one-line criterion |
|---|---|---|
| Q1 | Is the RSF **sliced per CHA** — does a line's entry live only in its home CHA? | fill lines on a **different** CHA put no pressure on the victim (the curve is flat) |
| Q2 | Inside a slice, is it **indexed by set**, on the same PA[16:6] the local SF uses? | fill lines on the **same CHA and same set** kill the victim with far fewer than N/32 lines |
| Q3 | If there are sets, how many ways `w` per set? | the ratio of the fitted `N_eff` between classes |

The previous round
(`rsf_apparent_ways_revisit.md`)
proved RSF eviction is **probabilistic** — `p = 1 - e^(-K/N)`, independent per
rep — so no eviction-set shrink can ever recover the associativity: that
formula depends only on the product `sets x ways`. This experiment splits the
product a different way. It does not shrink anything. It changes **which**
lines the K are, using the measured PA→CHA hash and set index, and reads the
capacity each class can compete for. If the RSF is per-(slice, set), a
congruent fill collapses the effective capacity from `N ~ 2e5` to `w` — three
to four orders of magnitude, which needs no cliff to see.

## Historical campaign references

`doc/closed_issues/rsf_congruent_geometry/README.md`.

Prerequisite, already settled:
`doc/closed_issues/cha_hash_hi.md`
— `hi_delta[38] = 15` is measured, so `plat_addr_cha_of()` answers for HDM
addresses. Without it every HDM line returns −1 and the enumerator refuses.

## How to run it

The whole campaign, Steps 1–8 of the spec's section 4.3:

```bash
sudo bash python/experiments/rsf_congruent_geometry/run_rsf_geom.sh          # steps 1-7
sudo bash python/experiments/rsf_congruent_geometry/run_rsf_geom.sh --stage2 # + the per-bit scan
sudo bash python/experiments/rsf_congruent_geometry/run_rsf_geom.sh --dry-run
```

It preflights the address map, the hugepage pools, MSR `0x1a4` and the "is
another experiment alive" check; it holds `flock /tmp/cxl_hw.lock`; and on exit
it clears the uncore PMON freeze on both sockets and re-reads `0x1a4`.

**The 1 GiB hugepages are mandatory and have no fallback.** A 2 MiB fill pool
does not hold enough same-(CHA, set) lines for the CS ladder, so
`plat_buf_alloc` failing is a stop, not a downgrade:

```bash
echo 2   | sudo tee /sys/devices/system/node/node2/hugepages/hugepages-1048576kB/nr_hugepages
echo 128 | sudo tee /sys/devices/system/node/node2/hugepages/hugepages-2048kB/nr_hugepages
# and the same on node 1 for the dram_remote twin
```

One arm by hand:

```bash
sudo bin/re_rsf_probe --ways-geometry --rsf-reset saturate --bi-pmon \
  --geom-map log/cha_hash_verify/hdm_20260822_063050/addr_map.txt \
  --arm hdm_remote --victim-node 2 --fill-node 2 --victim-cpu 4 --fill-cpu 5 \
  --geom-classes U,nC,C,S,CS,nC_S --geom-victims 2 --geom-cs-passes 2 \
  --stability-reps 100 --geom-cs-reps 200 \
  --out-dir log/rsf_congruent_geometry/hdm_remote_$(date +%Y%m%d_%H%M%S)
```

Then:

```bash
python3 python/experiments/rsf_congruent_geometry/analyze_rsf_geom.py \
        log/rsf_congruent_geometry/<run dirs...> --out log/rsf_congruent_geometry/analysis_<ts>
python3 python/experiments/rsf_congruent_geometry/analyze_rsf_geom.py --selftest
```

Three arms, and the twins are not optional:

| arm | victim memory | victim cpu | RSF in the path? | what it answers |
|---|---|---|---|---|
| `hdm_remote` | node 2 (HDM) | 4 (socket 0) | **yes** | the result |
| `dram_remote` | node 1 (DRAM) | 4 (socket 0) | no | where the LOCAL SF's signature sits on the K axis |
| `hdm_local` | node 2 (HDM) | 45 (socket 1) | no | does the HDM path itself have a class effect |

## Known blind spots

1. **The set index has not been re-measured for the RSF.** `PA[16:6]` was
   nailed on the **local** SF (and, by `cha_hash_hi`'s H-set arm, for HDM lines
   in the socket-1 local SF). This experiment *assumes* the RSF's home CHA uses
   the same set bits — which is exactly what Q2 asks, so it is not circular;
   but if the verdict comes back `set_index_other_bits`, the other bits can
   only be found by the stage-2 `CS_flip<b>` scan, and that scan covers 15
   chosen bits of 6..29, not all of them.

2. **The CS class can only be read while K < the local SF's ~25 ways.** The
   victim is held by a socket-0 core, so socket 0's own local SF tracks it in
   the same `(cha, PA[16:6])` set the CS fill hammers, and its entries survive a
   silent L2 eviction. Above ~25 congruent lines the victim dies of LOCAL SF
   pressure, not RSF pressure. A geometry with `w_RSF >= 25` is therefore
   **invisible here**: the verdict becomes `masked_by_local_sf`, and only
   `nslice_eff` and `N_eff(S)` are results — `w` is not. The `dram_remote`
   twin's CS cliff is the top of that window and is reported with every `w`.

3. **Random replacement gives `sets x ways`, never `ways`.** Inherited from the
   previous round: `p = 1 - e^(-K/(m*w))` depends only on the product. This
   experiment exposes `w` by driving `m` from 65536 down to 1 with the class
   choice — but each class's `m` is the ENUMERATOR's assumption, so `w` is no
   more trustworthy than the set index is.

4. **Inside the HDM window, PA bits 35–37 are always 0 and bit 38 always 1.**
   Their `hi_delta` cannot be separated from HDM data alone; they are
   identified only jointly with the DRAM windows. Bits 30–34 do vary inside
   HDM and were checked independently.

5. **A downclocked victim can fake ways.** `set-nail` once saw a victim gain
   "15 ways" because its hot rail drifted from 32 ns to 60 ns. `g_freq`
   brackets each class with a **ramped** hot-rail calibration for exactly this
   reason — an unramped one on this rig reads 23 ns and 114 ns back to back,
   which is the governor, not the geometry. The gate cannot see *inside* a
   class: if a K-ascending curve is not monotone, suspect frequency before
   geometry.

6. **The reset pool itself contains congruent lines.** 96 MiB holds about
   `96 MiB / 64 B / 65536 ~ 24` lines congruent with the victim, and they enter
   the RSF *before* it. That is part of the saturated background by design, not
   a bug — but it means the CS class's K = 0 point is already "the set is full
   and the victim went in last", so a deterministic-replacement cliff would sit
   at `w`, not `w + 1`.

7. **Neither twin is a complete control.** `dram_remote` swaps the memory, and
   with it swaps home tracking from the RSF to the in-memory directory + HitMe
   and the slow rail from a device fetch to a DRAM fetch; it controls the
   local-SF / L2 / fill-sequence side only. `hdm_local` controls the other
   side. Only the two together make one control.

8. **Only a store-built M victim and a store fill were measured.** Whether a
   shared (S/F) RSF entry has the same geometry or the same replacement is not
   asked here.

9. **Two victims, one machine, one BIOS setting.** SNC off, this microcode.
   On mnode2 (SNC on) there are 16 slices per cluster and the arithmetic
   changes — do not carry `w` across.

10. **Q1's "flat" is a flat over a finite K.** The `nC` ladder stops at 524288
    lines; "different-CHA lines put no pressure on the victim" holds only over
    that range. A shared second-level structure much larger than N would not
    be seen.
