/**
 * File: include/experiments/device_admission/da_addr.h
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   L3 (device_admission), PURE: the target set T and the prefill set P of the
 *   allocation/replacement experiment, plus the R_GEOM verifier that decides
 *   whether they are legal.
 *
 *   Design authority: doc/specs/2026-09-08-device-allocation-replacement-ds.zh.md
 *   sections 2 (terminology), 3 (address construction) and 5 (R_GEOM).
 *
 *   THE ONE IDEA. The DCOH host cache maps a PA to a BUCKET with a set of PA
 *   bits (the "bucket bits"); the remaining bits inside the window are TAG
 *   bits, which the bucket map ignores. A bucket holds `ways` lines. So:
 *
 *     - vary bucket bits  -> a different bucket
 *     - vary tag bits     -> the same bucket, a different line
 *
 *   T spreads `batch_lines` addresses evenly over every bucket; P fills the
 *   same buckets to `ways` with different tags. One separator tag bit is 0 for
 *   every T address and 1 for every P address, which is what makes them
 *   disjoint by construction rather than by a search.
 *
 *   The bucket map itself is NOT measured here. It is an input, taken from a
 *   verified dcoh_geometry artifact and passed in on the CLI; this module
 *   refuses any bit the caller did not name. Never extrapolate the map onto a
 *   PA bit the geometry run did not classify (ds section 3).
 */
#ifndef __DA_ADDR_H__
#define __DA_ADDR_H__

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_addr_map.h"
#include "platform/plat_walk.h"

#define DA_MAX_BITS   24     /* PA[29:6] of a 1 GiB window                    */
#define DA_MAX_BUCKET 65536  /* 2^16; the R_GEOM histogram is a flat array    */
#define DA_NPORT      2      /* the two CAFU engines                          */

/* The measured DCOH host-cache geometry, as the caller states it. */
typedef struct {
    int bucket_bits[DA_MAX_BITS];  /* PA bits that select the bucket          */
    int nbucket_bits;
    int tag_bits[DA_MAX_BITS];     /* PA bits the bucket map ignores          */
    int ntag_bits;
    int ways;                      /* lines one bucket holds at once (W)      */
    int hmc_lines;                 /* total capacity in lines; == ways << nbucket_bits */
} da_geom_t;

/* One walker family: a base plus m XOR masks, enumerated by plat_walk_addr().
 * `nlines` is always 1 << w.m here — the experiment never walks a prefix. */
typedef struct {
    plat_walk_t w;
    uint32_t    nlines;
    char        name[24];
} da_fam_t;

/* T and P, already split across the two ports. Index 0 is port 1 (the legacy
 * engine) and index 1 is port 0, in the order the runner arms them. */
typedef struct {
    da_fam_t t[DA_NPORT];
    da_fam_t p[DA_NPORT];
    uint32_t batch_lines;    /* |T| = B                                       */
    uint32_t prefill_lines;  /* |P|                                           */
    int      per_bucket;     /* targets per bucket = B >> nbucket_bits        */
    int      split_bit;      /* the bucket bit that separates the two ports   */
    int      sep_bit;        /* the tag bit that separates T (0) from P (1)   */
    uint64_t base_t;         /* T's base PA; port 1's family base             */
    uint64_t base_p;
    uint64_t seed;
} da_plan_t;

/* What R_GEOM measured, so the runner can put it in the manifest instead of
 * only a pass/fail. */
typedef struct {
    uint32_t n_buckets;          /* buckets the map can reach = 1 << nbucket_bits */
    uint32_t t_buckets_touched;  /* buckets holding at least one target       */
    uint32_t p_buckets_touched;
    int      t_max_per_bucket;
    int      t_min_per_bucket;
    int      p_max_per_bucket;
    int      p_min_per_bucket;
    int      disjoint;           /* 1 when T and P share no address           */
    int      p_fills;            /* 1 when every target bucket holds `ways` P lines */
    uint32_t t_dupes;            /* addresses T issues more than once         */
} da_geom_qc_t;

/* Parse "6,8,9,10" into @out. Returns the count, or -1 on a malformed list, a
 * duplicate, a bit outside [lo,hi], or more than @max entries. */
int da_bits_parse(const char *s, int *out, int max, int lo, int hi);

/* Fill @g from two CLI bit lists plus ways/capacity, and check they mesh:
 * every bit distinct, no bit in both lists, and ways << nbucket_bits ==
 * hmc_lines. Returns 0, or -1 with a reason in @why. */
int da_geom_init(da_geom_t *g, const char *bucket_list, const char *tag_list,
                 int ways, int hmc_lines, char *why, size_t why_len);

/* The bucket index of @pa under @g: the bucket bits, gathered low to high in
 * the order they appear in g->bucket_bits. */
uint32_t da_bucket_of(const da_geom_t *g, uint64_t pa);

/* Build T and P for @batch_lines targets inside [win_pa, win_pa+win_bytes).
 *
 * @seed picks the tag constant both sets share, so a different seed is a
 * different set of LINES over the SAME buckets. Returns 0, or -1 with a reason
 * in @why (the usual one being "this B does not divide into the bucket count",
 * or "not enough verified tag bits to separate T, P and the seed").
 */
int da_plan_build(da_plan_t *pl, const da_geom_t *g,
                  uint64_t win_pa, uint64_t win_bytes,
                  uint32_t batch_lines, uint64_t seed,
                  char *why, size_t why_len);

/* R_GEOM (ds section 5). Enumerates every address of both sets, fills @qc, and
 * returns 0 only when: T and P are disjoint, no bucket holds more than `ways`
 * targets, T has no duplicate address, every address is 64 B aligned and
 * inside the window, and P fills every target bucket to `ways`.
 *
 * @qc may be NULL. @why receives the first failed condition. */
int da_plan_check(const da_plan_t *pl, const da_geom_t *g,
                  uint64_t win_pa, uint64_t win_bytes,
                  da_geom_qc_t *qc, char *why, size_t why_len);

/* The i-th address of a family, and the walker digest over its first @n
 * addresses — the golden model TGEN_WALK_ACC is checked against. */
uint64_t da_fam_addr(const da_fam_t *f, uint32_t i);
uint64_t da_fam_acc(const da_fam_t *f, uint32_t n);

/* "0x40;0x100;..." — the family's masks, for the manifest. Returns 0, or -1
 * when @out is too small (never truncates silently). */
int da_fam_masks_str(const da_fam_t *f, char *out, size_t n);

#endif /* __DA_ADDR_H__ */
