/* tlt_marker.h -- ROI markers for traced workloads.
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md section 0.7
 *
 * xchg of a register with itself: a compiler never emits one, so the byte
 * pattern is unambiguous in the instruction stream, and running it natively
 * costs one register move and changes nothing.  The "memory" clobber is what
 * stops the compiler moving loads or stores across the marker, which is the
 * only reason the recorded ROI matches the source region.
 *
 * Copied verbatim into a traced workload's source tree by
 * python/experiments/track_less_trace_sim/tlt_fetch_build.py. */
#ifndef TLT_MARKER_H
#define TLT_MARKER_H
#define TLT_ROI_BEGIN() __asm__ __volatile__(".byte 0x48,0x87,0xdb" ::: "memory")  /* xchg %rbx,%rbx */
#define TLT_ROI_END()   __asm__ __volatile__(".byte 0x48,0x87,0xc9" ::: "memory")  /* xchg %rcx,%rcx */
#endif
