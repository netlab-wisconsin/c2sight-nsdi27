/**
 * File: src/experiments/dram_rw_bwlat/rw_nt.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   THE FULL-LINE NON-TEMPORAL STORE KERNEL, header-only so it inlines into
 *   the pressure worker.
 *
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md §2.1, §3.3.
 *
 *   WHY NOT bw_host.c's bw_blk_write(). That kernel is `static inline` behind
 *   bw_host_stream() and walks a CONTIGUOUS 4 KiB block. This experiment's
 *   pressure walks a (CHA, IMC)-targeted LINE LIST, so the addresses are
 *   scattered by construction and the block kernel cannot express them.
 *
 *   WHY NOT plat_ops.c's host_store_nc(). That is one MOVNTI -- 8 bytes -- plus
 *   its own sfence. Eight bytes is a PARTIAL line: the write-combining buffer
 *   drains partially, and the memory controller can turn a partial write into
 *   a read-modify-write. That puts READ CAS on the WRITE panel, and since the
 *   x axis is a memory-side counter the corruption would be invisible in every
 *   issued-op column. Two 32 B stream stores per line is the contract, not an
 *   implementation detail.
 *
 *   THE FENCE IS PER GROUP, NEVER PER LINE. An sfence after every line
 *   serialises the write-combining drain, and the pool then measures fence
 *   latency instead of offering bandwidth -- the symptom is `achieved << target`
 *   at every rung, which reads like a machine ceiling rather than an instrument
 *   bug. G_RATE is what catches it, and only if the fence stays here.
 *
 *   THE CALLER MUST ALSO CARRY THE AVX2 PRAGMA. gcc will not inline a
 *   target("avx2") function into a caller without it, so every line would
 *   become a real call with an __m256i on the stack -- a large, silent
 *   slowdown that shifts the whole x axis down with nothing reporting it. The
 *   worker loop in rw_pressure.c sits inside its own push_options block for
 *   exactly this reason. Do NOT put -mavx2 in a module.mk instead: a
 *   directory-wide flag changes codegen for every file in it, and the one
 *   directory that would tempt someone (cha_imc_bottleneck) holds gd_press.c,
 *   whose issue pattern IS the frozen dram_bwlat figure's x axis.
 */

#ifndef RW_NT_H
#define RW_NT_H

#include <stdint.h>
#include <immintrin.h>

/* Lines per pacing token in WRITE mode. Eight lines = eight write-combining
 * buffers, inside SPR's ~10-12 per core, so every line of a token is still
 * open when the group's fence drains it. Past that the hardware evicts
 * buffers mid-token: the stores stay full-line and the traffic stays correct,
 * but "group x 64 B delivered by the deadline" stops being exactly true and
 * the offered load gets lumpier than the pacer believes. */
#define RW_NT_GROUP_MAX 8

/* Bytes one op moves. Two 32 B stream stores. */
#define RW_NT_LINE_BYTES 64

#pragma GCC push_options
#pragma GCC target("avx2")

/**
 * rw_nt_line - write ONE full 64 B cache line with two 32 B stream stores.
 *
 * @line MUST be 64 B aligned; _mm256_stream_si256 faults otherwise. The
 * pressure pool refuses a misaligned slice at arm time rather than rounding
 * the address down -- a rounded address is a DIFFERENT line than the pool
 * classified, so it would land on the wrong controller.
 */
static inline void rw_nt_line(volatile uint64_t *line, __m256i v)
{
    /* The volatile is dropped deliberately: the intrinsic takes a plain
     * pointer, and the ordering that matters here is the sfence in
     * rw_nt_group(), not per-store compiler ordering. */
    __m256i *p = (__m256i *)(uintptr_t)line;
    _mm256_stream_si256(p + 0, v);
    _mm256_stream_si256(p + 1, v);
}

/**
 * rw_nt_group - @g full lines off a line LIST, then ONE sfence.
 *
 * The empty asm barrier stops gcc from recognising the constant-store loop and
 * replacing it with a memset call, which would silently change the store type
 * the experiment is measuring.
 */
static inline void rw_nt_group(volatile uint64_t **lines, long c, long g,
                               __m256i v)
{
    for (long i = 0; i < g; i++)
        rw_nt_line(lines[c + i], v);
    _mm_sfence();
    __asm__ __volatile__("" ::: "memory");
}

#pragma GCC pop_options

/* 1 when every line of the slice is 64 B aligned. The pool's own line
 * granularity should guarantee this, but nothing in the slice's TYPE does,
 * and the failure mode without the check is a #GP inside a pinned worker
 * mid-window -- which loses the cell and can leave the pool half-armed. */
static inline int rw_nt_slice_aligned(volatile uint64_t **lines, long n)
{
    for (long i = 0; i < n; i++)
        if (((uintptr_t)lines[i] & 63u) != 0) return 0;
    return 1;
}

#endif /* RW_NT_H */
