# First offline run

[Manual](../../README.md) · [Troubleshooting](troubleshooting.md) · [Next steps](figures.md)

Use the environment in the root README. If working from an archive, first run `sha256sum -c --quiet SHA256SUMS` at its root. The smoke check is intended to take under 30 minutes including setup. It reads the registered files, checks selected rounded values, recomputes the controller-pressure comparison and renders the RSF working-set and tail plots.

| File under the output directory | What to inspect |
|---|---|
| `REPORT.md` | Analysis and panel status with local links |
| `query.json` | A valid plan with two inadmissible PMON cells |
| `rsf.json` | Normalized p95 and the separate 16 MiB modes |
| `derived/` | Renderer tables including the recalculated fields |
| `coverage.json` | The current invocation's panel status, hashes and error messages |
| `differential.json` | The 672 inputs, 646 admitted observations and 224 reduced points for Figures 8 and 14 |
| `figure-11/` | Two one-page PDFs for the working-set sweep and normalized p95 |
| `logs/` | Diagnostic output from each plot script |

The default output directory is `output/`. Supply a fresh `--output DIR` for each run that you want to keep. Use the same path for verification. In a read-only checkout choose a writable path outside the tree.

## Container recipe

Build from the root. The image runs the offline checks as a non-root user. Mount a writable output directory if you want the results to survive container removal.

```sh
docker build -f artifact/Dockerfile -t c2sight-local .
mkdir -p output
docker run --rm --network none --user "$(id -u):$(id -g)" -v "$PWD/output:/out" c2sight-local smoke --output /out
docker run --rm --network none --user "$(id -u):$(id -g)" -v "$PWD/output:/out" c2sight-local verify --expect smoke --output /out
```

The package was verified with native Python. The container recipe is provided for convenience and needs separate validation on a Docker-enabled host.
