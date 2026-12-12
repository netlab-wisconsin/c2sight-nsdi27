# C²Sight · NSDI ’27 artifact

*Understanding and Profiling CXL.cache Using C²Sight* studies coherence on a dual-socket Sapphire Rapids host with a Type-2 FPGA endpoint. The offline exercise lets you change a query, examine rejected counter measurements, recompute selected paper results and compare models using saved observations.

For a quick check, choose the local agent or manual instructions below. For a new measurement on the lab FPGA, see the optional [H04 supervised SSH exercise](artifact/hardware/review.md).

## Getting Started Instructions

Allow 30 minutes for installation and the quick check. Use Linux x86-64, Python 3.12, venv, pip and GNU coreutils. Network access is needed only for packages missing from the local cache. Work unprivileged in a fresh extraction. The renderer loads the bundled Inter Medium font without installing it. The offline path needs no device, compiler, original logs or external service.

**Do not run hardware collection, program the FPGA, change bias or use elevated privileges during the offline evaluation.** Concurrent host access in Device Bias can reset the server. Consult the accepted paper supplied with the review materials for the reference diagrams.

### Option A · Local agent

If review rules permit, open the extracted root in a local agent and give it this instruction.

> Follow “Manual run” and “Full evaluation” in README.md. Use a fresh local environment. Use the network only for dependency installation if permitted. Never upload files, change inputs or expectations, use elevated privileges or run hardware commands. Skip the optional compiler checks. Use the documented fallback if ensurepip is missing. On any other error stop and report the failed command, exit code and local log. Check the expected counts, query rejection, iMC contrast and RSF ratios. Report the platform, elapsed time, results, mismatches and paths to REPORT.md. Separate measurements reduced from saved records, model fits, frozen data, external diagrams and untested hardware. Do not claim fresh measurements.

### Option B · Manual run

If supplied, verify the sidecar with `sha256sum -c <archive>.sha256` beside the archive. Start a shell at the extracted root. The evaluation repository and release archive include `SHA256SUMS`. In a development checkout without it, omit those commands.

```sh
sha256sum --check --quiet SHA256SUMS
python3.12 -m venv .venv
.venv/bin/python -m pip install -r artifact/requirements.lock
```

If venv reports missing ensurepip, use this alternative with a system pip supporting `--python`. It installs into the isolated environment.

```sh
python3.12 -m venv --without-pip .venv
python3.12 -m pip --python .venv install -r artifact/requirements.lock
```

After either installation run the following from the same directory.

```sh
. .venv/bin/activate
python artifact/run.py smoke --output output/smoke
python artifact/run.py verify --expect smoke --output output/smoke
```

Expect 92 registered inputs, 30 numeric checks, three analyses, two Figure 11 PDFs and zero failed panels. Open `output/smoke/REPORT.md`. In `query.json` the plan succeeds but both cells fail the duration gate. This is the expected rejection. In `differential.json` inspect `read_probe_at_0.95` → `path2/read/IntraC` → `same_minus_other_ns` for **214.1568 ns**. In `rsf.json` the unpaced p95 ratios at 20 and 28 MiB round to **1.26 and 1.33**. See [setup and output files](artifact/docs/start.md) and [troubleshooting](artifact/docs/troubleshooting.md).

## Detailed Instructions

### Full evaluation

Keep the virtual environment active. Allow a few minutes on a workstation. Each command must exit successfully.

```sh
python artifact/query.py --pair S1.S0_M.CXL_R-shared S1.S0_E.CXL_R-shared
python artifact/run.py all --output output/full
python artifact/run.py verify --expect all --output output/full
sha256sum --check --quiet SHA256SUMS
```

The changed query selects D020 and D026. Expect **8 analyses, 29 passing panels, 9 references and 0 failures**. Inspect `output/full/REPORT.md` and `coverage.json`. Each analysis has a JSON result. The 20 tables under `derived/` feed the renderers. Some columns remain frozen. A passing PDF check confirms the page and selected labels. Inspect the plots and read the scope of each comparison before drawing conclusions.

To isolate one figure, replace 8 in both commands with its paper number (1–14).

```sh
python artifact/run.py figure 8 --output output/f8
python artifact/run.py verify --expect 8 --output output/f8
```

### Paper and experiment directory

| Paper | Task | Expected evidence and limits |
|---|---|---|
| §3, Table 1, Algorithm 1 | [Change one field and replay PMON](artifact/docs/query.md) | Four saved cells fail admission. Uncovered pairs return missing data. Live state validation needs the platform. |
| §4.1, Fig. 4 | [Working-set sweep](artifact/docs/analysis.md) | 48 host points from 144 records. Device bandwidth stays frozen at 8.1 GB/s on both paths at 16 MiB. |
| §4.2, §4.6, Figs. 5, 9 | [Device reads](artifact/docs/device.md) | 24 repetitions. P1 RdCurr and RdShared give 50.6 and 8.6 GB/s. The supplied §4.2 text gives 49.9 and 8.2. |
| §4.3, §4.6, Figs. 6, 10 | [Local snoop filter](artifact/docs/sf.md) | 13 knee points and 64 host-pressure points. Compare matched and different CHA. Figure 6(b) uses frozen counters. |
| §4.2–4.7, Figs. 5, 7, 9, 13 | [TOR and host reads](artifact/docs/tor.md) | Eight requester comparisons and 316 admitted host repetitions. Other intervals and modeled stages have separate sources. |
| §4.5, §4.7, Figs. 8, 14 | [iMC differential](artifact/docs/analysis.md) | 672 base cells, 646 admitted, 224 groups, 220 plottable. Compare same versus neighboring controller. |
| §4.8, Fig. 11 | [Remote snoop filter](artifact/docs/rsf.md) | Five tables from 1,060 cells. The 16 MiB calibration is unstable. |
| Appendix A.3, Fig. 12 | [Replacement hypotheses](artifact/docs/analysis.md) | Compare fits and 11 conflict strengths. K=1 evicts 198 of 800. |
| Tables 2–4 and Appendices A.4–A.6 | [Component map](artifact/components.csv) · [Numeric checks](artifact/claims.csv) | Check the ABI, mapping fixture, PMON and CLST sources. The frozen HitMe table gives 0.949 vs 0.001 lookups per operation. |

Use the [evaluation checklist](artifact/docs/checklist.md) for E01–E17, the [figure guide](artifact/docs/figures.md) for every panel, including the nine paper references, and the [experiment index](artifact/docs/experiments/README.md) for the C probes, drivers and analysis code.

### Optional compiler checks

Install GNU Make, GCC, NUMA and Zstandard development headers separately. From the activated shell run the following.

```sh
make -j4 artifact-check
python artifact/query.py --check-c
```

Expect 11 C checks and 175 Python tests to pass. The C planner should agree with the two preparation sequences. Some mock device tests intentionally print errors. Check exit codes and the pytest summary. See [development](artifact/docs/development.md) for the broader host regression suite.

### Hardware and distribution

The optional [H04 hardware exercise](artifact/hardware/review.md) covers the paired device reads in Figures 5 and 9. Inspect the 24-cell plan offline. For a fresh measurement, request a 30-minute UTC slot through HotCRP. Use the private two-hop SSH configuration to request the run, check progress and download the sanitized measurements. A lab operator handles privileged execution. Verify the results locally by hand or with a permitted local agent.

The authors completed a live 24-cell run and separately verified delivery through the lab gateway using those results. Off-campus access remains untested. The offline workflows never start a hardware session.

Fresh measurements require the [host and FPGA setup](artifact/hardware/README.md). The package includes monitor RTL and host software. It excludes vendor IP, the full FPGA project, bitstream, access credentials and the complete timing corpus. Offline runs cannot validate live cache states or independently establish all proposed mechanisms. See [distribution scope](THIRD_PARTY_NOTICES.md).
