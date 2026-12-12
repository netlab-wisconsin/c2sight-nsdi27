# Memory controllers, address mapping and controls

[Experiment index](README.md) · [Worked differential](../analysis.md) · [Hardware precautions](../../hardware/README.md)

## Reproduce the controller comparison in Figures 8 and 14

Does added latency follow pressure on the same integrated memory controller (iMC)? Figure 8 uses a local home and Figure 14 a remote home. Keep the timed operation (`probe_dir`) separate from the background traffic (`pressure_dir`). For each combination, compare the same and different iMC arms at matched offered load.

```sh
python3 artifact/run.py smoke
python3 -m pytest -q python/experiments/dram_rw_bwlat/test_reduce_dram_rw_bwlat.py
```

The first command reduces [672 projected base observations](../../raw/imc_base.csv) into `output/differential.json` and renders Figure 11. For the iMC PDFs, use `python3 artifact/run.py figure 8` and `python3 artifact/run.py figure 14`. The [offline test](../../../python/experiments/dram_rw_bwlat/test_reduce_dram_rw_bwlat.py) generates a synthetic CSV from the C headers and checks the full [campaign reducer](../../../python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py).

Read `pressure_dram_gbps` as achieved media GB/s and `delta_latency_ns` as loaded latency minus the interpolated solo baseline. Check for at least two admitted repetitions per plotted point. At 0.95 read pressure, the Path 2 IntraC read comparison should give a 214.1568 ns difference between arms. The projection omits queue passes, so it cannot establish a scheduling policy.

## Trace the result back to the probes

```sh
make imc_pa_map_probe rw_phase0_probe dram_rw_bwlat_probe
```

This only builds the binaries in `bin/`. See the [target definitions](../../../src/experiments/dram_rw_bwlat/module.mk) and [campaign driver](../../../python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py). On the rig, verify the physical address mapping for the current boot and topology, match the distribution across home agents, and use controller CAS counts to check the actual direction of traffic. A cached store can also cause a read. The separate CHA bottleneck investigation implements the legacy InterC comparison only. Treat its other placements as proposed work.

## Experiment directory

| Question or task | Host code | Drivers and analysis |
| --- | --- | --- |
| Cross timed access and background traffic directions | [dram_rw_bwlat](../../../src/experiments/dram_rw_bwlat/README.md) | [dram_rw_bwlat](../../../python/experiments/dram_rw_bwlat/README.md) |
| Compare with the earlier read probe | [dram_bwlat](../../../src/experiments/dram_bwlat/README.md) | [dram_bwlat](../../../python/experiments/dram_bwlat/README.md) |
| Infer physical address to controller mapping | [imc_pa_mapping](../../../src/experiments/imc_pa_mapping/README.md) | [imc_pa_mapping](../../../python/experiments/imc_pa_mapping/fit_imc_map.py) |
| Test the address to home agent hash | [cha_hash_verify](../../../src/experiments/cha_hash_verify/README.md) | [cha_hash_verify](../../../python/experiments/cha_hash_verify/check_cha_hash_verify.py) |
| Compare single and spread CHA placements | [cha_imc_bottleneck](../../../src/experiments/cha_imc_bottleneck/README.md) | [cha_imc_bottleneck](../../../python/experiments/cha_imc_bottleneck/reduce_cha_imc_bottleneck.py) |
| Compare related and unrelated interference at home | [home_interference](../../../src/experiments/home_interference/README.md) | [home_interference](../../../python/experiments/home_interference/quicklook.py) |
| Study in-memory directory traffic | — | [gdir_bw_lat](../../../python/experiments/gdir_bw_lat/reduce_gdir.py) |
| Characterize non-temporal host writes | [host_ntw](../../../src/experiments/host_ntw/README.md) | [host_ntw](../../../python/experiments/host_ntw/README.md) |
| Drive device memory from host cores | [host_hdm_bw_lat](../../../src/experiments/host_hdm_bw_lat/README.md) | [host_hdm_bw_lat](../../../python/experiments/host_hdm_bw_lat/README.md) |
| Alternate ownership of a device memory line | [hdm_coherence](../../../src/experiments/hdm_coherence/README.md) | [hdm_coherence](../../../python/experiments/hdm_coherence/hdm_pingpong_sweep.py) |
| Decompose Host Bias demand latency | [hdm_host_bias_breakdown_refresh](../../../src/experiments/hdm_host_bias_breakdown_refresh/README.md) | [hdm_host_bias_breakdown_refresh](../../../python/experiments/hdm_host_bias_breakdown_refresh/README.md) |
| Compare host and device access to held lines | — | [hdm_host_bias_saturation](../../../python/experiments/hdm_host_bias_saturation/README.md) |
| Observe Host Bias transactions | [hdm_host_bias_tap](../../../src/experiments/hdm_host_bias_tap/README.md) | [hdm_host_bias_tap](../../../python/experiments/hdm_host_bias_tap/README.md) |
