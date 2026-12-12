# `hitme_bwlat` — HitMe hit latency versus HitMe turnover rate

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Fix a host-DRAM physical address whose home is **socket 0**, and fix its home
slice to one **S0 CHA X**. Drive real HitMe hits on that CHA at a rising rate,
and ask what happens to the added latency of a *single* HitMe hit arriving from
two different requesters:

| name | requester | path |
|---|---|---|
| `InterC`  | a pinned socket-1 core | S1 core → UPI → S0 CHA X |
| `InterCD` | the CXL device          | device → CXL into S1 → UPI → S0 CHA X |

and whether the two curves separate when the load sits on the **same** home CHA
as the probe versus a **different** S0 CHA.

The `D` in `InterCD` is the device/CXL hop. It is **not** a directory miss —
this experiment has no directory-miss probe (see blind spots).

Why the experiment is bandwidth-shaped rather than a latency cut: on this idle
two-socket box a HitMe hit is count-real and **latency-neutral**. The home
broadcasts the snoop opportunistically (OSB) in parallel with the directory
read, so the directory never gates and the hit buys nothing. OSB is
opportunistic, so it is exactly the mechanism expected to back off under
contention — which is only visible with the path loaded.

## How to run it

The rig is a singleton — the FPGA **and** the CHA PMON. `plat_cha_program()`
rewrites all 64 boxes on **both** sockets, so "I'll use another CHA" is not
isolation. Check `ps` first (truncate names to 15 characters — `comm` is 15
bytes), and check `rdmsr -a 0x1a4` for a leaked `0x2f`.

```bash
# Phase 0 — the probe-path oracle. Nothing downstream is interpretable
# until both paths pass this.
sudo ./bin/hitme_bwlat_probe --phase 0 \
     --paths InterC,InterCD --construct flush --banks 3 \
     --map-in log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt \
     --out-dir log/hitme_bwlat/$(date +%Y%m%d_%H%M%S)_p0

# Phase 1 — what turnover rate can the generator actually hold?
sudo ./bin/hitme_bwlat_probe --phase 1 --pairs-ladder 1,2,4,8,12 \
     --map-in <same> --out-dir log/hitme_bwlat/<ts>_p1

# Phase 2 — the formal matrix, with the ceiling Phase 1 measured
sudo ./bin/hitme_bwlat_probe --phase 2 --ceiling-mops <from phase 1> \
     --rates parked,0.25,0.5,0.75,1.0,unpaced --reps 5 \
     --map-in <same> --out-dir log/hitme_bwlat/<ts>_p2
```

Python driver (rig lock, prefetcher bracketing, phase chaining, resume):
`python/experiments/hitme_bwlat/run_hitme_bwlat.py`.

Everything needs root (MSR, `/proc/self/pagemap`, `mlock`) and one free 1 GiB
hugepage on the home node. `InterCD` additionally needs the BAR armed:
`sudo setpci -s 0000:bd:00.1 COMMAND=0x006`.

Exit status: `0` all gates passed, `2` at least one gate failed (the rows are
still written with `admitted=0`), `1` refused before measuring.

## Known blind spots

1. **The load is a turnover mixture, not one lever.** A HitMe entry is left
   only when a remote request was answered by a data forward, so allocation and
   consumption cannot be varied independently by this generator. The honest
   name is *turnover pressure*; neither "allocation pressure" nor "lookup
   pressure" may be claimed from these curves.
2. **The probe is a pre-registered STALE hit, not a live-owner forward.** It
   includes the useless snoop the stale entry authorises and its no-data
   response. It is not the same event as a hit on an entry whose holder really
   has the line.
3. **On the `same` arm, the probe's own hit purity cannot be measured under
   load.** A probe hit and a pressure hit at CHA X are the same event to the
   counter, so no subtraction separates them. `G_PROBE_HIT` is therefore frozen
   in Phase 0 with the pressure parked and carried forward; the `diff` arm's
   loaded window is the control that shows it survives the load.
4. **The two estimators are different.** `InterC` is a host TSC bracket around
   one load; `InterCD` is the traffic generator's own task cycle count. Compare
   each curve against its own matched solo — never one panel's absolute
   latency against the other's.
5. **No directory-miss control.** Without one, a knee cannot be attributed to
   the HitMe tag RAM, the hit read-out, or any particular internal port. What
   the curves describe is the whole HitMe-hit request path.
6. **The backing memory controller is a balance gate, not an axis.** CHA id and
   controller selection share address bits, so a CHA reaches only half the
   controllers and IMC cannot be an independent placement axis here.
7. **One topology only:** device on socket 1, home fixed on socket 0. The
   reverse placement needs its own arm.
8. **Added latency is not internal service time.** Do not read queue depths off
   these curves.
