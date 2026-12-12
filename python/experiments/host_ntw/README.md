# Host NT writes

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Four-path paired full/partial campaign:
design.
NTWF writes all64 bytes; NTW writes only low32. Both advance by64 bytes.
The older Path1/2 runner calls full64 "NTW"; do not silently combine its labels.

```sh
make host_ntw_probe bw_run
python3 -m pytest tests/unit/test_path1234_ntw.py -q
python3 python/experiments/host_ntw/run_path1234_ntw.py --dry-run --out /tmp/ntw1234_plan
sudo python3 python/experiments/host_ntw/run_path1234_ntw.py --out log/path1234_host_ntw/NEW_STAMP
python3 python/experiments/host_ntw/reduce_path1234_ntw.py log/path1234_host_ntw/NEW_STAMP
```

Use `--resume` with the same campaign after an interruption; binary/spec hashes
must match. Validated calls are reused, invalid/short attempts are retained.
The runner takes the shared rig lock and restores as-found prefetch MSRs.
Do not run another hardware experiment concurrently.

`summary.csv` contains accepted performance calls, `all_attempts.csv` includes
pilots and short-duration attempts, `groups.csv` keeps fence/window profiles
separate, `eight_corners.csv` reports latency and matched-window best-observed
BW. Range bars span all independent repetitions; unstable groups are retained
and flagged. Active BW excludes state rebuilding; wall payload BW includes it.
Legacy `bw.csv` notes `rep_wall_gbs` is line-equivalent throughput; the new
reducer's `wall_payload_gbs` accounts for partial payload correctly.
