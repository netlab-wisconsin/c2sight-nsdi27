# H04 · Paired device reads on the evaluation machine

[Manual](../../README.md) · [Hardware limits](README.md) · [Paper comparison](../docs/device.md)

**Do not run privileged commands on your workstation or as an automated agent.** This exercise requires an exclusive, already integrated two-socket testbed. It changes prefetch and uncore settings and issues FPGA reads to host DRAM. Preparation writes host cache lines. No Device Bias, HDM targets, device writes, FPGA programming or automatic resets belong to this exercise. Concurrent host access during Device Bias can reset the server.

## Reviewer instructions

1. You can inspect the plan locally with the first command below. This is safe offline and does not reserve the machine.
2. For a live run use the access and scheduling instructions supplied privately through the review system. Request H04 with a time window in UTC if a reservation is needed. Do not send personal information, public keys or account credentials in a public issue. If a session is unavailable, report H04 as untested.
3. In your reserved session use the site's restricted launch procedure for the fixed plan. The operator prepares the machine and handles privileged execution. Inspect the plan, request a fresh run and obtain read-only access to its sanitized results. Use the second command below from the checkout with the supplied result directory. It only reads files. Compare your medians and the sign of the differences with the table below. Never substitute the distributed saved records for a new run.

```sh
python3 python/experiments/device_op_saturation/run_device_op_saturation.py --phase review --dry-run
python3 artifact/review_reads.py "${RUN_DIR:?set to the supplied result directory}"
```

The dry run describes 24 cells. Two paths, two read hints and two placements each have three repetitions. Each cell uses two ports and 50 passes over newly prepared lines. The JSON keeps the original `DOS.paths` identifiers. The selected cells took a combined 78 seconds in the historical campaign. Allow additional time for preparation, checks and handoff. The new hardware route still needs an operator trial.

| Path and placement | Saved RdCurr (GB/s) | Saved RdShared (GB/s) |
|---|---:|---:|
| P1 shard | 50.58 | 8.61 |
| P1 split | 32.76 | 8.25 |
| P3 shard | 50.49 | 8.55 |
| P3 split | 28.77 | 8.21 |

A valid run needs all 24 complete records, consistent raw counters and ledger, eight valid groups, successful restoration checks and an unchanged management event log. The verifier reuses the original admission logic and calculates fresh throughput. A zero exit confirms these checks. It does not test exact equality with saved speeds or certify the loaded image. Report an unexpected sign or magnitude even if the verifier succeeds. A placement comparison also changes window size. This exercise does not validate every cache state, PMON, CLST or latency decomposition claim.

## Operator preparation and acceptance

Use a dedicated, operator-controlled Git clone at the reviewed commit with no writable paths, executable files or configuration supplied by the reviewer. Keep private logs and any access gateway outside the distributed tree. Use a lab-approved anonymous review channel and an expiring, restricted session. Never grant an unrestricted privileged shell. Keep private access instructions and credentials out of the repository. If identifying access records are unavoidable, coordinate with the AEC chairs in advance and do not consult those records to identify reviewers.

- Reserve the lab rig and verify [CPU placement, counters and PF1](host.md) and the [loaded FPGA image and address routing](fpga.md). The reference PF1 reports Intel 8086:0ddb on node 1. Its address and IDs alone cannot identify a compatible bitstream. Check both ports and the absence of conflicting traffic, including jobs in other checkouts.
- Use the reference topology with holder CPUs 0–15 on node 0 and 32–47 on node 1. The split window needs eight free 2 MiB huge pages per CPU node. Ensure the MSR, PCI, NUMA and management tools are available and the unrelated workloads have been stopped. The driver uses the existing shared lock at `log/gdir_bw_lat/.rig.lock` under the operator checkout. Provision the same lock inode used by all campaigns. Never create an independent lock for a second checkout.
- Build `bw_run` using the [host prerequisites](../docs/development.md). Verify the dedicated clone, binary and hardware settings before elevation. Set `BDF` to the operator-verified full address. The following check reads OS metadata and checks tool availability. It never opens MMIO or MSRs. An empty issues list is necessary but does not certify the hardware.

```sh
make -j4 bw_run
driver=python/experiments/device_op_saturation/run_device_op_saturation.py
python3 "$driver" --phase review --check-review-host --bdf "${BDF:?verify PF1}"
python3 "$driver" --phase review --dry-run --bdf "$BDF"
```

Only after those checks, a successful private rehearsal and exclusive reservation may reviewers use the live service. For the rehearsal and each requested collection the authorized lab operator runs the following in the prepared clone. Use a unique directory on every attempt. The reference driver requires the site's privileged execution environment. Do not elevate a reviewer-controlled interpreter or copy of the software.

```sh
RUN_DIR="log/device_op_saturation/review-$(date -u +%Y%m%dT%H%M%SZ)"
python3 "$driver" --phase review --bdf "${BDF:?verify PF1}" --out "$RUN_DIR"
python3 artifact/review_reads.py "$RUN_DIR"
```

Verify all exits, inspect both idle ports and confirm platform settings after the run. On failure stop, preserve operator logs privately and follow the [stop conditions](README.md). A graceful stop uses a file named `STOP` in the run directory. Partial output fails acceptance. Do not automate retries. A reset or a failure to restore settings requires operator inspection before another reservation.

From the operator checkout create a fresh, private handoff directory. The [verifier](../review_reads.py) exports only the required matrix, status, restoration, counter and ledger fields. It drops the original command lines, paths, hostnames and management logs, then checks the copy against the original. Review the result before granting the session read-only access to that directory. Never grant access to the raw campaign directory. Validate a full session from the reviewer side before claiming access is ready.

```sh
python3 artifact/review_reads.py "$RUN_DIR" --export "${HANDOFF:?choose a new private path}"
python3 artifact/review_reads.py "$HANDOFF"
```
