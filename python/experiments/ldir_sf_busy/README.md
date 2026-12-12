# ldir_sf_busy — campaign driver, gate checker, salvage

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Design doc (the methodology authority, written before any number):
`doc/specs/done/2026-08-21-ldir-sf-busy-ds.zh.md`.
Probe code: [`src/experiments/home_interference/`](../../../src/experiments/home_interference/)
(rows `sfb_intraC` / `sfb_interC`), plus
[`include/coherence/hi_lists.h`](../../../include/coherence/hi_lists.h) — the
address lists that aim the pressure.

## What question does this answer

When **every request in the machine is aimed at one CHA**, does a bystander
that that CHA's snoop filter resolves have to queue?

The bystander is an **LDir-resolved read**: the line is `M` in another core's
L2 and comes back by a cache-to-cache forward. Every earlier pressure
generator in this repo let the PA→CHA hash scatter its traffic over 32 slices
— 83 GiB/s works out to one request per CHA per 23 ns, so no snoop filter was
ever busy. These rows **enumerate** the lines that home to one slice and put
all of the pressure there.

Two signals, and neither substitutes for the other:

| signal | what it answers | where |
|---|---|---|
| the probe's `co_p50` | is the bystander's **critical path** longer? | `delta_p50_ns` |
| `TOR_OCCUPANCY` at CHA X | is the CHA's TOR filling up (the **posted** cost)? | `chaX_occ_per_ins` |

`sf_evict_ack` already proved the inserting core waits 0 ns for an SF eviction
while the CHA's TOR stays busy ~300 ns. So a flat `p50` means "not on the
critical path", never "free".

Three axes, and **one invocation of the probe is one line of the figure**:

| axis | values | means |
|---|---|---|
| `--press-sf` | `fwd` / `alloc` | the pressure's lookup HITS and forwards, or MISSES and inserts |
| `--press-owner` | `home` / `xsock` / `dev` | whose copy the pressured entry tracks |
| `--cha-rel` | `diff` / `same` / `same_set` | another CHA (the control), the same CHA's other set-half, or the probe's own sets |

`--cha-rel` takes a **list** on purpose: `same` and `diff` are collected trial
by trial, because their difference is measured in uncore cycles and blocking
them would put minutes of drift inside the subtraction.

## How to run it

**If you are running this campaign rather than reading about it, use
[`RUNBOOK.md`](RUNBOOK.md)** — it is the step-by-step operating document, and
it carries the part this section does not: where the raw data lands, and the
two places it has to be preserved before anyone can call a campaign finished.

Host rows only. `--press-owner dev` is refused by the probe itself: ds §4.3
step 0 gates it on the TGEN walker's M2 + M3 smokes, and those need a
bitstream with the walker RTL, which is not built.

```bash
make tests                      # bin/home_interf_probe

# 0. the map.  The lists are enumerated from the MEASURED PA->CHA table and it
#    must carry a fitted HIGH table (c0 >= 0) -- the lists span tens of
#    hugepages across many 1 GiB windows.  The probe checks and refuses (G11).
MAP=log/cha_hash_verify/full64_20260822_032209/addr_map.txt

# 1. ds §4.3 step 2 -- build and verify the lists, run NO cell.  This is also
#    the cheapest way to learn that a map has gone stale.
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --calib

# 2. ds §4.3 step 3, the QUEUE SMOKE: one line, the two ends of the ladder.
#    Read three things out of check_sfb.py before spending a campaign:
#      G10   the pressure really concentrated (CHA X's inserts = pool + base)
#      rung 0's reject/insert floor
#      G1    the probe is still reading a forward (fwd/hop >= 0.80)
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --smoke

# 3. campaign 1 (ds §4.1): sfb_intraC x {fwd.home, alloc.home}, ~45 min.
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh

# 4. the rest of the host matrix.
sudo -v && ROWS="sfb_intraC sfb_interC" \
SFB_LINES="fwd.home fwd.xsock alloc.home alloc.xsock" \
    python/experiments/ldir_sf_busy/run_sfb_host.sh

# 5. the strictest cell (ds §12): `alloc` INSIDE the probe's own sets.  It
#    forces a bounded-footprint release, and K is the dose.
sudo -v && SFB_LINES="alloc.home" RELS="same_set" \
    python/experiments/ldir_sf_busy/run_sfb_host.sh

# 6. the `spread` reference line -- SALVAGED from ldir_bw_lat, never re-run,
#    and only drawable when its rung 0 aligns with the new run's (ds §10.11).
python3 python/experiments/ldir_sf_busy/salvage_spread.py \
    --dst log/ldir_sf_busy/<campaign> \
    --new log/ldir_sf_busy/<campaign>/sfb_intraC__fwd_home \
    log/ldir_bw_lat/<old>/ldir_intraC

# any time: the gate table and the two smoke tables
python3 python/experiments/ldir_sf_busy/check_sfb.py log/ldir_sf_busy/<campaign>/*

# 7. device_tracked_driver (ds 2026-08-25-device-tracked-driver): the five arms
#    of {AXI port 0, 1} x {pressure, serialize} on the same v2.1 pin
#    construction, each with the in-window store+CLFLUSH freshness witness.
sudo -v && python/experiments/ldir_sf_busy/run_tracked_2x2.sh
#    its reading rule -- the three witnesses per arm and ds section 5.3's
#    four verdicts (TRACKED_SF / TRACKED_NOT_SF / UNTRACKED_STALE /
#    INCONCLUSIVE) behind gates G19 / G20 / G21
python3 python/experiments/ldir_sf_busy/summarize_tracked.py \
        log/ldir_sf_busy/tracked2x2_<TS>

# 8. v2.4, THE EGRESS PATCH (ds 2026-08-26-ldir-sf-busy-egress).  The two
#    questions the v2.3 census pushed outside the CHA and then stopped at:
#    where the host bystander's cost is (block P) and what home is waiting for
#    on a device read (block D).
#
#    P1 -> P2 -> P3 IS AN ORDER.  P1 measures which mesh tile the probe core
#    sits on -- there is no published core->tile map -- and P3 needs that tile
#    as CHAX=.  Reading it is a judgement (gate G-T is about UNIQUENESS), so
#    tile_scan.py prints the ranking and the verdict and a person passes the id.
ROOT=log/ldir_sf_busy/egress_P_$(date +%Y%m%d_%H%M)
sudo -v && ROOT=$ROOT python/experiments/ldir_sf_busy/run_sfb_egress.sh P1
python3 python/experiments/ldir_sf_busy/tile_scan.py $ROOT      # -> T_probe
sudo -v && ROOT=$ROOT python/experiments/ldir_sf_busy/run_sfb_egress.sh P2
sudo -v && ROOT=$ROOT CHAX=<T_probe> CHAY=<control> \
        python/experiments/ldir_sf_busy/run_sfb_egress.sh P3
sudo -v && python/experiments/ldir_sf_busy/run_sfb_egress.sh D  # 4 points
#    the reading: Delta p50 per rung beside each tile's egress wait, full-%
#    and starved-%, and (block D) the home CHA's per-op internals
python3 python/experiments/ldir_sf_busy/egress_read.py $ROOT --tile <T_probe>

# 9. THE MIXTURE LINE (ds 2026-08-26-sfb-mixture-line): `--victim-owner mix`,
#    the 16-core cold-read pool and the device's port-0 walker in ONE cell on
#    the same set-half of the same CHA, at a fixed byte ratio r.  It asks
#    whether the bystander's cost is the SUM of the two pure lines' costs on
#    their own shares -- so it is read against an ADDITIVE PREDICTION drawn
#    from those two lines, not against a threshold.
#
#    THE ANCHORS COME FIRST.  The two pure lines on the figure were taken on
#    different days and their rung-0 bases differ by ~4 ns, which is most of
#    this line's +-5 ns resolution, so the campaign re-measures one rung of
#    each on its own day (gate G-M5) and the manifest records which run.
sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh --calib   # G7 + G-M3
sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh --anchors # ~8 min
ANCHOR_HOST=log/ldir_sf_busy/mixanchor_<TS>/sfb_intraC__alloc_host_anchor \
ANCHOR_DEV=log/ldir_sf_busy/mixanchor_<TS>/sfb_intraC__alloc_dev_anchor \
  sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh         # ~50 min
#    the verdict table (ds section 5.3): measured delta, additive prediction,
#    residual, per rung and cha_rel.  ONE implementation of the model, shared
#    with the figure's dotted line and its red residual marks.
python3 doc/writing/plots/mod_sf/bwlat/plot_sfb.py --mix-residuals
```

**Where the data goes, and the one thing that is easy to lose.** A run writes
`log/ldir_sf_busy/<campaign>/<row>__<sf>_<owner>/` with `manifest.json`,
`result.csv`, `report.txt`, `raw/` and — the part that matters —
`raw_data/samples.txt`, the sparse histogram of every latency measurement the
figure's error bars come from. **`log/` is not in git, and any `raw_data/`
directory is ignored by name wherever it sits**, so a campaign's raw data lives
on one disk until you move it. Two jobs, both required:

```bash
CAMP=host_20260823_1412
# 1. the whole run tree to the second disk
cp -a log/ldir_sf_busy/$CAMP /path/to/archive/ldir_sf_busy/
diff -r log/ldir_sf_busy/$CAMP \
        /path/to/archive/ldir_sf_busy/$CAMP && echo VERIFIED
# 2. the samples INTO THE FIGURE DIRECTORY, in git -- --archive-full is what
#    makes the figure re-derivable without the run directory, and it is off
#    by default
python3 doc/writing/plots/mod_sf/bwlat/extract_sfb.py --archive-full \
        log/ldir_sf_busy/$CAMP/*/
git status --short doc/writing/plots/mod_sf/bwlat/data/
```

The cross-socket row watches **one hop per run**: `--ingress-side home`
(default) counts CHA X, which the probe reaches over UPI through RRQ;
`--ingress-side req` counts the requester-side slice, entered through IRQ. One
PMON group cannot count both queues, so run the row twice if both hops matter.

## Known blind spots

- **`spread` is old data.** It is salvaged from `ldir_bw_lat`, taken on a
  different day, and it carries **none** of this experiment's per-CHA columns —
  CHA X did not exist as a concept when it was measured. It can say what the
  probe cost and nothing else, and it may only be drawn beside a new run when
  `salvage_spread.py --new` has checked the rung-0 alignment.
- **Every `*_per_ins` figure is a CLASS AVERAGE.** The probe is one of
  thousands of requests at CHA X in a window; "rejects per insert" is what the
  average request there paid, not what the probe paid. The probe's own cost is
  visible only in the latency. Read the two together; neither replaces the
  other.
- **Passes 2–4 divide by pass 1's insert count.** The denominator comes from
  the pass-1 cell of the *same* (rep, rung, cha_rel) — the probe carries it
  across, and leaves the ratio EMPTY when pass 1 did not run. A campaign with
  `--pmon-passes 2` alone produces reject counts with no denominator.
- **`same`'s ceiling is one CHA's ceiling**, far below the socket's. The
  ladders of `same` and `diff` therefore end at different x, and the pressure
  pool's own cores hold only CHA-X lines, so their private-cache hit rate is
  not that of a normal program. Both are properties of the generator, not of
  the thing being measured.
- **Purity is a sample.** G7 re-hammers ≥ 256 lines per list and requires
  ≥ 0.99; up to 1 % of a list may still sit on another slice, diluting the
  concentration by that much. That is inside the run-to-run noise, but it is
  not zero.
- **CHA X is one slice, picked by yield.** Different slices sit at different
  mesh distances from the probe, and there is no CHA→mesh map. Curves are
  comparable *within* a run; a few ns of absolute difference *between* runs may
  be nothing but a different X. Every figure states X and Y.
- **The device lines are absent, not negative.** `fwd.dev` and `alloc.dev` are
  the half of the matrix where the pressured entry belongs to the CXL device,
  and neither has run. Nothing here says anything about them.
