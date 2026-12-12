"""Pure supplement matrix; authority: 2026-09-09-device-op-saturation-ds.zh.md."""

OPS = {
    "rd_nc": ("rd", "nc", 800),
    "rd_shared": ("rd", "shared", 130),
    "rd_owned": ("rd", "owned", 130),
    "wr_nc": ("wr", "nc", 400),
    "wr_owned": ("wr", "owned", 160),
    "wr_push": ("wr", "nc_push", 740),
}
RUNGS = {
    "rd_nc": (50, 100, 200, 400, 796, 0),
    "rd_shared": (25, 50, 100, 150, 300, 0),
    "rd_owned": (25, 50, 100, 150, 300, 0),
    "wr_nc": (25, 100, 200, 300, 400, 0),
    "wr_owned": (25, 50, 100, 150, 300, 0),
    "wr_push": (50, 100, 200, 400, 796, 0),
}
HDM_RUNGS = (25, 50, 100, 150, 200, 250, 300, 400, 0)
FIELDS = ("case_id,phase,path,op,ports,rung_mops,rep,placement,window_bytes,"
          "loops,rounds,issued_ops,completed_ops,active_s,wall_s,achieved_mops,"
          "gb_s,duty,p1_stall,p0_stall,imc_rd_per_op,link_util_tx,link_util_rx,"
          "process_link_util_tx,process_link_util_rx,rc,gate,valid,source_csv,"
          "source_log").split(",")
GROUP = ("phase,path,op,ports,rung_mops,placement,window_bytes").split(",")


def op_spec(op):
    return ("rd", "nc", 540) if op == "mix_nc" else OPS[op]


def is_holder(path):
    return path in ("P1", "P3", "HDM_LS_M", "HDM_RS_M")


def cells(phase, reps=3):
    out = []

    def add(path, op, ports, rung, placement="none"):
        hdm = path.startswith("HDM")
        held = is_holder(path)
        window = ((2 if placement == "shard" else (8 if hdm else 16)) << 20
                  if held else (128 << 20 if hdm else 1 << 30))
        out.append(dict(phase=phase, path=path, op=op, ports=ports,
                        rung_mops=rung, placement=placement,
                        window_bytes=window))

    if phase == "review":
        # Retain original paths IDs so the exact paper reducer accepts new runs.
        if reps != 3:
            raise ValueError("The review comparison requires three repetitions")
        subset = [c for c in cells("paths", reps)
                  if c["path"] in ("P1", "P3") and c["op"] in ("rd_nc", "rd_shared")
                  and c["ports"] == 2 and c["rung_mops"] == 0
                  and c["placement"] in ("shard", "split")]
        if len(subset) != 24:
            raise ValueError("Unexpected review matrix")
        return subset
    if phase == "smoke":
        for path in ("P1", "P2", "P3", "P4"):
            for op in OPS:
                add(path, op, 2, 25, "shard" if is_holder(path) else "none")
    elif phase == "paths":
        for path in ("P1", "P2", "P3", "P4"):
            for op in OPS:
                held = is_holder(path)
                ports = 2 if held else 1
                ladder = RUNGS[op]
                if ports == 1:
                    ladder = tuple(dict.fromkeys(min(r, 398) for r in ladder))
                for rung in ladder:
                    add(path, op, ports, rung, "shard" if held else "none")
                add(path, op, 1 if held else 2, 0, "shard" if held else "none")
                if held:
                    add(path, op, 2, 0, "split")
    elif phase == "hdm":
        for op in OPS:
            for ports in (1, 2):
                for rung in HDM_RUNGS:
                    add("HDM_I", op, ports, rung)
        for rung in HDM_RUNGS:
            add("HDM_I", "mix_nc", 2, rung)
        for path in ("HDM_LS_M", "HDM_RS_M"):
            for op in ("rd_shared", "rd_owned"):
                for rung in RUNGS[op]:
                    add(path, op, 2, rung, "split")
    else:
        raise ValueError(phase)
    return [dict(c, rep=rep) for rep in range(1, reps + 1) for c in out]


def complete_cell(c):
    """Resolved timing budget and identity, independent of hardware state."""
    import math
    c = dict(c)
    held = is_holder(c["path"])
    budget = min(op_spec(c["op"])[2], 400 * c["ports"])
    if c["path"].startswith("HDM"):
        budget = 300
    rate = min(c["rung_mops"] or budget, budget)
    c["loops"] = 1 if held else max(1, math.ceil(1.5 * rate * 1e6 / (c["window_bytes"] / 64)))
    c["rounds"] = (3 if c["phase"] == "smoke" else 50) if held else 0
    c["case_id"] = (f"DOS.{c['phase']}.{c['path']}.{c['op']}.p{c['ports']}."
                    f"r{c['rung_mops']}.{c['placement']}.rep{c['rep']}")
    return c


def command(c, csv_path, binary="bin/bw_run", bdf="0000:bd:00.1"):
    direction, hint, _ = op_spec(c["op"])
    path = c["path"]
    hdm, held = path.startswith("HDM"), is_holder(path)
    target = "hdm" if hdm else ("dram:1" if path in ("P1", "P2") else "dram:0")
    setup = "cold_hdm" if hdm else "cold"
    if c["op"] == "mix_nc":
        # --p0-dir refuses every placing setup, cold_hdm included: port 0's
        # writes would destroy the placed state on the upper half only. Both
        # halves of this row are nc hints, which allocate nothing, and the
        # window is 2048x the HDM$, so dropping the purge changes nothing the
        # row measures.
        setup = "cold"
    if held:
        start = 0 if path in ("P3", "HDM_RS_M") else 32
        n = 8 if hdm else 16
        cpus = ",".join(map(str, range(start, start + n)))
        setup = f"host_dirty_{c['placement']}:{n}:{cpus}"
    cmd = [binary, "--bdf", bdf, "--actor", "device", "--dir", direction,
           "--hint", hint, "--target", target, "--hp", "2M",
           "--ws-bytes", str(max(8 << 20, c["window_bytes"])),
           "--window-bytes", str(c["window_bytes"]), "--setup", setup,
           "--ports", str(c["ports"]), "--rate-mops", str(c["rung_mops"]),
           "--max-times", "262144", "--loops", str(c["loops"]),
           "--case", c["case_id"], "--csv", str(csv_path)]
    if hdm:
        cmd.append("--allow-device-hdm")
    if c["op"] == "mix_nc":
        cmd += ["--p0-dir", "wr"]
    if held:
        cmd += ["--repeat-with-setup", str(c["rounds"]),
                "--repeat-warmup-ms", "500" if c["phase"] == "smoke" else "3000",
                "--imc"]
    return cmd


def expected_ops(c):
    return c["window_bytes"] // 64 * c["loops"] * (c["rounds"] or 1)
