"""tlt_toolchain.py -- record the frozen capture toolchain as toolchain.json.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 1 Step 5,
plus deviation register section 11.15.

Every field here is an input to a trace's identity: change the QEMU binary, the
plugin header, or the -cpu model and the trace that comes out is a different
trace, not a rerun of the old one.  tlt_capture.py copies these fields verbatim
into each run's trace_manifest.json, which is the only reason a trace collected
today can be told apart from one collected after a QEMU upgrade.

The plan writes this as an inline heredoc.  It is a file instead because it has
to be re-run whenever the toolchain moves, and an inline snippet that must be
re-typed is a snippet that gets re-typed differently.

TWO RULES, both from section 11.15:

  1. The default QEMU is the SOURCE BUILD under $TLT_ROOT/toolchain, not the
     one on PATH.  Ubuntu 24.04's `qemu-user` package is compiled without TCG
     plugin support -- it rejects `-plugin` outright -- so `shutil.which` finds
     a binary that cannot capture a single trace.
  2. toolchain.json is written ONLY when the chosen binary passes its checks.
     This file is the record every capture and every test resolves QEMU
     through; overwriting a good record with an unusable one silently breaks
     both.  On failure nothing is written, the existing file is left alone, and
     the exit code is non-zero.  --force overrides, for the deliberate case of
     recording a toolchain that is known to be incomplete.

Usage:  python3 python/experiments/track_less_trace_sim/tlt_toolchain.py
        [--qemu /path/to/qemu-x86_64] [--root DIR] [--force]
"""
import argparse
import glob
import hashlib
import json
import os
import shutil
import subprocess
import sys

TLT_ROOT = os.environ.get(
    "TLT_ROOT", os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../log/track_less_trace_sim")))
CPU_MODEL = "Nehalem"          # plan section 0.6: no AVX, no ERMS


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _run(cmd):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        return (r.stdout + r.stderr).strip()
    except (OSError, subprocess.SubprocessError) as exc:
        return "ERROR: %s" % exc


def plugin_version(header):
    for line in open(header):
        if line.startswith("#define QEMU_PLUGIN_VERSION"):
            return int(line.split()[-1])
    raise SystemExit("%s: no QEMU_PLUGIN_VERSION line" % header)


def plugin_support(qemu):
    """`-plugin help` on a plugin-enabled build tries to dlopen help.so and
    fails on the FILE; a build without plugin support rejects the OPTION.
    Telling those two apart is the whole check."""
    out = _run([qemu, "-plugin", "help", "/bin/true"])
    if "cannot open shared object file" in out or "help.so" in out:
        return True, out
    return False, out


def find_qemu(root):
    """The source build first, PATH second.

    Returns (path_or_None, origin_string).  A source build lives at
    $TLT_ROOT/toolchain/qemu-<version>-install/bin/qemu-x86_64 (plan Task 1
    Step 3).  If several versions are installed the highest-sorting one wins
    and the others are named in the origin string, so a stale tree is visible
    rather than silently preferred."""
    found = sorted(p for p in glob.glob(root + "/toolchain/qemu-*-install/bin/qemu-x86_64")
                   if os.access(p, os.X_OK))
    if found:
        pick = found[-1]
        other = [p for p in found if p != pick]
        origin = "source build under %s/toolchain" % root
        if other:
            origin += " (also present, not chosen: %s)" % ", ".join(other)
        return pick, origin
    path = shutil.which("qemu-x86_64")
    if path:
        return path, ("PATH -- NO source build under %s/toolchain" % root)
    return None, "not found on PATH and no source build under %s/toolchain" % root


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qemu", default=None,
                    help="use this qemu-x86_64 instead of the source build / PATH search")
    ap.add_argument("--root", default=TLT_ROOT)
    ap.add_argument("--force", action="store_true",
                    help="write toolchain.json even when the chosen binary fails its checks")
    a = ap.parse_args()
    tc_dir = a.root + "/toolchain"
    header = tc_dir + "/qemu-plugin.h"
    tarball = tc_dir + "/qemu-8.2.2.tar.xz"
    for p in (header, tarball):
        if not os.path.exists(p):
            raise SystemExit("%s missing -- run trace plan Task 1 Step 4" % p)

    if a.qemu:
        qemu, origin = a.qemu, "--qemu"
    else:
        qemu, origin = find_qemu(a.root)
    if not qemu:
        raise SystemExit(
            "qemu-x86_64 %s.\nThe Ubuntu qemu-user package will NOT do: it is built "
            "without TCG plugin support (plan section 11.15).  Build 8.2.2 from "
            "%s with --enable-plugins." % (origin, tarball))
    print("qemu-x86_64: %s\n  origin: %s" % (qemu, origin), file=sys.stderr)

    ok, why = plugin_support(qemu)
    cpus = _run([qemu, "-cpu", "help"])
    tc = {
        "qemu_binary": qemu,
        "qemu_version_string": _run([qemu, "-version"]).splitlines()[0],
        "qemu_plugin_support": ok,
        "qemu_plugin_probe_output": why,
        "qemu_plugin_header": header,
        "qemu_plugin_header_sha256": sha256_file(header),
        "QEMU_PLUGIN_VERSION": plugin_version(header),
        "tarball_sha256": sha256_file(tarball),
        "cpu_model": CPU_MODEL,
        "cpu_model_available": any(
            line.split()[-1].strip('"') == CPU_MODEL or CPU_MODEL in line
            for line in cpus.splitlines()),
        "zstd": _run(["pkg-config", "--modversion", "libzstd"]),
        "cc_version": _run(["gcc", "--version"]).splitlines()[0],
        # No glib: qemu-plugin.h 8.2.2 pulls in only inttypes/stdbool/stddef,
        # so the plugin is plain C and libglib2.0-dev is not a dependency.
        "glib": None,
    }

    # Both of these make the record useless for capture, so both block the
    # write.  A file that says "no plugin support" is not a toolchain record;
    # it is a wrecked one, and it would have replaced a good one.
    problems = []
    if not ok:
        problems.append(
            "this qemu-x86_64 does not accept -plugin.\n"
            "    probe: %s\n"
            "    Ubuntu's qemu-user is built without plugin support (plan 11.15).\n"
            "    Build 8.2.2 from %s with --enable-plugins (plan Task 1 Step 3),\n"
            "    or pass --qemu <path to a plugin-enabled build>." % (why, tarball))
    if not tc["cpu_model_available"]:
        problems.append("-cpu %s is not listed by this build, so the frozen "
                        "capture environment of plan section 0.6 cannot be reproduced."
                        % CPU_MODEL)

    out = tc_dir + "/toolchain.json"
    if problems and not a.force:
        print(json.dumps(tc, indent=2))
        print("\nREFUSING to write %s:" % out, file=sys.stderr)
        for p in problems:
            print("  - %s" % p, file=sys.stderr)
        if os.path.exists(out):
            print("\n%s was NOT modified; the previous record still stands."
                  % out, file=sys.stderr)
        else:
            print("\nNo toolchain.json was written.", file=sys.stderr)
        print("Re-run with --force only if you mean to record an unusable "
              "toolchain.", file=sys.stderr)
        return 1

    with open(out, "w") as f:
        json.dump(tc, f, indent=2)
    print(json.dumps(tc, indent=2))
    if problems:
        print("\nWROTE %s ANYWAY (--force). It records a toolchain that cannot "
              "capture:" % out, file=sys.stderr)
        for p in problems:
            print("  - %s" % p, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
