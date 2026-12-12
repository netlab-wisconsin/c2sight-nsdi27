"""tlt_workloads.py -- the pre-registered workload / ROI table (plan section 0.9).

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 7 Step 3.

THE `expect` COLUMN IS FROZEN.  Every row of WORKLOADS was written BEFORE any
capture, and no `expect` value is ever edited after a capture -- not even when
the measurement disagrees with it.  A disagreement is a finding: it goes into
the "expected vs measured" table of
doc/opened_issues/track_less_trace_sim/README.md, together with the measured
census from that trace's trace_manifest.json.  Editing `expect` afterwards
would turn a pre-registration into a post-hoc story.

`gates()` in tlt_manifest.py never reads `expect`; the manifest only carries it
through verbatim, and the expected-vs-measured comparison is done by a human.

The rest of the module is the frozen capture environment of plan section 0.6.
Change ANY of it -- CFLAGS, LDFLAGS, QEMU_CPU, ENV, ZSTD_LEVEL -- and what
comes out is a new trace_id, not a rerun of an old trace.
"""
import os

# ---- frozen capture environment (plan section 0.6) ------------------------
TLT_ROOT = os.environ.get(
    "TLT_ROOT", os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../log/track_less_trace_sim")))

# -march=x86-64-v2 is SSE4.2 without AVX, matching QEMU_CPU: the widest access
# the guest can make is 16 B, so one TCG callback is one architectural access.
# -fno-tree-loop-distribute-patterns stops gcc turning a copy loop into memcpy.
# -fno-pie/-no-pie keeps .bss/.data at static addresses across two captures.
CFLAGS = ["-O2", "-march=x86-64-v2", "-fno-tree-loop-distribute-patterns",
          "-fno-pie", "-g0"]
LDFLAGS = ["-no-pie"]
QEMU_CPU = "Nehalem"                       # no AVX, no ERMS

# The environment block lives on the guest stack: one changed byte moves every
# stack address, so the env is fixed here and copied into every manifest.
ENV = {"PATH": "/usr/bin:/bin", "HOME": "/nonexistent", "LANG": "C",
       "LC_ALL": "C", "OMP_NUM_THREADS": "1"}

SYS_OK = {96, 228}                         # gettimeofday, clock_gettime
SYS_ADDR_SPACE = {9, 10, 11, 12, 28}       # mmap(anon), mprotect, munmap,
                                           # brk, madvise
MAX_CACHE_BYTES = 16 << 20                 # gate G-T4 asks for 2x this
ZSTD_LEVEL = 3                             # deterministic and fast
W = TLT_ROOT + "/workloads"                # where Task 8 builds the binaries

# SPEC CPU is the twelfth and thirteenth row of the plan's section 0.9 table.
# It is deliberately NOT in WORKLOADS: this box has no SPEC installation, the
# two ROIs would be `roi=count` intervals that only a pilot run can pick, and
# section 0.9 registers no expectation for them (plan section 0.10 item 6).
# An entry with an invented roi_start/roi_end would be a capture command that
# silently produces the wrong trace, which is worse than an absent row.
SPEC_PENDING = ("spec_mcf_r", "spec_omnetpp_r")

# ---- the pre-registered table (plan section 0.9) --------------------------
# roi keys: marker mode carries {mode, skip, count}; count mode carries
# {mode, start, end}.  They map onto the plugin options roi=, roi_skip=,
# roi_count=, roi_start=, roi_end= and onto the same names in
# plugin_counts.kv, with the roi_ prefix dropped inside this nested dict.


def _stream(kind, n, ntimes=3):
    """One STREAM row: kind is copy | iter | triad, n is STREAM_ARRAY_SIZE.

    Every STREAM ROI is `marker skip 1 count 1` -- the markers sit inside the
    timed kernel, so trial 0 (the cold one) is skipped and trial 1 is traced.
    The caller adds `expect`.
    """
    return dict(build="stream", variant=kind,
                defines={"STREAM_ARRAY_SIZE": n, "NTIMES": ntimes},
                binary="%s/stream/stream_%s_%d" % (W, kind, n),
                argv=[], inputs=[],
                roi=dict(mode="marker", skip=1, count=1))


WORKLOADS = {
    # mem 2048, R 2048, W 0, size 8 x2048, unique_lines 1024; reuse = 1024 cold
    # (bucket 40) + 1024 at distance 1023 (bucket 10); 2 inner marker records.
    "synth_scan2_1k": dict(
        build="repo", binary="bin/tlt_synth",
        argv=["--pattern", "scan2", "--lines", "1024"], inputs=[],
        roi=dict(mode="marker", skip=0, count=2),
        expect=dict(records_mem=2048, op_r=2048, op_w=0, size_8=2048,
                    unique_lines_64b=1024, unsupported=0,
                    covers_max_cache=False)),

    # mem 8192: R 4096 (size 8, all on ONE line) + W 4096 (size 1, each on its
    # own line, byte_mask = 1<<7); unique_lines 4097; the hot line's reuse
    # distance is 1, x4095.
    "synth_hotcold_4k": dict(
        build="repo", binary="bin/tlt_synth",
        argv=["--pattern", "hotcold", "--lines", "4096"], inputs=[],
        roi=dict(mode="marker", skip=0, count=1),
        expect=dict(records_mem=8192, op_r=4096, op_w=4096, size_8=4096,
                    size_1=4096, unique_lines_64b=4097, unsupported=0)),

    # one Copy trial: R = W = 131072*8/16 = 65536 (16 B SSE), purely sequential.
    "stream_copy_small": dict(
        _stream("copy", 131072),
        expect=dict(op_r=65536, op_w=65536, footprint_bytes=2 << 20,
                    unsupported=0, covers_max_cache=False)),

    "stream_copy_large": dict(
        _stream("copy", 16777216),
        expect=dict(op_r=8388608, op_w=8388608, footprint_bytes=256 << 20,
                    unsupported=0, covers_max_cache=True)),

    # markers wrap one whole k-iteration (Copy -> Scale -> Add -> Triad), so
    # this row is the cross-kernel reuse case.
    "stream_iter_small": dict(
        _stream("iter", 131072),
        expect=dict(footprint_bytes=3 << 20, unsupported=0,
                    syscalls_only=[96, 228], syscalls_max=8)),

    "stream_iter_large": dict(
        _stream("iter", 16777216),
        expect=dict(footprint_bytes=384 << 20, unsupported=0,
                    covers_max_cache=True)),

    # supplementary: two read streams and one write stream.
    "stream_triad_large": dict(
        _stream("triad", 16777216),
        expect=dict(unsupported=0, covers_max_cache=True)),

    # one trial = 3 PageRankPull sweeps; footprint about 6 MB; at least one
    # mmap and one munmap from the kernel's pvector allocation.
    "gapbs_pr_g16": dict(
        build="gapbs", binary="%s/gapbs/pr" % W,
        argv=["-f", "%s/gapbs/g16.sg" % W, "-i", "3", "-t", "1e-4", "-n", "2"],
        inputs=["%s/gapbs/g16.sg" % W],
        roi=dict(mode="marker", skip=1, count=1),
        expect=dict(unsupported=0, covers_max_cache=False,
                    syscalls_addr_space="ge1")),

    # footprint about 90 MB; the 8 MB contrib array is reused at random.
    "gapbs_pr_g20": dict(
        build="gapbs", binary="%s/gapbs/pr" % W,
        argv=["-f", "%s/gapbs/g20.sg" % W, "-i", "3", "-t", "1e-4", "-n", "2"],
        inputs=["%s/gapbs/g20.sg" % W],
        roi=dict(mode="marker", skip=1, count=1),
        expect=dict(unsupported=0, covers_max_cache=True)),

    # pre-registered to FAIL G-T2: the top-down step uses compare_and_swap, so
    # lock > 0.  Kept as the atomic census, out of the V1 main line.
    "gapbs_bfs_g20": dict(
        build="gapbs", binary="%s/gapbs/bfs" % W,
        argv=["-f", "%s/gapbs/g20.sg" % W, "-n", "2"],
        inputs=["%s/gapbs/g20.sg" % W],
        roi=dict(mode="marker", skip=1, count=1),
        expect=dict(unsupported="gt0")),
}
