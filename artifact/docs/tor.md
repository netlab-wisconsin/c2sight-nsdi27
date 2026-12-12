# Read residency and host throughput · Figures 5, 7, 9 and 13

Run `python artifact/tor.py` from the repository root for the JSON comparison.
The figure runner also writes `tor.json` and three derived CSVs in its output
tree. Every replaced numeric field must match the frozen value at its recorded
precision. Run `python -m pytest -q artifact/test_tor.py` for failure cases.

## Requester TOR

`raw/tor_reads.csv` contains three repeats per device read and path from
`rdcurr_matched_20260916` and `v2_matched_20260903`. All 24 must pass the
recorded requester, latency, CHA, clock and reject checks. The device's
PRQ_NON_IOSF events were measured on S1, CHA 15, with a 16-address bucket
and matched idle subtraction. For each repetition divide occupancy by
inserts and by 2.3 cycles/ns. Round to 0.001 ns and take the median and
extrema over repeats.

| Median requester residence (ns) | Path 1 | Path 2 | Path 3 | Path 4 |
|---|---:|---:|---:|---:|
| RdCurr | 56.526 | 101.535 | 138.252 | 151.326 |
| RdShared | 64.843 | 111.613 | 197.526 | 162.170 |

The two `tor_residency.csv` copies replace `R_req_ns`, `R_req_lo_ns`,
`R_req_hi_ns`, `ins_req` and the median of the run's end-to-end medians
(`e2e_ns`) for these rows. The figure's reference totals, model segments,
other opcodes, snoop and home counters remain frozen. The longer residence
on Path 3 coincides with a remote modified holder. These class counters
cannot isolate transfer time from queueing or other overlapping work.
The two opcodes were captured on different dates.

## Host self-load

`raw/tor_host.csv` contains 324 read repetitions from the September 4 rev2
campaign. The S1 host accesses S1 DRAM locally or S0 DRAM across sockets.
Each of 12 nonzero thread counts has three repeats per counter group.
Both arms include ingress, occ, tor_drd and tor_own. The remote arm adds
torq_remote. The recorded valid flag agrees with the solo probe threshold
of 0.9 L3 misses per line throughout this read subset. Eight repeats fail.
Pool the 316 accepted rates within each arm and thread count. The saved
rate includes the probe and uses elapsed seconds in the two-second
measurement window. No uncore frequency conversion applies.

For `host_selfload.csv`, recompute `reps`, the median in GiB/s rounded to
four decimals as in the original summary, then convert that median and
the observed extrema to decimal GB/s by multiplying by 1.073741824 and
rounding to four decimals. At 31 workers the local median is 134.2989 GB/s
(12 repeats) and the remote median is 96.0059 GB/s (15 repeats). The
difference compares separate runs with different counter coverage.
CAS metrics, occupancy group counts, writes and the separate queue plots
remain frozen. The host and device measurements use separate workloads.

## Provenance

The inputs are projections of per-repeat result tables. Individual timing
samples, hardware state checks and original PMON windows are outside this
replay. `raw/tor_sources.json` records the acquisition revisions and SHA-256
digests for each result and manifest. Maintainers with the original logs
can run `python artifact/project_tor.py NEW_DIRECTORY` from the research
checkout and compare all three files with `artifact/raw/`. Projection also
checks host source digests against the original saturation provenance.
