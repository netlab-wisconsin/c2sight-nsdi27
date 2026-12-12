# ldir_sf_busy — RUNBOOK (hand this to whoever runs the campaign)

This is the operating document. It assumes you have the repo and root on the
rig, and that you have **not** read the design doc. Follow it in order.

What you are running: a probe measures one read that the **snoop filter**
answers (the line is `M` in another core's L2, returned by a cache-to-cache
forward), while a pressure generator aims **all** of its traffic at that same
CHA. The question is whether the measured read gets slower, and — when the CHA
starts rejecting requests — whether the reject was a *cache-structure* problem
or a *credit* problem.

---

## 0. Rules that override everything below

1. **This box is shared.** Another person's campaign may be running. The
   script takes two locks and waits for a 60-second quiet window; it can
   block for a long time. That is correct behaviour — do not bypass it, do
   not `kill` someone else's probe.
2. **Never delete or overwrite anything under `log/`.** Every run directory is
   raw measurement data and `log/` is **not** in git — if you delete it, it is
   gone and the campaign must be re-run on shared hardware.
3. **Never write to `result/`.** The user curates that by hand.
4. **Do not run the device rows.** `--press-owner dev` is refused by the probe
   on purpose. If you see that refusal, it is working as intended — report it,
   do not try to work around it.
5. **If a step fails, stop and report.** Do not "try the next row anyway".
   Every refusal in this tool names its own reason; paste the reason.
6. **Do not edit the C code, the schema, or the gate thresholds** to make a
   gate pass. A failing gate is a measurement result. That rule is for
   *you, the operator*: changing a gate is the methodology owner's call and
   it goes through the ds first. One such change has been made — ds §5.3's
   G2 now voids its own cell instead of stopping the line, and is fatal
   only above a 5 % run-level rate. The criterion itself
   (`holder_late_blocks == 0`) is untouched, and a voided cell never
   reaches a figure. §9 has the two rows you read it off.
7. **Always launch through `run_sfb_host.sh`. Never call
   `bin/home_interf_probe` directly for a measured run.** The script is what
   takes the two locks and waits for the quiet window; the probe itself takes
   nothing. On 2026-08-23 a direct invocation produced a complete, plausible,
   fully-populated result set that was wrong — another tenant's traffic was
   inside every counter (§9, "G8 DIFF"). Nothing in the output said so except
   one reject counter.
8. **Set the variables so they survive.** Run the script **as yourself** after
   `sudo -v`, with `SFB_LINES=...` in front of it. `SFB_LINES=... sudo script`
   throws the variables away — sudo resets the environment — and runs the
   default campaign instead, which looks identical until you read the log 25
   minutes later. The variable is `SFB_LINES`, not `LINES`, because in zsh
   `LINES` is a special integer parameter and the assignment fails outright.

---

## 1. Preconditions (about 2 minutes)

```bash
cd /path/to/CXLCacheCoherence

# a. build. Must end with no errors; `make check` must print ALL CHECKS PASSED.
make -s all tests && make check | tail -1

# b. root, and the MSR device
sudo -v
lsmod | grep -q msr || sudo modprobe msr

# c. disk. The sample sink REFUSES TO ARM below ~10 GB free, and a run with
#    no samples cannot produce the figure's error bars -- it must be re-run.
df -h log | tail -1

# c2. HUGEPAGES on the home node. Every line of the campaign needs ~386 free
#     2 MiB pages (772 MiB): a 256 MiB chase ring plus a 512 MiB scan pool the
#     address lists are cut from. The probe grows the pool itself and prints
#     the budget before it allocates; this is just so you know the number.
#     sfb_intraC/interD are homed on node 1, sfb_interC/interCD on node 0.
for n in 0 1; do d=/sys/devices/system/node/node$n/hugepages/hugepages-2048kB
  echo "node$n: nr=$(cat $d/nr_hugepages) free=$(cat $d/free_hugepages)"; done
numactl -H | grep -E 'node [01] free'

# d. nobody else is on the rig right now (informational; the script also waits).
#    THE NAMES ARE CUT TO 15 CHARACTERS BECAUSE `ps -eo comm=` IS: the kernel's
#    comm field is 15 bytes, so a running `home_interf_probe` prints as
#    `home_interf_pro`.  Matching the full name finds nothing -- which is what
#    the script did until 2026-08-23, so its quiet-window check had never once
#    seen another probe.
ps -eo comm= | grep -E '^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr|sf_knee_lifetim)$'

# e. the prefetcher MSR is in its as-found state (this box reads 0x20).
#    A leaked 0x2f from a killed run is invisible and would change every number.
sudo rdmsr -a 0x1a4 | sort -u

# f. RECORD the uncore ratio as-found, and report it. The probe pins it to
#    0x17 (2.3 GHz) for the run and restores what it found; so a box that is
#    ALREADY pinned when you start stays pinned afterwards.
sudo rdmsr -p 0 0x620; sudo rdmsr -p 32 0x620
```

**(e) must print `20`.** If it prints `2f`, a previous run was killed before it
restored the MSR. Fix it before running anything:
`sudo wrmsr -a 0x1a4 0x20`, then re-check.

**(c2) needs no action from you** unless the node has little free memory. The
probe grows the hugepage pool for what it needs and, if the kernel cannot
supply the pages, **refuses** — it does not quietly fall back to 4 KiB pages,
because the probe's ring is 8192 lines scattered by CHA slice and on 4 KiB
pages every lap would pay dTLB misses *inside* the latency being measured. If
you see that refusal, report it with the `[hugepages]` lines above it.

Note the pool is **not shrunk** afterwards: node 1 will keep ~420 pages
(840 MiB) reserved. That is normal and other campaigns reuse them. Do not
reset it to 0 unless the user asks.

**(f): `1717` means the uncore is already pinned at 2.3 GHz** — a previous
campaign left it that way (this box read `1717` on 2026-08-22, before any of
these runs). It does not harm this experiment, which pins the uncore anyway
and needs it pinned: TOR occupancy is counted in uncore cycles. Just **report
the value**; do not change it, because other sessions on this box may be
relying on it either way.

**The address map.** The experiment enumerates which memory lines belong to
which CHA, from a *measured* table. The default is
`log/cha_hash_verify/full64_20260822_032209/addr_map.txt`. Check it exists:

```bash
ls -l log/cha_hash_verify/full64_20260822_032209/addr_map.txt
```

If it is missing, **stop and ask** — do not substitute another map file. The
probe will refuse a map without a fitted high table anyway, but picking the
wrong one is not your call.

---

**A known-good reference run exists.** The calibration and the smoke were run
on 2026-08-22 and every gate passed; the artifacts are at
`log/ldir_sf_busy/smoke_20260822_2314/` (and copied to
`/path/to/archive/ldir_sf_busy/`). The expected outputs quoted
below are that run's. If yours disagrees by more than a few percent on the
rung-0 rows, say so in your report — that is information, not necessarily a
failure.

Measured wall-clock on that box: calibration ~15 s (of which ~2 s is list
building), smoke ~4 min, campaign 1 ~45–60 min.

## 2. Step 1 — calibration (about 1 minute, no measurement)

This builds the address lists and checks them against the machine. It runs no
measurement cell, so it is cheap and it is the fastest way to find out that
something is wrong.

```bash
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --calib 2>&1 | tee /tmp/sfb_calib.txt
```

**Read four lines of the output.** These are the values a healthy run printed
on 2026-08-22, so you have something to compare against:

| line | healthy |
|---|---|
| `[bw_alloc] sfb-scan-pool: ... page=2M ... hugetlb=1` | **`page=2M`**. `page=4K` is refused by the next check anyway |
| `[sfb] CHA X = 0 (socket 1 ...), CHA Y = 1 ...; yields 131072 / 131072 lines` | two **different** CHAs, both yielding ≫ the ring's 8192 |
| `[sfb] lists built in 2.11 s: ring 8192 lines on CHA 0, arena 16384 lines; sampled purity 1.0000` | purity **≥ 0.99**, built in a few seconds |
| `--- sfb_intraC fwd.home exit 0 ---` | **exit 0** |

`raw/sfb_calib.log` inside the run directory has the per-list detail:

```
G7 ring: purity 1.0000 over 253 localized lines (253 matched, 0 on ANOTHER
         CHA) against CHA 0; 3 of 256 sampled lines could not be localized (1.2%)
```

Read the two numbers separately. **`on ANOTHER CHA` must be 0** — a line that
hammers to a different slice means the enumeration is wrong and everything
downstream is aimed at the wrong snoop filter. **`could not be localized` is
the INSTRUMENT**, not the list: the hammer takes an argmax and needs a clear
winner, so a busy box produces a few. Up to 5 % is tolerated and reported; more
than that prints a warning naming the hammer core.

If you see `REFUSED`, or a non-zero `on ANOTHER CHA`, **stop and report the
message**.

**Expected noise you should NOT report as a failure:** the first time the run
programs the counters it prints ~60 lines of
`write_msr: Failed to write MSR: Input/output error`. Those are the writes to
CHA slices this part does not have (the code probes 64 and the SKU has 34); the
census happens once and later programs are silent. Filter them with
`grep -v "Failed to write MSR"` if they get in the way.

---

## 3. Step 2 — the smoke (about 3 minutes)

One pressure line, only the two ends of the ladder, one repetition, all four
counter passes.

```bash
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --smoke 2>&1 | tee /tmp/sfb_smoke.txt
```

It takes about 4 minutes and prints a gate table and two tables at the end
(that is `check_sfb.py`). **This is what a healthy smoke looked like on
2026-08-22** — compare against it rather than against your expectations:

```
    gate                     cells
    (every gate passed)

    probe latency (median co_p50 over reps; delta = co - solo)
    rung              p50 diff      p50 same    delta diff    delta same
        0.00              66.8          66.8         -22.9         -22.9
       -1.00              66.8         156.3         -22.9          66.7

    CHA X, pass by pass
        rung      rel   bw GiB/s        ins/s    rej/ins   occ/ins  ... sf_hit/ins
        0.00     diff       0.00     29906984    0.00177     146.0  ...      0.500
        0.00     same       0.00     29951645    0.00177     146.0  ...      0.500
       -1.00     diff      12.14     29612772    0.00153     141.3  ...      0.501
       -1.00     same      11.59    401653687    0.00427     139.9  ...      0.500
```

**Four things must be true before you spend a campaign:**

1. **Gates.** `(every gate passed)`, or only `SATURATED (forgiven)`. A
   `G2 HOLDER_LATE` line UNDER its printed cap is also fine (§9). Anything
   else — stop and report.
2. **The two rung-0 rows agree.** With the pressure parked, `same` and `diff`
   are the same measurement: their `ins/s` must match within a few percent
   (29.91 M vs 29.95 M above) and their `p50` within a nanosecond. **If they
   differ by a factor, stop** — the counters are not being reset per cell and
   every later number is a sum of cells.
3. **The pressure concentrated, and only where it should.** At the top rung,
   `same` must be an order of magnitude above its rung-0 baseline (29.9 M →
   401.7 M above) while `diff` stays AT its baseline (29.6 M). If `diff` also
   rises, the control is not a control.
4. **The probe still measures a forward**: no `G1 NO_FORWARD`, and
   `sf_hit/ins` around 0.5 at every rung.

Also note the **top rung's achieved bandwidth** (`bw GiB/s` on the `unpaced`
row — 11.6/12.1 above). If it is far below the ladder's top rung (80), tell the
user: the ladder should be cut where the real ceiling is.

**Two columns that look alarming and are not.**

- **`delta` is negative** (−22.9 ns). `delta_p50` is `co_run − solo`, and the
  two passes run on **different arenas**: `solo` chases a 256 MiB ring that
  misses to DRAM (~90 ns), the co-run walks the 8192-line list ring whose lines
  another core holds in `M` (~67 ns). The offset is a property of the design,
  not of the load. **The figure does not use this column** — its y axis is
  `p50(rung) − p50(rung 0)`, both from the co-run.
- **`sf_evict/s` is tiny** (16–126/s) on a `fwd` line. `fwd` pressure hits
  existing entries and allocates nothing, so there is nothing to evict; those
  counts are ambient. `alloc` lines are where that column carries the signal.

---

## 4. Step 3 — campaign 1 (about 45–60 minutes)

Two pressure lines on the near row. This is the main deliverable.

```bash
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh 2>&1 | tee /tmp/sfb_campaign1.txt
```

It prints one line per cell and a gate table per line at the end. When it
finishes, **go to §7 (the data rules) before running anything else.**

**The two lines do not share a ladder, and that is deliberate.** The probe
picks the rungs from `--press-sf`, and the script no longer overrides it:

| line | ladder (GiB/s) | why |
|---|---|---|
| `fwd.home` | `0 2 5 10 20 40 60 80 unpaced` | a pair stream reaches ~12 GiB/s and the top rungs are the ceiling |
| `alloc.home` | `0 0.25 0.5 1 1.5 2 2.5` | a cold-read stream aimed at **one** CHA saturates at **2.60 GiB/s** (measured 2026-08-22: flat from rung 5 to rung 80 to `unpaced`, 9.85 rejects per accepted insert, 99.9 % of them SF-victim) |

Campaign 1 of 2026-08-22 ran the `fwd` ladder on both lines, so seven of the
nine `alloc` rungs were the same saturated point measured seven times. If you
see an `alloc` line whose achieved bandwidth stops changing while the target
keeps rising, that is what happened — report it.

What a healthy `alloc.home` ladder looks like — every gate passed, 1 rep,
`log/ldir_sf_busy/host_20260823_0215/`:

| rung (GiB/s) | p50 `same` | p50 `diff` | CHA X ins/s, `same` | CHA X ins/s, `diff` |
|---|---|---|---|---|
| 0 | 66.7 ns | 66.8 ns | 30.0 M | 29.9 M |
| 0.25 | 71.2 | 70.0 | 32.6 M | 28.7 M |
| 0.50 | 73.5 | 72.4 | 35.3 M | 27.4 M |
| 1.00 | 85.0 | 80.5 | 40.5 M | 24.8 M |
| 1.50 | 98.8 | 89.4 | 45.8 M | 22.3 M |
| 2.00 | 116.8 | 100.9 | 51.1 M | 19.7 M |
| 2.50 | 145.8 | 116.4 | 55.2 M | 16.9 M |

Three shapes to check, in this order:

1. **CHA X on `diff` FALLS** (29.9 → 16.9 M/s). Nothing but the probe and its
   holder is at that CHA, so as the pressure slows the probe, its rate must
   drop. If it **rises**, stop and read §9's "G8 DIFF" row — that is the
   contamination signature, not a mechanism.
2. **`same` rises above `diff`** at every rung. Both curves move (the pressure
   is real memory traffic and the machine feels it), and the *difference* is
   the part that belongs to the one snoop filter.
3. **The rejects are SF-attributed on `same` and absent on `diff`**: at the top
   rung, 8.76 rejects per insert of which 8.44 are `SF_VICTIM`, against 0.002
   on `diff`.

---

## 5. Step 4 — the rest of the host matrix (about 3–4 hours)

Only after campaign 1 is clean and its data is saved (§7).

```bash
sudo -v && ROWS="sfb_intraC sfb_interC" \
  SFB_LINES="fwd.home fwd.xsock alloc.home alloc.xsock" \
  python/experiments/ldir_sf_busy/run_sfb_host.sh 2>&1 | tee /tmp/sfb_full.txt
```

## 6. Step 5 — the strictest cell — **BLOCKED, do not run**

Pressure *inside the probe's own snoop-filter sets*. **It cannot start on this
build**, at any `K` and for either generator: the pressure arena is sized from
the generator alone (`fwd` 16384 lines, `alloc` 65536) with no `--arena-lines`
knob and no dependence on `K`, so ds §12 constraint 1 — at most 20 live lines
per set in the band — refuses every combination before the ring is even
counted. `--sfb-bytes` and `--ring-lines` cannot fix it; see
`../../../doc/closed_issues/ldir_sf_busy/same_set_blocked.md`
for the arithmetic, the three walls, and the four coupled sizes a fix has to
choose.

The command below is kept for when that lands. **Until then it will only
print a REFUSED**, which is the tool working as intended — report it, do not
work around it (§0 rule 4).

```bash
sudo -v && SFB_LINES="alloc.home" RELS="same_set" \
  python/experiments/ldir_sf_busy/run_sfb_host.sh 2>&1 | tee /tmp/sfb_sameset.txt
```

`RELS`, `K` and `WA` are campaign-level knobs on `run_sfb_host.sh`
(`--press-release` needs no knob: the probe already defaults to `flush` under
`same_set` and refuses `victim` there by name); `K` sets `--same-set-k` (the band width) and has no effect
unless `RELS` is exactly `same_set`.

---

## 7. THE DATA RULES — do this after **every** campaign, before anything else

This is the part that cannot be redone later. Read all of it.

### 7.1 Where the data is

```
log/ldir_sf_busy/<campaign>/<row>__<sf>_<owner>/
    manifest.json          every resolved option, the git sha, the map file,
                           CHA X and Y, the purity, the MSR state
    result.csv             one row per cell (schema 4) -- the numbers
    report.txt             the per-cell progress log
    raw/                   one log per cell, plus sfb_calib.log
    raw_data/samples.txt   THE RAW SAMPLES: every latency measurement as a
                           sparse histogram.  This is what the figure's
                           error bars are computed from.  Up to 256 MiB
                           per run.
<campaign> looks like `host_20260823_1412`; the runner prints it as
`=== DONE: log/ldir_sf_busy/host_20260823_1412 ===`.
```

### 7.2 What is and is not in git

| path | in git? | consequence |
|---|---|---|
| `log/` (everything above) | **NO** — `.gitignore` has `log/` | it exists on this disk **only** |
| any `raw_data/` directory, anywhere | **NO** — ignored by name | copying a run into a tracked directory still loses the samples |
| any `*.log` file, anywhere | **NO** — ignored by name | same |
| `doc/writing/plots/mod_sf/bwlat/data/` | **YES** | this is the only copy that git keeps |

So the raw data has to be preserved in **two** places, and they are different
jobs. Do both.

### 7.3 Job 1 — copy the run directories to the second disk

The second disk is `/data` (880 G, ~560 G free) and the existing convention is
`/path/to/archive/`.

```bash
CAMP=host_20260823_1412            # <-- the campaign the runner printed
mkdir -p /path/to/archive/ldir_sf_busy
cp -a log/ldir_sf_busy/$CAMP /path/to/archive/ldir_sf_busy/

# VERIFY. `cp -a` is not proof; a full disk fails silently in scripts.
du -sh log/ldir_sf_busy/$CAMP /path/to/archive/ldir_sf_busy/$CAMP
diff -r log/ldir_sf_busy/$CAMP /path/to/archive/ldir_sf_busy/$CAMP && echo "COPY VERIFIED"
```

Both sizes must match and `diff -r` must print `COPY VERIFIED`.

### 7.4 Job 2 — put the raw samples into the figure directory, in git

**This is the step the user cares about most: the figure directory must hold
enough raw data that nobody ever has to re-run the campaign.** `--archive-full`
is what does that — it is off by default and you must turn it on.

> **Changed 2026-08-27 — which figure directory this writes into.** Every
> command in this runbook used to name `doc/writing/plots/mod_sf/bwlat_curve/`.
> That directory was retired into `doc/writing/plots/_archive/` and
> `ldir_sf_busy_new/` was renamed `ldir_sf_busy/`, so the commands now name
> `doc/writing/plots/mod_sf/bwlat/`. This is **not** a pure path change: the two
> `extract_sfb.py` differ (827 lines vs the archived 787 — the live one carries
> the `interC_v1` rename), so `--archive-full` writes a `data/` with the live
> schema. The archived `ldir_sf_busy_curve/data/` was never merged into it; do
> not diff the two CSVs expecting them to agree field-for-field. If any command
> you are about to run still says `ldir_sf_busy_curve`, it would write into the
> archive — fix the command first.

```bash
CAMP=host_20260823_1412
python3 doc/writing/plots/mod_sf/bwlat/extract_sfb.py --archive-full \
    log/ldir_sf_busy/$CAMP/*/
```

It writes into `doc/writing/plots/mod_sf/bwlat/data/`:

| file | what it is | size |
|---|---|---|
| `summary_sfb.csv` | one line per (curve, rung) — the plot's only input | KB |
| `provenance.json` | which runs, which git sha, every dropped cell **and why** | KB |
| `samples/sfb_pooled_hist.txt.gz` | the pooled latency histogram behind **every** summary line, in the probe's original units — any percentile is recomputable offline | ~150 KB per run |
| `samples/<campaign>__<run>.samples.txt.gz` | **the entire raw sink of that run, verbatim** (this is `--archive-full`) | tens–hundreds of MB per campaign |

Then **verify the files are actually tracked**, because a file that git ignores
looks identical to one it keeps until the day you need it:

```bash
git status --short doc/writing/plots/mod_sf/bwlat/data/
git check-ignore -v doc/writing/plots/mod_sf/bwlat/data/samples/*.gz \
    && echo "PROBLEM: git is ignoring the archived samples -- STOP AND REPORT" \
    || echo "archived samples are tracked -- good"
du -sh doc/writing/plots/mod_sf/bwlat/data/
```

Expected: `git status` lists the new files as untracked/modified, and
`git check-ignore` finds nothing (it prints the "tracked -- good" line).

If the extractor **refuses** with a message about `sample_capture` or
`samples_dropped`, the run has no usable raw samples — the disk was too full
when it started. Do **not** use `--allow-missing-samples` to get past it;
report it, because that run must be re-run.

If it refuses with `already exists: two runs would archive to the same file`,
two campaigns share a name. Report it; nothing was overwritten.

### 7.5 Job 3 — commit

```bash
git add doc/writing/plots/mod_sf/bwlat/data/
git status --short doc/writing/plots/mod_sf/bwlat/data/ | head
```

Then **stop and tell the user** what you added and how large it is. Let them
make the commit unless they told you to commit.

### 7.6 Two things that must never happen in the figure directory

- **No `--demo` output.** `plot_sfb.py --demo` draws a synthetic, watermarked
  layout preview. It must be written somewhere else (`--out /tmp/...`). A demo
  file in this directory would eventually be mistaken for a measurement.
- **No hand-edited `data/`.** Everything in `data/` is produced by
  `extract_sfb.py` from a run directory, so it can always be re-derived and
  always has provenance.

---

## 8. The DEVICE rows (`sfb_interD_*` / `sfb_interCD_*`) and `alloc.dev` — added 2026-08-23

The probe is the CXL device (port 1 walking a walker family); the script is
`run_sfb_dev.sh`, same shape as `run_sfb_host.sh`. Read
`doc/specs/done/2026-08-23-ldir-sf-busy-device-rows-plan.zh.md` §0 / §A once.

```bash
# a. the three preconditions of ds §4.3 step 0 -- all hold on this box since 2026-08-23:
#    (a) BAR2 TIMESTAMP 0x2026_0822_0529 + TGEN_WALK_ID 0x0018_3306_1001_574B (the probe checks)
#    (b) M2  log/smoke/tgen_walk_shadow_20260823_091452.txt        (8/8 rungs PASS)
#    (c) M3  log/device_cha_set_walker/20260823_092110_m3/          (G0 ok, 48/48 cells)
#    After any re-flash: re-run (b) and (c) and pass M2_LOG= / M3_DIR= to the script.
sudo -v
# b. calibration: lists + G7 purity + G12 shadow compare of the ring family, no cell
python/experiments/ldir_sf_busy/run_sfb_dev.sh --calib                  # sfb_interD_nc fwd.home
# c. smoke: 1 rep, rungs 0 + 20 GiB/s, pass 1, same+diff  (~3 min per line)
python/experiments/ldir_sf_busy/run_sfb_dev.sh --smoke
ROWS="sfb_interD_nc" SFB_LINES="alloc.dev" RUNGS="0 100 unpaced" \
    python/experiments/ldir_sf_busy/run_sfb_dev.sh --smoke              # the device as the pressure (Mop/s rungs)
# d. the campaign (3 reps, 4 passes, the probe's own ladder per line)
ROWS="sfb_interD_nc sfb_interD_c" SFB_LINES="fwd.home alloc.home fwd.xsock alloc.xsock alloc.dev" \
    python/experiments/ldir_sf_busy/run_sfb_dev.sh
ROWS="sfb_interCD_nc sfb_interCD_c" SFB_LINES="fwd.home alloc.home fwd.xsock alloc.xsock" \
    python/experiments/ldir_sf_busy/run_sfb_dev.sh                      # no alloc.dev on an RS-home row (ds §3.4)
```

What the script does that the host one does not: reserves one 1 GiB hugepage on
the row's home node (the walker window; the probe REFUSES a 2 MiB fallback),
arms the BAR (`setpci COMMAND=0x0146` — a reboot/reflash clears it and every
MMIO then reads all-ones), records the M2/M3 evidence paths in the manifest,
and prints the BMC SEL tail at the end. `--victim-cpu` on these rows is the
BSTAT POLLER's core (row default 30 for interD, 36 for interCD — off the holder
socket); the probe starts no host chase thread on a device row.

Gate differences (`check_sfb.py` works unchanged): G1 is the iMC form at rung 0
only (`imc_cas_rd_per_swept < 2.2`, LS-home `nc` rows), `fwd_per_hop` is empty;
G12 (`walk_shadow_ok` / `walk_acc_ok` columns) must be 1; G8/G10 are NOT judged
under a host pressure and ARE under `alloc.dev`. The extractor reads the device
rows' G1 from `gate_flags` (bit 0x200) and their samples as `domain=ps`.

Then §7 (the data rules) applies exactly as for the host rows.

## 8b. The v2.1 PIN construction (`alloc.dev:victim` / `:pinfit`) — added 2026-08-24

`alloc.dev(victim)` as v2 built it does **not exist on this part.** 2048 device
lines packed 64 to an SF set measured `ins/op` = 1.99, which is the DCOH
releasing its own lines: it holds at most N\* ∈ [4, 8) lines of one host SF set
(`doc/opened_issues/dcoh_geometry/dcoh_set_assoc.md`), so it runs out of its own
capacity long before the set's 25 ways fill. v2.1 inverts the construction —
the device keeps 4 lines per set, a footprint it demonstrably holds, and a
**host pin pool** RFO-ping-pongs the other P ways, so `P + N_dev ≥ 26` leaves
the filter no free way and the oldest entry (the device's, since a DCOH hit
never reaches the host) is the one taken. Design: ds §14. Do the six steps in
order; **each one can stop the sequence.**

**1. Enumeration calib** (~2 min, no traffic, no device):

**The row and the line are ENVIRONMENT VARIABLES, not positional arguments.**
`run_sfb_host.sh` takes only the mode as `$1`; anything after it is ignored
silently and the campaign's default line runs instead. That is worth stating
because the failure is quiet: it prints a clean `exit 0` for a line you did
not ask for.

```bash
ROWS=sfb_intraC SFB_LINES=alloc.dev:victim PINWAYS=22 PINGIBS=5 \
    python/experiments/ldir_sf_busy/run_sfb_host.sh --calib
```

Look for, on the `[sfb] pin list:` line: `704 lines`, `22..22 per set over 32
sets`, purity ≥ 0.99, **`0 family lines IN the list`**, and the device family's
own histogram `min = max = 4`. A short set is REFUSED by G-P — grow
`--sfb-bytes`, do not lower P.

The same line also prints how many family lines the build **skipped**, and that
number should equal the WHOLE family (128), not 0: both lists come out of one
1 GiB window through one band filter, so every family line turns up in the
enumeration and every one has to be thrown away. A low skip count is the
suspicious reading — it would mean the two lists are not really in the same
sets.

**2. Pin-rate smoke — THE DECISION POINT** (~10 min). It measures `f_dev`, the
share of the cell's SF victims that were the device's, against the pin pool's
rate. The pool only holds its ways if its RFOs keep its entries *younger* than
the device's, and whether an SF hit refreshes the replacement state at all is
**unknown** — this is what measures it.

```bash
B=log/ldir_sf_busy/pinsmoke_$(date +%Y%m%d_%H%M)
for X in 0 2 5 10; do
  ROWS=sfb_intraC SFB_LINES=alloc.dev:victim PINWAYS=22 PINGIBS=$X \
      RUNGS="0 10" RELS=same PASSES="4,5" REPS=1 BASE=$B/g$X \
      python/experiments/ldir_sf_busy/run_sfb_host.sh
done
# plus one twin cell at the chosen rate
ROWS=sfb_intraC SFB_LINES=alloc.dev:pinfit PINWAYS=21 PINGIBS=<x> \
    RUNGS="0 10" RELS=same PASSES="4,5" REPS=1 BASE=$B/twin \
    python/experiments/ldir_sf_busy/run_sfb_host.sh
```

`PASSES` is a COMMA list (`--pmon-passes 4,5`), and each rate needs its own
`BASE` — the run directory is named from the row and the line, so four rates
into one BASE would overwrite each other.

`PINGIBS=0` is legal and is the **static-pin** point: the pool is spawned but
parked, so its entries age. Read `f_dev` per rate. Take the **smallest** rate
with `f_dev ≥ 0.8` as the campaign's `PINGIBS`.

> **If `f_dev` ≤ 0.2 at every rate: STOP.** SF hits do not refresh the
> replacement state, the main construction is dead, and ds §14.4's fallback
> (a host cold-read inserter, sensitivity ~1/6) is what gets built instead.
> Write the readings into the results index and go back to the ds.

**3. Victim smoke** (~5 min): `RELS=same,diff RUNGS="0 10" PASSES="1 4 5"
REPS=1`, both lines. Check G14's back half (`ins/op` ∈ [0.9, 1.3],
`sf_evict/op` ≥ 0.5), G16 (the twin's `ins/op` < 0.02), `f_dev`, and rung 0's
`chaX_rej_per_ins` as the tenant canary.

**4–5. quick, then normal** — `run_sfb_v2.sh` already carries both lines in its
table; set `PINGIBS` from step 2 for the whole campaign.

Two gates are new and both **REFUSE rather than degrade**: **G-P** (the pin
list holds exactly P per set over exactly K sets) and **G14's first half in its
pin form** (the device family holds exactly `N_dev` per set — over it the DCOH
self-releases and `f_dev` counts the wrong thing, under it the set never
reaches 26). **G17** flags the pin pool missing its commanded rate. Readings go
in the results index; **no measured number goes in the ds.**

## 8c. The v2.3 QUEUE CENSUS (passes 6–35) — added 2026-08-25

**Design doc:** `doc/specs/done/2026-08-25-ldir-sf-busy-update-ds.zh.md`. §6.1 is the
table `run_sfb_census.sh` runs; §6.2 is the hypothesis table the readings are
read against, one row at a time; §12 is the implementation record, including
the five encodings the manual check found the ds had wrong.
**Results go in** `doc/closed_issues/ldir_sf_busy/README.md`, new section
`v2.3 queue census`. Q-D's readings get their own subsection,
`Q-D (V7) discriminators`.

### What this adds to a normal run

Nothing about the actors, the pools, the ladders or the gates changes. The only
new thing is that `--pmon-passes` now accepts **1..35** instead of 1..5, and
the passes above 5 write a second artifact:

```
<run>/raw/pmon_passes.csv     one row per (cell, CHA, slot), long format
```

`result.csv` is untouched — **schema 5 is frozen**, and the census re-runs
passes 1–5 precisely so the old columns can be shown to reproduce byte for byte
(that is gate U9). If a census run's pass-1..4 columns disagree with the
08-23 / 08-24 campaign, **stop and look for a tenant** before reading anything
new (`ps -eo comm=`, names truncated to 15 characters).

### Run it

```bash
sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block A   # ~40 min
sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block C   # ~50 min
sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block B   # ~2.6 h
```

`DRYRUN=1` prints the table and runs nothing — use it after editing the table.
`TIER=1` cuts block B to ds §5's first tier (~25 min a line) when rig time is
short. The script holds both locks for the whole campaign and takes one clear
window per line, exactly like `run_sfb_v2.sh`.

**The order is A → C → B and it is not alphabetical** (ds §6.1): C is the
cheapest, has the largest signal, and depends on neither FILTER0 nor an
undocumented umask; A is nearly free and sets the prior for how B's
distress/bounce readings are read; B is the long one.

### The three A/B steps, and what is already settled

| encoding | status |
|---|---|
| `RxC_OCCUPANCY.IRQ` (0x11 / 0x01) | **ALIVE**, and it was alive before this work: `BW_PMON_INGRESS` has used it since the bw-lat decomposition and `log/host_hdm_bw_lat/decomp1_ingress` reads 10.4 cycles per insert on a solo cell. What is still open is what its window COVERS, not whether it counts. |
| `RxC_EXT_STARVED` (event 0x12) | **DEAD, and dangerously so** — measured 2026-08-25 to return the uncore CLOCK, bit for bit equal to `CLOCKTICKS` in both cells that ran it. Removed from pass 11. Do not re-add it. |
| `RxC_OCCUPANCY.PRQ` (0x11 / 0x10) | **UNTESTED.** Block B's B4 line is the A/B. A zero there means the umask is dead; say so in `plat_msr.h` with the date. |

`FILTER0` (the tid passes 6/7/8) is settled: on the 2026-08-25 smoke the tid'd
insert count came out at **0.4995** of the unfiltered one — exactly the half
that gate U10 asks for — so sysfs `core_id` is the id the CHA means.

### Reading the output

```bash
python3 doc/writing/plots/mod_sf/bwlat/extract_sfb_passes.py <campaign dir>
```

writes, into that figure's `data/`:

* `summary_sfb_passes.csv` — one row per (line, rung, cha_rel, pass, slot,
  event, xtra); median over reps of CHA X and CHA Y with p25/p75.
* `census_pass<NN>.csv` — one file per CMS pass (17–28, 35): all 32 CHAs, not
  just X and Y. That is the whole point of those passes.

It does **not** normalise per op and it does **not** decide any hypothesis. Which
denominator is right differs per hypothesis (ds §6.2), so that arithmetic
belongs in the results index next to the choice being made.

Rows with `undoc=1` come from pass 11 and must not be plotted until the A/B
verdict is written down.

### Chaining the blocks — two rules, both learned by breaking them

If you drive the three blocks from a wrapper rather than by hand:

1. **A non-zero exit is a STOP, not a hand-off.** `--strict` exists so the
   gates are clean before the next line; a wrapper that runs the next block
   anyway defeats it. On 2026-08-25 a wrapper rolled straight from a block C
   that exited 3 into block B. Check the exit code and stop.
2. **Match on `ps -eo comm=`, never `pgrep -f`.** A `pgrep -f
   run_sfb_census` matches any shell whose *command line* contains that
   string — including the watcher itself and every other watcher — so two of
   them see each other and both wait forever. `comm` is truncated to 15 bytes, so the driver appears
   as `run_sfb_census.` and nothing else matches it.

`run_sfb_census.sh` itself is safe on both counts; these are rules for anything
you wrap *around* it.

### Killing a device line leaves work to do

If you have to stop a run mid-cell, `kill -TERM` the probe (it restores 0x1a4
from an atexit/signal path) and then **verify** rather than assume:

```bash
sudo rdmsr -a 0x1a4 | sort | uniq -c     # must be all 0x20 on this host
sudo rdmsr -p 0 0x2ff0; sudo rdmsr -p 32 0x2ff0   # the freeze bit: must be 0
ps -eo comm= | grep -E 'home_interf_pro|run_sfb'  # must be empty
```

And then give the box a real clear window before the next run — a 20 s window
was not enough on 2026-08-25, and the run that followed a killed device line
tripped G10 with ~34 M ins/s of unattributed core traffic on its control slice.
`CLEAR_S=60` is the safer setting after any kill.

### Three traps specific to these passes

1. **A CMS reading is a per-TILE figure, not "the probe's path".** There is no
   map from a CHA id to a mesh coordinate and none from a core to a tile
   (ds §10 item 25). These passes answer "does this socket throttle or bounce
   at all, and on which CHA ids" — never "on the hops between the probe and
   CHA X". Do not let that sentence into a caption.
2. **`TOR_OCCUPANCY.RRQ` is an undocumented umask** (ds §10 item 40): Table
   2-125 has no RRQ row. It counts on this part, and every cell that uses it
   must pass its own self-check — `TOR_INSERTS.RRQ` ÷ device ops ≈ 1 — before
   the residency beside it means anything.
3. **A census pass writes ~48 extra `write_msr: Failed` lines per cell.** That
   is `PLAT_CHA_MAX = 64` against 32 real boxes per socket; it is known noise,
   not an error, and `census_chas` in the manifest says how many boxes actually
   answered.

## 8d. The v2.5 QUEUE CENSUS (passes 43–87) — added 2026-08-26

Six queues plus the TOR, counted whole, at **two points per line**: rung 0 and
that line's own highest-p50 rung. Execution sheet:
`doc/specs/done/2026-08-26-sfb-queue-census-plan.zh.md`.

```bash
# 0. Freeze the binary.  17 passes per cell over 2.7 h is long enough that a
#    rebuild in another window would silently split the campaign in two.
cp bin/home_interf_probe /tmp/probe.qc

# 1. Smoke ONE line, five passes, one rep -- ~3 min, and it checks the four
#    things that would make the whole campaign meaningless.
sudo -v && env PROBE=/tmp/probe.qc BASE=log/ldir_sf_busy/qcensus_smoke_$(date +%Y%m%d_%H%M) \
  ROWS=sfb_intraC SFB_LINES=fwd.host RUNGS="0 20" RELS=same,diff REPS=1 \
  PASSES=1,4,43,48,53 bash python/experiments/ldir_sf_busy/run_sfb_host.sh

# 2. A block.  QA is the figure's first row, QB the device-probe lines,
#    QC the three flat device-pressure lines.  ~2.7 h each.
sudo -v && python/experiments/ldir_sf_busy/run_sfb_qcensus.sh --block QA

# 3. Read it, and get the tier-2 string the follow-up needs.
python3 python/experiments/ldir_sf_busy/qcensus_read.py <campaign> \
    --out doc/writing/plots/mod_sf/bwlat/data/summary_sfb_queues.csv --md
python3 python/experiments/ldir_sf_busy/qcensus_read.py <campaign> --tier2

# 4. The follow-up, pasted verbatim from step 3.
sudo -v && TIER2="Q1:1,43,55,56,57,58" \
    python/experiments/ldir_sf_busy/run_sfb_qcensus.sh --block QA
```

**The four smoke checks** (all four passed on 2026-08-26, and the campaign is
not worth starting until they do):

1. a census cell writes **68 CHA rows** (`cha_role` ∈ X / Y / other);
2. pass 48 slot 3 ÷ `window_s` = **2.30 GHz within 1 %** — gate G-Q2, and every
   `occ_ns` in the output depends on it;
3. pass 43 slot 1 (`RxC_INSERTS.IRQ`) matches pass 1's own IRQ inserts in the
   same cells (measured 29.988 vs 29.961 M/s, 0.09 % apart);
4. `TOR_INSERTS.ALL` ≥ `TOR_INSERTS.IA`.

**Three traps.**

- **`unpaced` on a device line is Mop/s semantics, not GiB/s.** Three of the
  Q-C lines and Q6 use it, and the achieved rate is ~119 Mop/s (7.6 GB/s), not
  300.
- **`TIER2=` with two queues on one ID needs no special handling** — each entry
  gets its own leaf, named after the first Q pass in its list (`Q1_t2q43`,
  `Q1_t2q49`), and the whole follow-up lands in `<BASE>_t2` so it cannot
  overwrite the tier-1 reading that chose it.
- **A pass number in range is not a pass.** The map has holes (5 reuses pass 1's
  group, 50 is pass 14, nothing above 87). Since 2026-08-26 the probe refuses
  one at parse; before that it was skipped silently in the cell loop, so a `48`
  typed as `88` gave a campaign of cells that counted nothing.

**Disk.** `raw/pmon_passes.csv` is ~100 MB per line here (68 CHA rows × 4 slots
× 17 passes × 200+ cells). Check `df` before a block, not after.

---

## 9. Drawing the figure (only if the user asks)

The campaign does not need it, and the user reviews the numbers first.

```bash
python3 doc/writing/plots/mod_sf/bwlat/plot_sfb.py            # clean version
python3 doc/writing/plots/mod_sf/bwlat/plot_sfb.py --iqr      # with error bars
```

---

## 9. If something fails

| what you see | what it means | what to do |
|---|---|---|
| `REFUSED: --walk-map ...` | the address map is missing, or is not this machine's | stop, report the whole message |
| `REFUSED: the sfb scan pool fell back to ... KiB pages` | the home node could not supply ~386 free 2 MiB hugepages | stop, report — include the `[hugepages]` and `[bw_alloc]` lines. Usually another campaign holds them; retrying when the box is quiet is the fix. `--sfb-bytes 256M` halves the need if the user approves |
| `REFUSED: the scan pool is N physically separate chunks` | only reachable with a huge `--sfb-bytes` | stop, report |
| `REFUSED: ... does not exist on --row ...` | you asked for a combination that has no mechanism behind it | stop, report; the message names the rule |
| `REFUSED: --press-owner dev ...` | the device half is not built and needs FPGA work | expected — report it, do not work around it |
| purity below 0.99 | the enumeration and the machine disagree | stop, report |
| `G10 CONC` in the gate table | the pressure did not concentrate on the CHA under test | stop, report — the x axis is not what it claims. **Check the line first**: on `sfb_intraC × alloc.xsock`, `sfb_interC × fwd.home` and `sfb_interC × alloc.home` this fires **by construction** and is a known gap, not your run — see `../../../doc/closed_issues/ldir_sf_busy/gate_witness_queue.md` |
| `G8 DIFF` in the gate table | the control cell is not a control: either the pressure missed CHA Y, or **something moved CHA X** | stop, report. If CHA X moved, **suspect another tenant on the box before you suspect the machine** — see the canary below the table. If CHA X did NOT move and G10 fired too, check `gate_witness_queue.md` for the three lines where this is a known gap |
| `G1 NO_FORWARD` | the probe was not reading another core's cache | stop, report |
| `G2 HOLDER_LATE` **under** the printed cap | a handful of ring-block boundaries were entered before the holders finished them | **nothing** — the run continues on purpose. Those cells are voided and `extract_sfb.py` drops them; `check_sfb.py` prints how many and what the cap is. Report the count |
| `G2 HOLDER_LATE` **over** the cap (`** OVER THE CAP **`) | holder starvation, not a transient: the pressure is outrunning the holder pool | stop, report. Check `fwd_per_hop` in the same cells — starvation drags it to ~0.94 |
| `G13` / `sample_capture` | the raw-sample sink never armed (disk) | stop, report; free disk space, the run must be redone |
| the script hangs at `[rig] still waiting` | another campaign is on the box | wait; this is correct |
| you had to Ctrl-C a run | the probe restores the MSRs on SIGINT, but check | `sudo rdmsr -a 0x1a4 \| sort -u` must be `20`; and `sudo wrmsr -p 0 0x2ff0 0; sudo wrmsr -p 32 0x2ff0 0` to clear a leaked counter freeze |

### The contamination canary: `chaX_rej_per_ins` on a `diff` cell

One column in `result.csv` tells you whether the machine was yours alone, and
it costs nothing to read. On a `diff` cell the pressure is at CHA Y, so CHA X
should be carrying only the probe and its holder — **a flat, tiny reject
ratio at every rung**. These two runs are the SAME command, minutes apart:

| rung | `diff` cell, clean run | `diff` cell, contaminated run |
|---|---|---|
| 0 (pressure parked) | 0.0020 | 0.114 |
| 0.5 | 0.0020 | 5.49 |
| 1.5 | 0.0019 | 12.67 |
| 2.5 | 0.0019 | 18.24 |

The contaminated run was already **57× the floor at rung 0**, before the
experiment had done anything at all. Everything else looked healthy: the
probe's p50 agreed to 2 % (117.9 vs 115.7 ns), the achieved bandwidth agreed
to two digits, the purity was 1.0000, and CHA Y tracked the pool 1:1. The only
other symptom was CHA X's insert rate rising instead of falling — which is
what `G8 DIFF` fired on, and which is easy to mistake for a real mechanism.

The cause was a direct `bin/home_interf_probe` invocation that bypassed this
script's locks while another tenant was on the box (rules 7 and 8 in §0).

Read this column on the `same` cells too, where it is *supposed* to rise —
2.64 → 6.30 → 8.72 across the clean alloc ladder. That rise is the pressure
working; a rise on `diff` is somebody else.

After **any** interrupted run, re-check preconditions 1(e) before continuing.

---

## 10. What to report back

1. Which steps ran, and the campaign directory names.
2. The `check_sfb.py` output for each campaign (the gate table and the two
   tables) — paste it, do not summarise it.
3. The three smoke readings from §3.
4. `du -sh` of the copy on `/data` and of the figure directory's `data/`.
5. Anything that printed `REFUSED`, `warn`, or a gate name — verbatim.
6. **Do not** state a conclusion about whether the snoop filter is a
   bottleneck. That reading belongs to the user and to the figure; a
   campaign's job is to produce clean, gate-passing data with its raw samples
   preserved.
