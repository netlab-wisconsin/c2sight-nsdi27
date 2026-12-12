# Python drivers and analysis

[Manual](../README.md) · [Experiment directory](../artifact/docs/experiments/README.md) · [Offline setup](../artifact/docs/start.md)

Use the root artifact runner to regenerate figures. The underlying scripts can read or write campaign directories directly and some historical extractors expect a full research workspace.

| Location | Role |
|---|---|
| [Experiments](experiments/) | Drivers, reducers and adjacent tests. Drivers can launch privileged C probes. Check each experiment's README first. |
| [Bandwidth](bandwidth/) | Common host and device throughput sweeps. |
| [Shared modules](lib/) | Measurement helpers, parsers, plotting conventions and prefetch state handling. |
| [SF replacement](models/sf_replacement/README.md) and [contention](models/sf_contention/README.md) | Offline models with campaign-specific inputs. |
| [Tools](tools/) | Hardware administration and diagnostic helpers. |

Run these from the repository root in the Python environment. They do not launch measurement campaigns.

```sh
python3 python/experiments/cacheline_latency/cacheline_state_lat_sweep.py --selftest
python3 python/bandwidth/bw_sweep.py --selftest
python3 -m pytest python -q
```

Use a normal user account for analysis. The live drivers generally use `log/` for new output. The curated tables in `doc/writing/plots/` and the calibration files under `results/` are inputs to the offline checks. Do not direct a sweep at either directory.
