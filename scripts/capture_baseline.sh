#!/usr/bin/env bash
# Capture the CLI surface of every built binary, so a migration can be diffed
# for accidental shape changes (lost option, changed exit code, renamed flag).
#
# Not a correctness test -- a tripwire. Pair it with
# scripts/capture_hw_baseline.sh, which captures actual measured numbers.
#
# Usage: bash scripts/capture_baseline.sh [outdir]
#   default outdir = log/refactor_baseline
# Take a second snapshot into a different dir and `diff -r` the two.
set -u
OUT=${1:-log/refactor_baseline}
rm -rf "$OUT"; mkdir -p "$OUT"

make -s all tests >/dev/null 2>&1 || { echo "build failed"; exit 1; }

for b in bin/*; do
    n=$(basename "$b")
    # No root, no FPGA: most tools print usage and exit non-zero. Both the text
    # and the exit code are part of the surface, so record both.
    timeout 10 "$b" --help >"$OUT/$n.help.txt" 2>&1
    echo "rc=$?" >>"$OUT/$n.help.txt"
done
ls bin/ | sort > "$OUT/binaries.txt"
echo "captured $(wc -l < "$OUT/binaries.txt") binaries into $OUT"
