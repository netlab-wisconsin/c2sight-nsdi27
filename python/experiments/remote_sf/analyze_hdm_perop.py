#!/usr/bin/env python3
"""analyze_hdm_perop — one row per device/host op window, classifying same-line
HDM DRAM beats (DATA/OTHER x AR/AW + NOADDR) and printing the per-line phase
sequence. Makes the surplus same-line reads (R > lines) causal and per-op, to
decide whether they are seed/replay/cleanup/writeback artifacts or a real
same-line metadata-lookup signal (issue device_hdm_directory.md, Phase 1/3).

If phases_<corner>.csv exists (Phase 2) each op is labelled with its phase
(control/seed/measure); otherwise the phase column shows '?'.

Usage: analyze_hdm_perop.py <corner_dir> [<corner_dir> ...]
       analyze_hdm_perop.py --run <run_base>      # every corner subdir
"""
import os, sys, glob
# The shared plotting/trace helpers live in python/lib/ because more than one
# investigation imports them. Same reason src/platform/ exists on the C side.
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)),
                                  "..", "..", "lib"))

import hdm_trace_lib as L


def _corner_of(tracepath):
    b = os.path.basename(tracepath)
    return b[len("trace_"):-len(".csv")] if b.startswith("trace_") else b


def seq_per_line(beats, base):
    """{line_offset: [phases...]} for DATA beats, in ts order."""
    lines = {}
    for b in sorted(beats, key=lambda r: r["ts"]):
        if L.classify(b, base) == "DATA":
            lines.setdefault(b["addr"] - base, []).append(b["phase"])
    return lines


def analyze_corner(rundir):
    tr = L.find_trace(rundir)
    base = L.page_base(rundir)
    if not tr or base is None:
        return None
    corner = _corner_of(tr)                       # nm (no hint) -> host_win_/phases_ filenames
    label = os.path.basename(os.path.normpath(rundir))  # dir name (WITH -nc/-owned hint) -> unique
    rows = L.load_trace(tr)
    beats = L.hdm_beats(rows)
    phases = L.load_phases(rundir, corner)
    # A host-op corner emits host_win_<corner>.csv (the C code dumps it only when the
    # measured op is a host op). The positive-control phase ALWAYS injects device TGEN
    # writes into the trace, so device_op_windows() is never empty even on host-op
    # corners — we must NOT decide the builder by emptiness. Prefer the host windows
    # whenever the file exists; device-op corners have no host_win file and fall back.
    wins = L.host_op_windows(rundir, corner); src = "host"
    if not wins:
        wins = L.device_op_windows(rows); src = "dev"
    ops = []
    for w in wins:
        bw = L.beats_in_window(beats, w["t0"], w["t1"])
        cls = {"DATA_AR": 0, "DATA_AW": 0, "OTHER_AR": 0, "OTHER_AW": 0, "NOADDR": 0}
        for b in bw:
            c = L.classify(b, base)
            if c == "NOADDR":
                cls["NOADDR"] += 1
            else:
                cls[c + ("_AW" if b["phase"] == "AW" else "_AR")] += 1
        ops.append(dict(idx=w["idx"], src=src, addr=w.get("addr"),
                        dir=w.get("dir"), hint=w.get("hint"),
                        phase=L.phase_of(w["t0"], phases) if phases else "?",
                        cls=cls, lines=seq_per_line(bw, base)))
    return dict(corner=corner, label=label, base=base, ops=ops)


def print_corner(r):
    print("\n=== %s  base=0x%x  (%d ops) ===" % (r.get("label", r["corner"]), r["base"], len(r["ops"])))
    print("%3s %4s %8s %3s %5s %4s %4s %4s %4s %4s  per-line(off:seq)" %
          ("op", "src", "phase", "dir", "hint", "D_AR", "D_AW", "O_AR", "O_AW", "NOA"))
    for o in r["ops"]:
        c = o["cls"]
        pl = " ".join("+%d:%s" % (off, "->".join(s)) for off, s in sorted(o["lines"].items()))
        hint = ("0x%x" % o["hint"]) if o.get("hint") is not None else "-"
        d = {0: "R", 1: "W"}.get(o.get("dir"), "-")
        print("%3d %4s %8s %3s %5s %4d %4d %4d %4d %4d  %s" %
              (o["idx"], o["src"], o["phase"], d, hint,
               c["DATA_AR"], c["DATA_AW"], c["OTHER_AR"], c["OTHER_AW"], c["NOADDR"], pl))


def main(argv):
    if len(argv) >= 3 and argv[1] == "--run":
        dirs = sorted(d for d in glob.glob(os.path.join(argv[2], "*")) if os.path.isdir(d))
    else:
        dirs = argv[1:]
    if not dirs:
        print(__doc__); return 1
    for d in dirs:
        r = analyze_corner(d)
        if r:
            print_corner(r)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
