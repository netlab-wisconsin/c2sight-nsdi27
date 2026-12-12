/**
 * File: src/experiments/hitme_s1_batch/hs_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   PLACEMENT for the S1-home batch experiment: which physical lines a cell
 *   may use, and which core owns each of them. ds sections 3.6 and 3.7.
 *
 *   FOUR THINGS HAVE TO HOLD AT ONCE, and each is a way the bw-lat curve can
 *   turn into a plausible artifact:
 *
 *     home CHA        every pressure line and every probe victim homes to the
 *                     S1 CHA the cell names. `same` uses X, `diff` uses Y.
 *     VISIBLE SET     lines are chosen per `PA[16:6]` value with a FIXED depth
 *                     d, and the probe's victim set is RESERVED -- excluded
 *                     from every `same`-arm pressure pool. The apparent
 *                     conflict cardinality on this part is ~24 per
 *                     (CHA, PA[16:6]); a shared visible set would let the
 *                     pressure capacity-evict the victim's own A entry and the
 *                     curve would be a replacement ladder in a bandwidth
 *                     costume.
 *     IMC BALANCE     `same` and `diff` must drive the same controller
 *                     mixture. The PA -> box function is a measured GF(2) XOR
 *                     (imc_pa_mapping), so this is COMPUTED and then verified
 *                     line by line, not sampled. With the CHA fixed, box bit 2
 *                     is fixed too (it IS the reachability half), so a pool
 *                     balances over exactly TWO boxes.
 *     HOLDER SHARDING each visible set's d lines are spread round-robin over
 *                     the holder cores, so no single core's private cache
 *                     holds more than a few lines of one set. Concentrating a
 *                     set on one core makes the core's own L2 ways dirty-evict
 *                     the batch early, which destroys the A entries and shows
 *                     up as "allocation was insufficient".
 *
 *   ENUMERATION IS AT 64 B, NOT 256 B. The channel interleave granularity is
 *   256 B, so a 256 B walk visits only a quarter of the `PA[16:6]` values and
 *   the "visible set" axis would be a quarter of itself with no diagnostic
 *   (ds section 3.7). The box balance is instead enforced per set, on top of
 *   the full enumeration.
 *
 *   PURE. Arithmetic over a measured plat_addr_map_t plus the measured iMC XOR
 *   table (reused from ../hitme_bwlat/hb_pool.h -- one copy of a measured
 *   constant, not two). No hardware, no privilege: tests/unit/hs_pool_test.c
 *   drives all of it with a synthetic map.
 */

#ifndef __HS_POOL_H__
#define __HS_POOL_H__

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_addr_map.h"

#define HS_MAX_SETS   2048          /* PA[16:6]                              */
#define HS_MAX_CORES  32
#define HS_MAX_DEPTH  64

/* A selected pool. The four arrays are parallel and the pool owns them. */
typedef struct {
    void    **virt;
    uint64_t *phys;
    uint32_t *set;          /* PA[16:6] of each line                         */
    int8_t   *box;          /* iMC box of each line                          */
    int16_t  *core;         /* holder-core SLOT (0..ncores-1), -1 unassigned */
    size_t    n;
    size_t    cap;
    int       cha;
    int       depth;        /* d, as requested                               */
    int       nsets;        /* distinct visible sets that reached depth d    */
    int       nsets_short;  /* sets that could not reach d                   */
} hs_pool_t;

int  hs_pool_init(hs_pool_t *p, size_t cap);
void hs_pool_free(hs_pool_t *p);

/* What a fill must satisfy. @only_set >= 0 keeps ONLY that visible set (the
 * victim pool); @exclude_set >= 0 skips it (every `same`-arm pressure pool
 * skips the reserved victim set). They are mutually exclusive; passing both
 * is a caller bug and the fill refuses (returns 0). */
typedef struct {
    int      cha;
    int      depth;         /* lines per visible set; <= HS_MAX_DEPTH        */
    int      only_set;      /* -1 = every set                                */
    int      exclude_set;   /* -1 = exclude none                             */
    uint64_t step;          /* enumeration stride in bytes; 64 unless a test
                             * is deliberately coarsening it                 */
} hs_pool_req_t;

/* Walk [@vbase, @vbase + @bytes) whose first line has physical address
 * @pbase (ONE physically contiguous chunk -- a 1 GiB hugepage) and select
 * lines matching @req, balanced over the iMC boxes WITHIN each visible set.
 * @skip_phys/@nskip is an optional already-claimed exclusion list (sorted by
 * the caller, or unsorted -- it is searched linearly only when small).
 * Returns the number of lines appended. */
size_t hs_pool_fill(hs_pool_t *p, const plat_addr_map_t *m,
                    void *vbase, uint64_t pbase, uint64_t bytes,
                    const hs_pool_req_t *req,
                    const uint64_t *skip_phys, size_t nskip);

/* Assign holder-core slots round-robin WITHIN each visible set, so a set's d
 * lines land on min(d, @ncores) different cores and no (core, set) pair holds
 * more than ceil(d / @ncores) lines. Returns the realised maximum lines per
 * (core, visible set) -- the number G_HOLDER_RESIDENCY compares against its
 * frozen cap. Returns -1 on a bad argument. */
int hs_pool_shard(hs_pool_t *p, int ncores);

/* The lines assigned to core slot @slot, as indices into @p. Returns the
 * count written to @out (at most @max). */
size_t hs_pool_core_lines(const hs_pool_t *p, int slot,
                          uint32_t *out, size_t max);

/* ---- verification, for the manifest and the gates ----------------------- */

typedef struct {
    size_t n;
    size_t n_cha_ok;        /* lines whose predicted CHA == the pool's       */
    size_t n_set_ok;        /* lines the map could answer a set index for    */
    size_t box_count[8];
    int    nbox_seen;
    double box_imbalance;   /* max |share - 1/nbox_seen| over the seen boxes */
    int    depth_min, depth_max;   /* realised lines per contributing set    */
    int    max_per_core_set;       /* the sharding cap, -1 if not sharded    */
} hs_pool_audit_t;

void hs_pool_audit(const hs_pool_t *p, const plat_addr_map_t *m,
                   hs_pool_audit_t *out);

/* "0:512;2:512" -- the sorted box:count vector, for imc_mix_id. */
char *hs_pool_box_vector(const hs_pool_audit_t *a, char *buf, size_t n);

/* 1 iff no physical line appears in both pools. @scratch must hold
 * a->n + b->n uint64_t. */
int hs_pool_disjoint(const hs_pool_t *a, const hs_pool_t *b, uint64_t *scratch);

/* 1 iff the two mixtures match within @tol on every box that either sees.
 * This is G_IMC_BALANCE: same- and diff-arm pressure must drive the same
 * controller mixture, or the arms differ in memory path as well as CHA. */
int hs_pool_imc_match(const hs_pool_audit_t *a, const hs_pool_audit_t *b,
                      double tol);

#endif /* __HS_POOL_H__ */
