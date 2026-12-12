/**
 * File: src/experiments/home_interference/hi_flush.h
 * Author: Peichen Guo
 * Description:
 *   header-only clflushopt-with-fallback shim for home_interference.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md.
 *
 *   clflushopt needs CPUID.(7,0):EBX[23]; on a part without it we fall back
 *   to the always-present clflush.  This is inline asm, not a compiler
 *   intrinsic, specifically so no -mclflushopt build flag is required --
 *   `make check` must stay green on any x86-64 laptop (tests/unit/module.mk).
 */
#ifndef HI_FLUSH_H
#define HI_FLUSH_H
#include <stdint.h>
#include <cpuid.h>
#include <emmintrin.h>

/* clflushopt needs CPUID.(7,0):EBX[23]; fall back to clflush so make check
 * stays green on any x86-64 laptop (unit-test rule, tests/unit/module.mk). */
extern int hi_flush_opt;                 /* set once by hi_flush_init() */

static inline void hi_flush_init_ptr(int *flag)
{
    unsigned a, b, c, d;
    *flag = __get_cpuid_count(7, 0, &a, &b, &c, &d) ? (int)((b >> 23) & 1) : 0;
}
static inline void hi_flush_line(volatile void *p)
{
    if (hi_flush_opt)
        __asm__ volatile("clflushopt (%0)" :: "r"(p) : "memory");
    else
        _mm_clflush((const void *)p);
}
#endif
