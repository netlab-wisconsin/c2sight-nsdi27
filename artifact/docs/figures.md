# Figures in Understanding and Profiling CXL.cache Using C²Sight

Use the paper's figure numbers, including appendix Figures 12–14. Some historical scripts refer to earlier numbers. The reference diagrams are in the paper, which is external to this package.

## Running the checks

From the project root with the artifact dependencies installed, run any of these commands.

```sh
python3 artifact/run.py smoke
python3 artifact/run.py figure 11
python3 artifact/run.py all
python3 artifact/run.py verify --expect all
```

Every command checks the registered renderer inputs and the release's `SHA256SUMS` when present. The renderer runs on temporary copies. Set `--output DIR` on each command to keep runs separate or use a writable directory outside a read-only checkout. By default, the runner writes to `output/`.

- `smoke` plans the example query, replays its rejected counter measurements, reduces iMC and RSF data and renders Figure 11. `all` adds the host working set, device, local SF, TOR and replacement analyses and requests all 14 figures.
- `figure N` runs the associated analyses. Some jobs recompute both paths in one pass. Only the requested panels are exported. Static figures record a reference.
- Use `REPORT.md` and `coverage.json` to identify current results. Each run replaces its report and selected files. Unrelated files from earlier runs may remain. Diagnostic logs are under `logs/`.
- `verify` requires a report and checks its version, panels, PDF hashes, labels and summary. It reruns the analyses and compares the JSON and derived tables. Pass `--expect smoke`, `--expect all` or `--expect N` to require a particular run. Use `inputs` to check only the packaged inputs. PDF metadata can vary between runs.

[figures.json](../figures.json) gives each panel's source through its job name. Look up that job in `jobs` for its script, arguments and input files. All paths are relative to the project root. The `pdf` field locates a generated file inside the temporary tree. Inputs include dependencies for companion plots and shared data loaders. The runner selects 29 paper panels and records nine reference entries, counting each unlettered diagram once.

## Reading the results

The full report distinguishes four types of generated panels.

| Label | Count | Interpretation |
|---|---:|---|
| recomputed | 2 | All Figure 11 data columns come from projected primary records. |
| partly-recomputed | 22 | The renderer uses newly reduced fields alongside frozen inputs. See the linked analyses in the [manual](../../README.md). |
| model-from-table | 2 | Figure 12 fits models to the supplied observations. |
| frozen-only | 3 | Figures 6(b), 7(d) and 13(d) use supplied tables. |

A pass checks the renderer exit code, a single PDF page, and the selected labels or values listed in `expected_text`. This does not establish the original hardware measurements, all axis values, visual layout or agreement with every statement in the paper. The separate differential analysis checks the reduction of the iMC data used by Figures 8 and 14.

| Figure | Panels and interpretation |
| --- | --- |
| 1 | CXL.cache substrate diagram, reference only |
| 2 | (a) Logical coherence paths and (b) Intel SPR example, both references |
| 3 | C²Sight architecture, reference only |
| 4 | (a) CHA diagram, reference. (b) Host and device bandwidth versus working set. The device crosses its 256 KiB HMC boundary. Hollow generator-limited device points indicate a lower bound. |
| 5 | Path 1, local Modified holder. (a) Scenario reference, (b) saturation curves and operation table, (c) latency breakdown. |
| 6 | (a) Device latency and bandwidth under a paced host sweep. The inferred HMC miss rate mentioned in the caption is in `h2d_lat_per_op_mean`, without a separate curve. (b) SF evictions and LLC victims. (c,d) Added median latency under SF lookup and allocation pressure. |
| 7 | Path 2, local home. (a) Scenario reference, (b) saturation, (c) latency breakdown, (d) self-load and queue estimates. |
| 8 | Path 2, same and different iMC. (a,b) Uncached reads and (c,d) dirty-line writebacks. Columns vary read and write pressure, respectively. |
| 9 | Path 3, remote Modified holder. (a) Scenario reference, (b) saturation, (c) latency breakdown. |
| 10 | Path 3, (a) lookup and (b) allocation pressure. Both use a 0–30 ns scale. |
| 11 | (a) Median latency versus working set at a fixed offer of 128 million operations/s. The caption mentions bandwidth, but the published panel has only a latency axis. (b) Normalized p95 under load. |
| 12 | (a) Measured eviction probability with deterministic and random replacement predictions. (b) Congruent-line eviction and alternative way predictions. These are model comparisons. |
| 13 | Path 4, remote home. Same panel order as Figure 7. |
| 14 | Path 4, remote home. Same panel order as Figure 8. |

### Measurement details

Saturation curves vary host threads. Device tables use GB/s. The plot keys RdS, RdC, RdO and RdOND mean RdShared, RdCurr, RdOwn and RdOwnNoData. The renderer maps WrInv to Part, WOWrInv to Part-WO, WOWrInvF to Full-WO and ItoMWr to Full-Posted. The partial-write payload is 63 bytes and the full payload is 64 bytes.

Latency charts combine measured end-to-end totals, counter-derived residency estimates, and modeled internal stages. The hypothesis segments and partial-write revisions are part of the inputs. Residuals represent unexplained time. Queue intervals can overlap, and a class-average counter cannot determine how long an individual probe waited.

Figure 11(b) divides each working set's median p95 by its first paced p95. The x coordinate is the target fraction of the corresponding calibration. The script places the unpaced endpoint at 1.30 for display. The unstable 16 MiB series uses the separate mean-ceiling table. Its calibration did not pass the stability gate. Historical axes print MB. The RSF renderer also produces auxiliary sheets in its temporary directory. Their layout warnings appear in `logs/tail.log` alongside the selected p95 panel.
