/**
 * File: include/experiments/dcoh_geometry/dg_family.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The families dcoh_geom_probe hands to the TGEN walker, as pure functions
 *   (spec doc/specs/2026-08-24-dcoh-geometry-ds.zh.md §2 "F(B)", §3.2, §3.3).
 *   A family is BASE ^ span{K_j}; here every K_j is ONE PA bit (or, for the
 *   pairscan, the XOR of two).  The struct carries a plat_walk_t so the golden
 *   model (plat_walk_addr / plat_walk_acc) is the one the walker's other
 *   callers use -- one function, not a second copy.  PURE: no I/O, no hardware.
 *   tests/unit/dcoh_geom_test.c pins every function here.
 */
#ifndef __DG_FAMILY_H__
#define __DG_FAMILY_H__

#include <stddef.h>
#include <stdint.h>
#include "platform/plat_walk.h"

#define DG_BIT_LO 6      /* lowest flippable PA bit: the line offset is fixed   */
#define DG_BIT_HI 29     /* highest: a 1 GiB window has PA[29:6] free (spec §3.2) */

typedef struct {
    char        name[32];   /* CSV `family` column: "C0" "T29.28.27" "b12" "H4" "b12^b20" "W5" */
    plat_walk_t w;          /* base / basis[] / m; cha = -1, set = PLAT_WALK_SET_FREE */
    uint32_t    nlines;     /* 2^m, or the walked prefix N (dg_family_prefix)          */
} dg_family_t;

/* F(bits): basis[j] = 1 << bits[j]. nbits 0 is the one-line family (calib0).
 * Returns -1 on a bad bit (outside [DG_BIT_LO, DG_BIT_HI]), a duplicate, or
 * nbits > PLAT_WALK_MAX_M. */
int dg_family_bits(dg_family_t *f, const char *name, uint64_t base, const int *bits, int nbits);
/* F(fixed ∪ {b}) with name "b<b>"; b must not be in fixed. */
int dg_family_flip(dg_family_t *f, uint64_t base, const int *fixed, int nfixed, int b);
/* fixed plus the mask (1<<b1) ^ (1<<b2), name "b<b1>^b<b2>". */
int dg_family_pair(dg_family_t *f, uint64_t base, const int *fixed, int nfixed, int b1, int b2);
/* F(bits) but only the first n addresses are walked (TIMES = n), name "W<n>".
 * 1 <= n <= 2^nbits. */
int dg_family_prefix(dg_family_t *f, uint64_t base, const int *bits, int nbits, uint32_t n);

/* G-A (spec §5.3): base 64 B aligned and inside [win_pa, win_pa + win_bytes);
 * every mask non-zero, distinct, 1 or 2 bits, all inside PA[DG_BIT_HI:DG_BIT_LO];
 * every one of the nlines addresses inside the window. 0 ok, -1 refused. */
int dg_family_check(const dg_family_t *f, uint64_t win_pa, uint64_t win_bytes);

uint64_t dg_family_addr(const dg_family_t *f, uint32_t i);   /* binary order (gray = 0) */
uint64_t dg_family_acc(const dg_family_t *f, uint32_t n);    /* the walker's ACC after n */

/* "0x20000000;0x10000000" -- the CSV `masks` column. -1 if @n is too small. */
int dg_family_masks_str(const dg_family_t *f, char *out, size_t n);

/* The per-round BASE offset (spec §3.2): splitmix64(seed, round), reduced to
 * [0, 1 GiB) and 64 B aligned. Deterministic; rounds differ. */
uint64_t dg_base_offset(uint64_t seed, int round);

#endif
