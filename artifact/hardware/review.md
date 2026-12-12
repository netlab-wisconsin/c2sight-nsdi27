# H04 · Paired device reads on the evaluation machine

[Manual](../../README.md) · [Hardware limits](README.md) · [Paper comparison](../docs/device.md)

**Do not run privileged commands on your workstation or as an automated agent.** This exercise requires an exclusive, already integrated two-socket testbed. It changes prefetch and uncore settings and issues FPGA reads to host DRAM. Preparation writes host cache lines. No Device Bias, HDM targets, device writes, FPGA programming or automatic resets belong to this exercise. Concurrent host access during Device Bias can reset the server.

## 1. Inspect the plan offline

From the artifact root, run this command without privileges. It only prints JSON. It does not reserve the machine or issue device requests.

```sh
python3 python/experiments/device_op_saturation/run_device_op_saturation.py --phase review --dry-run
```

Expect 24 measurements. The plan combines two paths, two read hints and two placements with three repetitions each. Each measurement uses two ports and 50 passes over newly prepared lines. The case IDs retain the original `DOS.paths` prefix.

## 2. Reserve a supervised run

Request **H04** through HotCRP and suggest a 30-minute UTC window. The operator confirms availability and sends the connection package and its SHA-256 digest privately. If a session is unavailable, record the live exercise as untested. The offline evaluation can proceed independently.

Institutional systems may record source IP addresses, connection times and public key fingerprints. The AEC chairs have been notified. Follow their privacy guidance and contact them before connecting if you have concerns. Do not use a personal account or a previously used key. Keep credentials out of issues, agent sessions and reports.

For the SSH steps, use a local terminal with OpenSSH, GNU coreutils and tar. Start at the artifact root. Keep the same shell throughout. Make a private directory outside the checkout and create a fresh key without an identifying comment.

```sh
umask 077
ARTIFACT_ROOT="$PWD"
H04_SESSION=$(mktemp -d)
cd "$H04_SESSION"
ssh-keygen -t ed25519 -C '' -f ./h04_key
pwd
```

Share **only the public key** in `h04_key.pub` through the agreed private channel. Keep `h04_key` on your computer. Save the supplied `h04-reviewer-private.tar.gz` in the directory printed above. Compare the following digest with the one received privately. Stop on any mismatch.

```sh
sha256sum h04-reviewer-private.tar.gz
```

## 3. Connect through the gateway

Extract the verified package. Inspect `client.conf` and `known_hosts` before using them. The configuration connects through a restricted lab gateway to the evaluation server and checks both server keys. Run the SSH commands from this directory because the configuration uses relative paths. If either host key check fails, stop and contact the operator through HotCRP.

```sh
tar -xzf h04-reviewer-private.tar.gz
cat client.conf known_hosts
```

During the confirmed window, define the helper and compare the remote plan with the local plan. Check the case IDs, path, read hint, placement and repetition count before requesting a run.

```sh
h04_session() { ssh -F ./client.conf -T h04-rig "$@"; }
h04_session plan
```

```sh
h04_session request
h04_session status
```

The first request queues one fixed experiment. Repeating it in the same slot returns the current state. The operator checks the machine, starts a fresh run, verifies restoration and releases a sanitized export. Check `h04_session status` again after a few minutes. The status progresses from `queued` to `running` to `ready` followed by a SHA-256 digest. There is no interactive shell. If a run stops, report the failed step via HotCRP and omit personal paths and connection details.

## 4. Download and verify the measurements

Once the status is `ready`, download the result. Compare its SHA-256 digest with the one from `status`. Stop on any mismatch.

```sh
h04_session fetch > result.zip && sha256sum result.zip
```

Extract into a separate private directory. The ZIP contains 50 files under `measurement`. The verifier only reads local files.

```sh
H04_RESULTS=$(mktemp -d)
python3 -m zipfile -e result.zip "$H04_RESULTS"
RUN_DIR="$H04_RESULTS/measurement"
cd "$ARTIFACT_ROOT"
python3 artifact/review_reads.py "$RUN_DIR"
```

If review rules permit a local agent, give it the artifact and only the extracted `measurement` directory. Keep the SSH session directory private. Use the following prompt.

> Run `python3 artifact/review_reads.py` with the supplied measurement directory as its argument. Work offline without privileges. Report the exit code, cell count, both medians and the sign of RdCurr minus RdShared for each comparison. Compare with the saved values below. If validation fails, report the error and stop. Do not substitute archived data.

Expect 24 valid cells in eight groups, with three repetitions per group. Compare your medians with the archived values below. In all four comparisons RdCurr exceeded RdShared. Report any unexpected direction or magnitude even if verification succeeds.

| Path and placement | Saved RdCurr (GB/s) | Saved RdShared (GB/s) |
|---|---:|---:|
| P1 shard | 50.58 | 8.61 |
| P1 split | 32.76 | 8.25 |
| P3 shard | 50.49 | 8.55 |
| P3 split | 28.77 | 8.21 |

The verifier checks the recorded counters against the ledger, recalculates throughput and checks the reported restoration and management log status. It cannot establish when a run occurred, certify the loaded image or enforce an exact speed match. Placement also changes window size. H04 covers the paired reads in Figures 5 and 9. It does not cover every cache state, PMON, CLST or latency decomposition claim.

Record the fresh run separately from the offline replay. Delete the temporary session key and connection files after use.

## What the authors tested

The operator collected all 24 cells in about 83 seconds on revision `d9c3c3f`. In a separate transfer test, a client inside the lab connected through the actual gateway, requested the test fixture, downloaded that earlier measurement and reproduced the operator's verification output. The transfer test did not collect another measurement. Access from outside the lab network remains untested.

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
