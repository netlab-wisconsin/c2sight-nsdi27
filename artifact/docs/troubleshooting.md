# Troubleshooting

[Manual](../../README.md) · [Installation](start.md)

| Symptom | Action |
|---|---|
| venv reports that ensurepip is unavailable | Use the fallback installation in the [manual](../../README.md). Without pip inside the venv, run checks with `python3.12 -m pip --python .venv check` from outside the venv. |
| Missing plotting module or PDF reader | Activate the environment used for installation. Run `python -m pip check` and install the lock file through the same interpreter. |
| Checksum or numeric comparison fails | Re-extract the archive to an empty directory and check its outer digest. Avoid re-freezing data or editing expected values in place. |
| No previous report found | `verify` requires a matching coverage report. For input checks alone use `python artifact/run.py inputs`. Run `smoke` or `all` and pass that output directory to `verify`. |
| A plot job fails | See its entry in `coverage.json` and the corresponding job in `logs/`. Use a writable temporary directory and allow Matplotlib to build a font cache. |
| Static reference reported | The panel is explanatory. Its diagram is in the external paper. |
| A hardware command reports missing permissions, an incompatible image or a stale calibration | Stop. Read the [hardware guide](../hardware/README.md). These conditions do not require changes to run offline analysis. |
