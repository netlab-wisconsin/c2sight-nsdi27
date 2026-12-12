#!/usr/bin/env python3
"""reduce_d2c.py -- turn a d2c_return_path run into result.csv / summary.csv /
report.txt, with every ds §5 gate judged per row.

Design: doc/specs/2026-09-04-d2c-return-path-ds.zh.md (§5 gates, §6 the shapes
written down in advance, §7 the frozen schema).
Results: doc/opened_issues/d2c_return_path/README.md.

    python3 reduce_d2c.py log/d2c_return_path/<run_id>

The question is whether the ~30 ns the Path-2 device-read bar cannot model is
Direct2Core -- a return-path shortcut the host has and the device does not.
The judgement is a 2x2 (ds §6.1):

    memory_exposure = <dram corner median> - <same-probe forward baseline>
    delta_a_minus_i = memory_exposure(dir=A) - memory_exposure(dir=I)

H-D2C predicts delta ~ +30 ns for the host and ~0 for the device.  Every
subtraction stays inside one timing frame (host TSC / FPGA clock, ds §2) and
inside one I construction.

ONE SCHEMA, TWO INSTRUMENTS.  `dir_lookup_snp` / `dir_lookup_nosnp` / `osb_bcst`
are filled from the CHA PMON replay for an ARM_B row and from the perf CHA
bracket for an ARM_A row.  They are the same events (DIR_LOOKUP 0x53 .SNP /
.NO_SNP, OSB 0x55) and the same per-op quantity, measured two ways -- which is
what lets ds §10.2's seam be checked instead of assumed.

A row that fails a gate is still written out -- it just is not `quotable`.
stdlib only; the result.rpt / latencies.csv parsers are imported from
breakdown_tor_residency/reduce_v1.py rather than written a second time.
"""
import csv, importlib.util, json, pathlib, statistics, sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


_red = _load(REPO / "python/experiments/breakdown_tor_residency/reduce_v1.py", "btr_reduce")
cells = _load(HERE / "d2c_cells.py", "d2c_cells")

# ── ds §5 gate thresholds ───────────────────────────────────────────────────
DIR_MIN = 0.8              # G1: dir_lookup_{snp,nosnp} per op at the home CHA
HOLDER_MAX = 0.1           # G2: snoop_resp_lnd per op on a no-holder corner
HOT_FLOOR_LO, HOT_FLOOR_HI = 19.0, 25.0    # G4: 22 +/- 3 ns
AMBIENT_MAX = 0.01         # G5: idle d2c_nt_dir / m2m_imc_rd
INS_LO, INS_HI = 0.98, 1.02                 # G6: TOR inserts per device op

# The TOR class each probe's own entry lives in at the home CHA.  Same names as
# breakdown_tor_residency (they are the ev_t names in pmon_figs.c, an
# interface): a host request arrives on the iA queue, a CXL.cache D2H request on
# PRQ_NON_IOSF.
TOR_CLASS = {"host": "IA", "device": "PRQ_NON_IOSF"}

# ── the frozen schema (ds §7, schema 1).  Do not reorder or extend: the
# diagnostics that are NOT in the ds (the d2upi companion, the window seconds,
# the per-socket raw counts) go to perf_events.csv beside it. ────────────────
FIELDS = ["arm", "cell_id", "corner", "probe", "dir_expected", "rep",
          "median_ns", "p25_ns", "p75_ns", "hot_floor_ns", "frame",
          "cha_index", "bucket_n", "collected_ok",
          "dir_lookup_snp", "dir_lookup_nosnp", "osb_bcst", "snoops_sent_all",
          "snoop_resp_lnd",
          "ins_req", "R_req_ns", "pmon_idle_mode",
          "d2c_nt_dir_per_op", "m2m_imc_rd_per_op",
          "gate_dirstate", "gate_noholder", "gate_cha", "gate_clock",
          "gate_ambient", "gate_devraw",
          "quotable"]

SUMMARY_FIELDS = ["arm", "cell_id", "corner", "probe", "dir_expected",
                  "i_construct", "family", "n_rep",
                  "median_ns", "hot_floor_ns", "frame",
                  "dir_lookup_snp", "dir_lookup_nosnp", "osb_bcst", "snoop_resp_lnd",
                  "ins_req", "R_req_ns",
                  "d2c_nt_dir_per_op", "m2m_imc_rd_per_op", "d2c_reject_frac",
                  "d2upi_nt_dir_per_op",
                  "forward_baseline_ns", "memory_exposure_ns",
                  "delta_a_minus_i_ns", "quotable"]

PERF_FIELDS = ["arm", "cell_id", "rep", "socket", "label", "count",
               "window_s", "ops", "per_op", "note"]


def _fmt(x, nd=2):
    return "" if x is None else (f"{x:.{nd}f}" if isinstance(x, float) else str(x))


def med(xs):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else None


def _f(row, key):
    v = row.get(key, "")
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


# ── ARM_B: one cell x one rep ───────────────────────────────────────────────
def read_arm_b(run_dir, cell, rep, ghz, arm="ARM_B"):
    """-> a result.csv row dict for one ARM_B cell/rep, gates unjudged."""
    probe = cell["probe"]
    sub = "armB_perf" if arm.endswith("+perf") else "armB"
    d = run_dir / "raw" / sub / cell["id"] / f"r{rep}"
    rpt = _red.parse_rpt(d / "result.rpt")
    median, p25, p75, hotmed, _n = _red.parse_latencies(d / "latencies.csv")
    # A device cell is timed on the FPGA clock and has no hot floor at all
    # (host_arm.c only re-measures a HOST op); "" is the honest value, not 0.
    frame = "fpga" if probe == "device" else "tsc"
    sock = rpt["home_sock"] if rpt["home_sock"] is not None else 1

    def fig(name):
        v = rpt["figs"].get(name, {}).get(f"s{sock}")
        return v[0] if v else None

    occ, ins, rns = _red.residency(rpt["figs"], TOR_CLASS[probe], sock, ghz)
    coll = collected(d / "run.log")
    # A phase-3 cell is killed at the CASE marker on purpose, so its rpt never
    # gets a DONE; the marker itself is the completion evidence there.
    done = rpt["done"] or (arm.endswith("+perf") and median is not None)
    return dict(
        arm=arm, cell_id=cell["id"], corner=cells.corner_of(cell), probe=probe,
        dir_expected=cell["dir"], rep=rep,
        median_ns=_fmt(median, 1), p25_ns=_fmt(p25, 1), p75_ns=_fmt(p75, 1),
        hot_floor_ns=("" if probe == "device" else _fmt(hotmed, 1)), frame=frame,
        cha_index=("" if rpt["home_cha"] is None else rpt["home_cha"]),
        bucket_n=rpt["bucket_n"],
        collected_ok=("" if coll is None else int(coll[0] == coll[1] and coll[1] > 0)),
        dir_lookup_snp=_fmt(fig("dir_lookup_snp")), dir_lookup_nosnp=_fmt(fig("dir_lookup_nosnp")),
        osb_bcst=_fmt(fig("osb_bcst")), snoops_sent_all=_fmt(fig("snoops_sent_all")),
        snoop_resp_lnd=_fmt(fig("snoop_resp_lnd")),
        ins_req=_fmt(ins), R_req_ns=_fmt(rns, 1), pmon_idle_mode=rpt["pmon_idle"],
        d2c_nt_dir_per_op="", m2m_imc_rd_per_op="",
        _done=done, _role=cell["role"], _ic=cell["i_construct"],
        _family=cell["family"], _local=True, _d2upi="",
    )


def collected(runlog):
    """The `[bucket] ... collected N/M lines` line the C binary puts on stderr.
    -> (N, M) or None.  This, not the rpt's `cha-bucket: N=` header, is ds §5
    G3: the header says what was ASKED for."""
    try:
        txt = pathlib.Path(runlog).read_text(errors="replace")
    except OSError:
        return None
    got = None
    for line in txt.splitlines():
        if "[bucket]" in line and "collected" in line:
            try:
                frag = line.split("collected", 1)[1].split("lines")[0].strip()
                a, b = frag.split("/")
                got = (int(a), int(b))
            except (ValueError, IndexError):
                pass
    return got


# ── the perf bracket ────────────────────────────────────────────────────────
def parse_perf(path, specs=None):
    """`perf stat -a --per-socket -x,` -> {socket: {label: count}}.

    The event field itself contains a comma (`event=0x17,umask=0x01`), so the
    line is matched by substring rather than split into fixed columns -- the
    same shape plan_ab_probe.py's parser uses.  Counts are summed over every
    box of the PMU on that socket.

    `specs` is a list of (label, perf_spec) pairs and defaults to this
    experiment's own bracket, so passing None is exactly the old behaviour.  It
    exists so the path3breakdown/d2c_witness reducer reads its own three event
    sets through THIS parser instead of a second copy of it
    (doc/specs/2026-09-05-path3-d2c-witness-ds.zh.md §8).
    """
    out = {}
    if specs is None:
        specs = cells.M2M_EVENTS + cells.CHA_EVENTS
    try:
        txt = pathlib.Path(path).read_text(errors="replace")
    except OSError:
        return out
    for line in txt.splitlines():
        f = line.split(",")
        if len(f) < 3 or not f[0].startswith("S"):
            continue
        try:
            val = float(f[2])
        except ValueError:
            continue                      # <not counted> / <not supported>
        for label, spec in specs:
            if spec in line:
                out.setdefault(f[0], {}).setdefault(label, 0.0)
                out[f[0]][label] += val
                break
    return out


def read_perf_cell(run_dir, sub, cid, rep):
    """-> (counts_by_socket, meta) for one bracketed window, or (None, {})."""
    d = run_dir / "raw" / sub / cid / f"r{rep}"
    counts = parse_perf(d / "perf.csv")
    meta = {}
    p = d / "meta.json"
    if p.exists():
        try:
            meta = json.loads(p.read_text())
        except ValueError:
            meta = {}
    return (counts or None), meta


# ── gates (ds §5) ───────────────────────────────────────────────────────────
def judge(row, ambient_ok):
    """Fill the six gate columns and `quotable` in place.  A gate that does not
    apply to this row reads "na" and never blocks `quotable` -- but a gate that
    applies and has no number reads "0", because a missing measurement is not a
    pass (ds §5: G1 failing voids the arm, it does not soften it)."""
    probe, dir_ex, role = row["probe"], row["dir_expected"], row.get("_role", "")

    # G1 directory state.  Applies to any row that CLAIMS a directory state and
    # whose requester sits on the home socket.  A remote requester is exempt by
    # construction: DIR_LOOKUP.SNP asks "must the OTHER socket be snooped", and
    # for a remote requester the other socket IS the requester, so the counter
    # reads NO_SNP whatever the directory holds.
    if dir_ex in ("A", "I") and row.get("_local", True):
        key = "dir_lookup_snp" if dir_ex == "A" else "dir_lookup_nosnp"
        v = _f(row, key)
        row["gate_dirstate"] = int(v is not None and v >= DIR_MIN)
    else:
        row["gate_dirstate"] = "na"

    # G2 no holder: the main cells are I corners; a baseline HAS a holder.
    if role == "main" and row["arm"] == "ARM_B":
        v = _f(row, "snoop_resp_lnd")
        row["gate_noholder"] = int(v is not None and v <= HOLDER_MAX)
    else:
        row["gate_noholder"] = "na"

    # G3 CHA pin: the bucket filled completely.
    row["gate_cha"] = int(row.get("collected_ok") == 1) if row["arm"] == "ARM_B" else "na"

    # G4 clock: a host cell's hot floor is the core-clock canary; the uncore pin
    # is a property of the whole run and is folded in by the caller.
    if probe == "host" and row["arm"].startswith("ARM_B"):
        v = _f(row, "hot_floor_ns")
        row["gate_clock"] = int(v is not None and HOT_FLOOR_LO <= v <= HOT_FLOOR_HI
                                and row.get("_uncore_ok", True))
    elif row["arm"].startswith("ARM_B"):
        row["gate_clock"] = int(bool(row.get("_uncore_ok", True)))
    else:
        row["gate_clock"] = "na"

    # G5 ambient: one verdict for the whole run, carried onto every row that
    # quotes a perf number.
    row["gate_ambient"] = (int(ambient_ok) if row.get("d2c_nt_dir_per_op") != "" else "na")

    # G6 device RAW: a device cell's counters are only WORK-IDLE with an IDLE
    # arm, and its TOR inserts must land at one per op.
    if probe == "device" and row["arm"] == "ARM_B":
        v = _f(row, "ins_req")
        row["gate_devraw"] = int(row.get("pmon_idle_mode") == "matched"
                                 and v is not None and INS_LO <= v <= INS_HI)
    else:
        row["gate_devraw"] = "na"

    gates = [row[k] for k in ("gate_dirstate", "gate_noholder", "gate_cha",
                              "gate_clock", "gate_ambient", "gate_devraw")]
    row["quotable"] = int(all(g == 1 for g in gates if g != "na")
                          and bool(row.get("_done", True))
                          and row.get("median_ns", "") != "")
    return row


# ── the reduction ───────────────────────────────────────────────────────────
def reduce(run_dir):
    run_dir = pathlib.Path(run_dir)
    man = json.loads((run_dir / "manifest.json").read_text())
    uncore_ok = _red.clock_ok(man)
    ghz, ghz_known = _red.uncore_ghz(man)
    reps = int(man.get("args", {}).get("reps", 3))

    rows, perf_rows = [], []

    # ---- phase 2: ARM_A ----------------------------------------------------
    amb_ratio, amb_ok, arm_a = None, False, {}
    for cell in cells.CELLS_A:
        cid = cell["id"]
        home_sock = f"S{cell['node']}"          # node 0 -> S0's iMC, node 1 -> S1's
        req_sock = "S1" if cell["cpu"] == "s1" else "S0"
        for rep in range(1, reps + 1):
            counts, meta = read_perf_cell(run_dir, "armA", cid, rep)
            if counts is None:
                continue
            h = counts.get(home_sock, {})
            ops = meta.get("ops") or 0
            row = dict.fromkeys(FIELDS, "")
            dev_ns = meta.get("dev_avg_ns", -1.0)
            row.update(arm="ARM_A", cell_id=cid,
                       corner=f"{cell['mode']}@{req_sock}->node{cell['node']}",
                       probe=cell["probe"], dir_expected=cell["dir"], rep=rep,
                       frame="fpga" if cell["probe"] == "device" else "perf",
                       median_ns=_fmt(dev_ns, 1) if dev_ns and dev_ns >= 0 else "")
            for key, lab in (("dir_lookup_snp", "dir_snp"),
                             ("dir_lookup_nosnp", "dir_nosnp"),
                             ("osb_bcst", "osb"),
                             ("d2c_nt_dir_per_op", "d2c_nt_dir"),
                             ("m2m_imc_rd_per_op", "m2m_imc_rd")):
                v = h.get(lab)
                row[key] = _fmt(v / ops, 4) if (v is not None and ops) else ""
            row["_role"] = "arma"
            row["_done"] = bool(ops)
            row["_uncore_ok"] = uncore_ok
            row["_ic"] = ""
            row["_family"] = ""
            row["_local"] = (req_sock == home_sock)
            v = h.get("d2upi_nt_dir")
            row["_d2upi"] = _fmt(v / ops, 4) if (v is not None and ops) else ""
            rows.append(row)
            arm_a.setdefault(cid, []).append((h.get("d2c_nt_dir"), h.get("m2m_imc_rd"), ops))
            for sock, kv in sorted(counts.items()):
                for label, v in sorted(kv.items()):
                    perf_rows.append(dict(arm="ARM_A", cell_id=cid, rep=rep, socket=sock,
                                          label=label, count=_fmt(v, 1),
                                          window_s=_fmt(meta.get("window_s"), 2),
                                          ops=ops, per_op=_fmt(v / ops, 6) if ops else "",
                                          note=row["corner"]))
    if arm_a.get("A4"):
        rs = [d / i for d, i, _o in arm_a["A4"] if d is not None and i]
        amb_ratio = med(rs)
        amb_ok = amb_ratio is not None and amb_ratio <= AMBIENT_MAX

    # ---- phase 1: ARM_B ----------------------------------------------------
    for cell in cells.CELLS_B:
        for rep in range(1, reps + 1):
            if not (run_dir / "raw" / "armB" / cell["id"] / f"r{rep}" / "result.rpt").exists():
                continue
            row = read_arm_b(run_dir, cell, rep, ghz)
            row["_uncore_ok"] = uncore_ok
            rows.append(row)

    # ---- phase 3: ARM_B + perf --------------------------------------------
    for cid in cells.PHASE3_CELLS:
        cell = cells.cell_b(cid)
        for rep in range(1, reps + 1):
            d = run_dir / "raw" / "armB_perf" / cid / f"r{rep}"
            if not (d / "result.rpt").exists():
                continue
            row = read_arm_b(run_dir, cell, rep, ghz, arm="ARM_B+perf")
            counts, meta = read_perf_cell(run_dir, "armB_perf", cid, rep)
            s1 = (counts or {}).get("S1", {})
            ops = meta.get("ops") or 0
            for key, lab in (("d2c_nt_dir_per_op", "d2c_nt_dir"),
                             ("m2m_imc_rd_per_op", "m2m_imc_rd")):
                v = s1.get(lab)
                row[key] = _fmt(v / ops, 4) if (v is not None and ops) else ""
            v = s1.get("d2upi_nt_dir")
            row["_d2upi"] = _fmt(v / ops, 4) if (v is not None and ops) else ""
            row["_uncore_ok"] = uncore_ok
            rows.append(row)
            for sock, kv in sorted((counts or {}).items()):
                for label, v in sorted(kv.items()):
                    perf_rows.append(dict(arm="ARM_B+perf", cell_id=cid, rep=rep, socket=sock,
                                          label=label, count=_fmt(v, 1),
                                          window_s=_fmt(meta.get("window_s"), 2),
                                          ops=ops, per_op=_fmt(v / ops, 6) if ops else "",
                                          note=cells.corner_of(cell)))
    # the matched-duration ambient bracket beside phase 3
    for rep in range(1, reps + 1):
        counts, meta = read_perf_cell(run_dir, "armB_perf", "AMB", rep)
        if counts is None:
            continue
        for sock, kv in sorted(counts.items()):
            for label, v in sorted(kv.items()):
                perf_rows.append(dict(arm="ARM_B+perf", cell_id="AMB", rep=rep, socket=sock,
                                      label=label, count=_fmt(v, 1),
                                      window_s=_fmt(meta.get("window_s"), 2),
                                      ops=meta.get("ops") or "", per_op="",
                                      note="idle bracket, matched duration"))

    for r in rows:
        judge(r, amb_ok)

    summ = summarise(rows)
    _write(run_dir / "result.csv", FIELDS, rows)
    _write(run_dir / "summary.csv", SUMMARY_FIELDS, summ)
    _write(run_dir / "perf_events.csv", PERF_FIELDS, perf_rows)
    (run_dir / "report.txt").write_text(report(run_dir, man, rows, summ, perf_rows,
                                               amb_ratio, amb_ok, ghz, ghz_known, uncore_ok))
    print((run_dir / "report.txt").read_text())
    return rows, summ


def summarise(rows):
    """One row per (arm, cell_id): the median over reps, plus the ds §7 derived
    columns.  `memory_exposure_ns` subtracts inside one frame; `delta_a_minus_i`
    is the 2x2's answer for one probe AND one I construction -- never across
    two constructions, which would be a different experiment."""
    role = {c["id"]: c["role"] for c in cells.CELLS_B}
    by = {}
    for r in rows:
        by.setdefault((r["arm"], r["cell_id"]), []).append(r)

    out, agg = [], {}
    for (arm, cid), rs in by.items():
        def m(k):
            return med([_f(x, k) for x in rs])
        row = dict.fromkeys(SUMMARY_FIELDS, "")
        row.update(arm=arm, cell_id=cid, corner=rs[0]["corner"], probe=rs[0]["probe"],
                   dir_expected=rs[0]["dir_expected"], i_construct=rs[0].get("_ic", ""),
                   family=rs[0].get("_family", ""), n_rep=len(rs), frame=rs[0]["frame"],
                   median_ns=_fmt(m("median_ns"), 1), hot_floor_ns=_fmt(m("hot_floor_ns"), 1),
                   dir_lookup_snp=_fmt(m("dir_lookup_snp")),
                   dir_lookup_nosnp=_fmt(m("dir_lookup_nosnp")),
                   osb_bcst=_fmt(m("osb_bcst")),
                   snoop_resp_lnd=_fmt(m("snoop_resp_lnd")),
                   ins_req=_fmt(m("ins_req")), R_req_ns=_fmt(m("R_req_ns"), 1),
                   d2c_nt_dir_per_op=_fmt(m("d2c_nt_dir_per_op"), 4),
                   m2m_imc_rd_per_op=_fmt(m("m2m_imc_rd_per_op"), 4),
                   d2upi_nt_dir_per_op=_fmt(med([_f(x, "_d2upi") for x in rs]), 4),
                   quotable=int(all(x["quotable"] == 1 for x in rs)))
        d2c, imc = m("d2c_nt_dir_per_op"), m("m2m_imc_rd_per_op")
        row["d2c_reject_frac"] = _fmt(d2c / imc, 4) if (d2c is not None and imc) else ""
        out.append(row)
        agg[(arm, cid)] = row

    # forward baseline + memory exposure, ARM_B only.  ds §12.3 runs both
    # baseline families; the M holder is the one the ds writes (it lines up with
    # path1/breakdown and the TOR-residency batch), so the derived columns use
    # it and report.txt carries the S family beside them.
    base = {}
    for c in cells.CELLS_B:
        if c["role"] == "baseline" and ("ARM_B", c["id"]) in agg:
            v = _f(agg[("ARM_B", c["id"])], "median_ns")
            if v is not None:
                base.setdefault(c["basefor"], {})[c["family"]] = (c["id"], v)
    for row in out:
        if row["arm"] != "ARM_B" or role.get(row["cell_id"]) != "main":
            continue
        pick = base.get(row["probe"], {}).get("M") or base.get(row["probe"], {}).get("S")
        me = _f(row, "median_ns")
        if pick and me is not None:
            row["forward_baseline_ns"] = _fmt(pick[1], 1)
            row["memory_exposure_ns"] = _fmt(me - pick[1], 1)
    for (probe, dir_, ic), cid in cells.MAIN_2X2.items():
        if dir_ != "A":
            continue
        icid = cells.MAIN_2X2.get((probe, "I", ic))
        a = agg.get(("ARM_B", cid))
        i = agg.get(("ARM_B", icid))
        if a and i and a["memory_exposure_ns"] != "" and i["memory_exposure_ns"] != "":
            a["delta_a_minus_i_ns"] = _fmt(
                float(a["memory_exposure_ns"]) - float(i["memory_exposure_ns"]), 1)
    out.sort(key=lambda r: (r["arm"], r["cell_id"]))
    return out


def _write(path, fields, rows):
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=fields, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)


def rates_block(perf_rows):
    """Phase 3 in rates, with the matched-duration idle bracket subtracted.

    The perf window covers real ambient traffic (this host idles at ~97k
    m2m_imc_rd/s and ~1.6k d2c_nt_dir/s on S1), so an absolute per-op number
    there would be part machine noise.  The AMB rows are a bracket of the SAME
    length taken in the same rep, which makes the subtraction legitimate; the
    line the hypothesis lives on is B1-minus-B2, which needs no ambient model at
    all -- both cells run identical work.
    """
    rate, oprate = {}, {}
    for r in perf_rows:
        if r["arm"] != "ARM_B+perf" or r["socket"] != "S1":
            continue
        try:
            w, v = float(r["window_s"]), float(r["count"])
        except (TypeError, ValueError):
            continue
        if w > 0:
            rate.setdefault((r["cell_id"], r["label"]), []).append(v / w)
            try:
                oprate.setdefault(r["cell_id"], []).append(float(r["ops"]) / w)
            except (TypeError, ValueError):
                pass
    if not rate:
        return "  (no phase-3 windows in this run)"
    labs = [l for l, _ in cells.M2M_EVENTS]
    L = ["  " + "".join(f"{x:>15s}" for x in ["cell"] + [l + "/s" for l in labs])]
    got = {cid: {l: med(rate.get((cid, l), [])) for l in labs}
           for cid in sorted({k[0] for k in rate})}
    for cid, vals in got.items():
        L.append("  " + f"{cid:>15s}" + "".join(f"{_fmt(vals.get(l), 0):>15s}" for l in labs))
    amb = got.get("AMB")
    if amb:
        L.append("  -- minus the matched idle bracket (AMB) --")
        for cid, vals in got.items():
            if cid == "AMB":
                continue
            L.append("  " + f"{cid:>15s}" + "".join(
                f"{_fmt((vals.get(l) or 0) - (amb.get(l) or 0), 0):>15s}" for l in labs))
    # ds §6.2 asks for a PER-OP number.  The window's op count is the timed
    # samples; the construction and page build sit inside it too, which is why
    # m2m_imc_rd lands above 1 -- but d2c_nt_dir per timed op is still the
    # quantity §6.2 pre-registered as "~1 when refused, ~0 when taken".
    L.append("  -- ambient-subtracted, per TIMED op (ds §6.2's normalisation) --")
    L.append("  " + f"{'cell':>15s}{'ops/s':>15s}" + "".join(f"{l + '/op':>15s}" for l in labs))
    for cid, vals in got.items():
        o = med(oprate.get(cid, []))
        if cid == "AMB" or not o:
            continue
        L.append("  " + f"{cid:>15s}{o:>15.0f}" + "".join(
            f"{((vals.get(l) or 0) - ((amb or {}).get(l) or 0)) / o:>15.3f}" for l in labs))
    for a_id, i_id in (("B1", "B2"), ("B1r", "B2r")):
        a, b = got.get(a_id), got.get(i_id)
        if a and b:
            L.append(f"  -- {a_id}(dir=A) minus {i_id}(dir=I), rates/s: "
                     "identical work, no ambient model needed --")
            L.append("  " + f"{a_id + '-' + i_id:>15s}" + "".join(
                f"{_fmt((a.get(l) or 0) - (b.get(l) or 0), 0):>15s}" for l in labs))
    return "\n".join(L)


# ── report.txt ──────────────────────────────────────────────────────────────
def report(run_dir, man, rows, summ, perf_rows, amb_ratio, amb_ok, ghz, ghz_known, uncore_ok):
    L = []
    A = L.append
    sm = {(r["arm"], r["cell_id"]): r for r in summ}
    A(f"d2c_return_path -- {run_dir}")
    A("design: doc/specs/2026-09-04-d2c-return-path-ds.zh.md")
    A(f"git={man.get('git_sha','?')[:12]} start={man.get('start','?')} end={man.get('end','?')}")
    A(f"uncore pinned={uncore_ok} f={ghz:.2f} GHz ({'read back' if ghz_known else 'ASSUMED'})"
      f"  msr_1a4_before={man.get('rig',{}).get('msr_1a4_before_run')}")
    A("")
    A("== ds §5 gates ==")
    A(f"  G5 ambient (A4 idle d2c_nt_dir / m2m_imc_rd at the home) = "
      f"{'n/a' if amb_ratio is None else f'{amb_ratio:.4f}'}  limit {AMBIENT_MAX}"
      f"  -> {'PASS' if amb_ok else 'FAIL'}")
    nq = sum(1 for r in rows if r["quotable"] == 1)
    A(f"  rows: {len(rows)} written, {nq} quotable")
    for r in rows:
        if r["quotable"] != 1:
            bad = [k.replace("gate_", "") for k in
                   ("gate_dirstate", "gate_noholder", "gate_cha", "gate_clock",
                    "gate_ambient", "gate_devraw") if r[k] == 0]
            A(f"    NOT quotable: {r['arm']:>11s} {r['cell_id']:>4s} r{r['rep']} "
              f"gates_failed={bad or ['(no median / run not DONE)']}")
    A("")
    A("== ARM_B (ds §6.1): the 2x2, both I constructions ==")
    A(f"  {'cell':>5s} {'corner':>24s} {'probe':>7s} {'dir':>3s} {'iconstr':>7s} {'frame':>5s} "
      f"{'median':>8s} {'floor':>6s} {'snp':>6s} {'nosnp':>6s} {'osb':>6s} {'lnd':>6s} "
      f"{'ins':>5s} {'R_ns':>7s} {'quot':>4s}")
    for r in summ:
        if r["arm"] != "ARM_B":
            continue
        A(f"  {r['cell_id']:>5s} {r['corner']:>24s} {r['probe']:>7s} {r['dir_expected'] or '-':>3s} "
          f"{r['i_construct'] or '-':>7s} {r['frame']:>5s} {r['median_ns'] or '-':>8s} "
          f"{r['hot_floor_ns'] or '-':>6s} {r['dir_lookup_snp'] or '-':>6s} "
          f"{r['dir_lookup_nosnp'] or '-':>6s} {r['osb_bcst'] or '-':>6s} "
          f"{r['snoop_resp_lnd'] or '-':>6s} {r['ins_req'] or '-':>5s} "
          f"{r['R_req_ns'] or '-':>7s} {r['quotable']:>4}")
    A("")
    A("  memory exposure = dram-corner median - same-probe forward baseline (M holder), one frame:")
    for r in summ:
        if r["arm"] == "ARM_B" and r["memory_exposure_ns"] != "":
            A(f"    {r['probe']:>7s} dir={r['dir_expected']} ic={r['i_construct']:<5s}  "
              f"{r['median_ns']:>7s} - {r['forward_baseline_ns']:>6s} = "
              f"{r['memory_exposure_ns']:>7s} ns"
              + (f"   delta(A-I) = {r['delta_a_minus_i_ns']} ns" if r["delta_a_minus_i_ns"] else ""))
    A("")
    A("  the same against the S-holder baseline family (ds §12.3 / §10.7):")
    for probe, bs in (("host", "B5s"), ("device", "B6s")):
        b = sm.get(("ARM_B", bs))
        if not b or b["median_ns"] == "":
            continue
        bv = float(b["median_ns"])
        for ic in ("plain", "read"):
            e = {}
            for d in ("A", "I"):
                cid = cells.MAIN_2X2.get((probe, d, ic))
                r = sm.get(("ARM_B", cid))
                if r and r["median_ns"] != "":
                    e[d] = float(r["median_ns"]) - bv
                    A(f"    {probe:>7s} dir={d} ic={ic:<5s}  {r['median_ns']:>7s} - "
                      f"{bv:>6.1f} = {e[d]:>7.1f} ns")
            if len(e) == 2:
                A(f"    {probe:>7s} delta(A-I) ic={ic} vs S baseline = {e['A'] - e['I']:.1f} ns")
    A("")
    A("== ARM_A (ds §6.2): the directory state and the D2C refusal, ONE window ==")
    A(f"  {'cell':>5s} {'corner':>28s} {'dirx':>4s} {'snp':>7s} {'nosnp':>7s} {'osb':>7s} "
      f"{'d2c/op':>9s} {'imc_rd/op':>10s} {'d2upi/op':>9s}")
    for r in summ:
        if r["arm"] not in ("ARM_A", "ARM_B+perf"):
            continue
        A(f"  {r['cell_id']:>5s} {r['corner']:>28s} {r['dir_expected'] or '-':>4s} "
          f"{r['dir_lookup_snp'] or '-':>7s} {r['dir_lookup_nosnp'] or '-':>7s} "
          f"{r['osb_bcst'] or '-':>7s} {r['d2c_nt_dir_per_op'] or '-':>9s} "
          f"{r['m2m_imc_rd_per_op'] or '-':>10s} {r['d2upi_nt_dir_per_op'] or '-':>9s}")
    A("")
    A("  A1 vs A5: the same local host DRAM read on each socket's own home.")
    A("  A6: a REMOTE host read of node-1 DRAM -- the only arm where Direct2UPI,")
    A("      not Direct2Core, is the shortcut being asked for.  DIR_LOOKUP.SNP asks")
    A("      'must the OTHER socket be snooped', so a remote requester reads NO_SNP")
    A("      whatever the directory holds: A6's dir column is not a directory readout.")
    A("  ARM_B+perf rows normalise by the TIMED sample count while the window also")
    A("  holds the page build, so their per-op columns are diluted; read the rates below.")
    A("")
    A("== phase 3, ambient removed (rates per second on S1) ==")
    A(rates_block(perf_rows))
    A("")
    A("== verdict scaffolding (ds §6.3) -- read with the gates above ==")
    a1 = sm.get(("ARM_A", "A1"))
    if a1 and a1["d2c_reject_frac"]:
        v = float(a1["d2c_reject_frac"])
        A(f"  §6.3(1) A1 host_sfmiss d2c refusals / DRAM read = {a1['d2c_reject_frac']}: "
          + ("~1 -> the host does NOT take D2C either; H-D2C dies here"
             if v > 0.7 else "~0 -> the host DOES take D2C on this read"))
    for probe in ("host", "device"):
        for ic in ("plain", "read"):
            cid = cells.MAIN_2X2.get((probe, "A", ic))
            r = sm.get(("ARM_B", cid))
            if r and r["delta_a_minus_i_ns"]:
                A(f"  §6.1 delta(A-I) {probe:>6s} ic={ic:<5s} = {r['delta_a_minus_i_ns']:>6s} ns "
                  f"(H-D2C predicts host ~ +30, device ~ 0)")
    A("")
    A("blind spots that survive whatever the numbers say: ds §10.  Two matter here:")
    A("  * the ARM_B latency medians average over EVERY home CHA -- --cha-pin steers the")
    A("    PMON replay only -- so this run cannot make a per-CHA claim (ds §10.5).")
    A("  * G1 is the gate that decides whether the directory was a controlled variable")
    A("    at all.  If the dir=I cells do not pass it, 'no difference' is NOT a result")
    A("    (ds §10.1); the arm is void and the answer has to come from ARM_A.")
    return "\n".join(L) + "\n"


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    reduce(sys.argv[1])
