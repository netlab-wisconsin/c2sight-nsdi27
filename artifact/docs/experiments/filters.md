# Snoop filters and HitMe

[Experiment index](README.md) · [Figure guide](../figures.md) · [Hardware precautions](../../hardware/README.md)

For Figure 6, vary host pressure and look for device misses alongside local snoop filter (SF) evictions and last-level cache victims. For Figure 10 and Appendix A.6, keep the same caching and home agent (CHA) for the test line. Compare lookup traffic with allocation traffic using their own event rates. An entry can save a directory lookup without removing that much end-to-end latency if snoops run in parallel.

## Inspect the remote snoop filter in Figure 11

Does a working-set increase affect remote access to host-managed device memory (HDM) specifically? The [four-path probe](../../../src/experiments/rsf_ws_bwlat/README.md) contrasts `s0_hdm` with local HDM access and local and remote host DRAM. These are host requests. The probe requires NUMA placement and counters on a live system, but needs no traffic-generator access.

```sh
python3 artifact/run.py figure 11
make rswb_plan_test
python3 -m pytest -q python/experiments/rsf_ws_bwlat/test_reduce.py
```

Look for two panels in `output/figure-11/` and check `output/coverage.json`. The reducer tests use synthetic inputs. Build the required helper before running the tests.

- Panel (a) uses the [fixed-rate table](../../../doc/writing/plots/mod_rsf/ws_bwlat/data/ws_fixed_r128.csv). Compare median latency in ns at 128 million operations/s. The panel has no bandwidth axis.
- Panel (b) uses [relative loads](../../../doc/writing/plots/mod_rsf/ws_bwlat/data/relative_load.csv). Divide each working set's median p95 by its first paced p95. A ratio of 2 means twice that baseline. The x axis uses each series' own ceiling. The unpaced point at 1.30 is a display convention. The 16 MiB calibration failed stability and uses a [separate mean ceiling](../../../doc/writing/plots/mod_rsf/ws_bwlat/data/relative_load_16mb_mean.csv).

A capacity change alone does not identify replacement policy. Figure 12 compares measured eviction probabilities with candidate models. Preserve the starting occupancy protocol and physical address congruence when repeating those comparisons.

## Experiment directory

| Question or task | Host code | Drivers and analysis |
| --- | --- | --- |
| Probe host directory entries and HitMe sets | [host_directory](../../../src/experiments/host_directory/README.md) | [host_directory](../../../python/experiments/host_directory/hitme_dir_probe.py) |
| Identify host tracking of device-held lines | [device_tracking](../../../src/experiments/device_tracking/README.md) | [device_tracking](../../../python/experiments/device_tracking/pressure_scan.py) |
| Infer device cache index bits and associativity | [dcoh_geometry](../../../src/experiments/dcoh_geometry/README.md) | [dcoh_geometry](../../../python/experiments/dcoh_geometry/analyze_geometry.py) |
| Count device lines congruent in a host SF set | [dcoh_set_assoc](../../../src/experiments/dcoh_set_assoc/README.md) | [dcoh_set_assoc](../../../python/experiments/dcoh_set_assoc/analyze_assoc.py) |
| Apply simultaneous host and device pressure | [sf_cliff_two_sided](../../../src/experiments/sf_cliff_two_sided/README.md) | [sf_cliff_two_sided](../../../python/experiments/sf_cliff_two_sided/README.md) |
| Investigate device acknowledgments on eviction | [sf_evict_ack](../../../src/experiments/sf_evict_ack/README.md) | [sf_evict_ack](../../../python/experiments/sf_evict_ack/analyze.py) |
| Measure local directory service under load | — | [ldir_bw_lat](../../../python/experiments/ldir_bw_lat/README.md) |
| Separate lookup and allocation pressure | — | [ldir_sf_busy](../../../python/experiments/ldir_sf_busy/README.md) |
| Test remote tracking and sharing with the local SF | [remote_sf](../../../src/experiments/remote_sf/README.md) | [remote_sf](../../../python/experiments/remote_sf/README_python.md) |
| Measure eviction with congruent lines | [rsf_congruent_geometry](../../../src/experiments/rsf_congruent_geometry/README.md) | [rsf_congruent_geometry](../../../python/experiments/rsf_congruent_geometry/analyze_rsf_geom.py) |
| Target one home CHA's remote filter | — | [rsf_bwlat](../../../python/experiments/rsf_bwlat/README.md) |
| Sweep working set and relative load | [rsf_ws_bwlat](../../../src/experiments/rsf_ws_bwlat/README.md) | [rsf_ws_bwlat](../../../python/experiments/rsf_ws_bwlat/README.md) |
| Vary HitMe turnover | [hitme_bwlat](../../../src/experiments/hitme_bwlat/README.md) | [hitme_bwlat](../../../python/experiments/hitme_bwlat/README.md) |
| Compare allocation and lookup on socket 1 | [hitme_s1_batch](../../../src/experiments/hitme_s1_batch/README.md) | [hitme_bwlat_s1_batch](../../../python/experiments/hitme_bwlat_s1_batch/reduce_hs.py) |
| Compare forwarding with and without a HitMe entry | — | [fwd_hitme_breakdown](../../../python/experiments/fwd_hitme_breakdown/README.md) |
| Test snoop broadcast under directional UPI pressure | [osb_upi_bwlat](../../../src/experiments/osb_upi_bwlat/README.md) | [osb_upi_bwlat](../../../python/experiments/osb_upi_bwlat/README.md) |
