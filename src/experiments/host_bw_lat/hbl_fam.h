/**
 * File: src/experiments/host_bw_lat/hbl_fam.h
 * Author: Peichen Guo
 * Description:
 *   The rsf_bwlat pressure pool's address cursor (ds 2026-09-05 s3.3-s3.5).
 *
 *   A `--pool-cha same|diff` pressure does not walk a contiguous stripe: its
 *   lines are the FAMILY of one home CHA inside each of k 1 GiB windows -- a
 *   coset of the PA->CHA XOR kernel, 2^m lines per window, 1/32 of the window
 *   -- walked in Gray-code order exactly as the probe walks its own family
 *   (host_bw_lat_probe.c hbl_fam_step()).  The flat index space is
 *   [0, k << m): window = idx >> m, Gray index gi = idx & (2^m - 1), and
 *   consecutive members differ by ONE basis vector, basis[ctz(gi + 1)], so a
 *   step is an xor and the address arithmetic never touches memory.  Only a
 *   window edge or a wrap re-computes the member with plat_walk_addr().
 *
 *   PURE, and header-only, so tests/unit/hbl_fam_test.c can include it
 *   without linking the probe: the split and the stepper are the two things
 *   here that can be wrong silently -- a worker that skipped a window or a
 *   cursor that walked off its family would still deliver bandwidth.
 */
#ifndef HBL_FAM_H
#define HBL_FAM_H

#include <stdint.h>
#include "platform/plat_walk.h"

/* One pool window: its family (solved on the HOME socket's table for the
 * pool's CHA), its virtual base, its physical base, and the two hammer
 * readings the manifest records. */
typedef struct {
    plat_walk_t fam;
    char       *va;
    uint64_t    pa;
    int         base_cha;   /* the window's first line's HOME CHA           */
    int         rs_cha;     /* the family's REQUESTER-socket CHA, -1 unread,
                             * -2 when sampled members disagreed            */
} hbl_fwin_t;

typedef struct {
    const hbl_fwin_t *fw;
    int               nfw;
    uint32_t          m;          /* every window's family has 2^m members  */
    uint64_t          i_start;    /* this worker's flat range               */
    uint64_t          i_count;
    uint64_t          idx;        /* the current member's flat index        */
    uint64_t          pa_cur;     /* ... and its PA                         */
} hbl_fam_cursor_t;

/* Point the cursor at flat index @idx (a full plat_walk_addr recompute). */
static inline void hbl_fam_seek(hbl_fam_cursor_t *c, uint64_t idx)
{
    const uint64_t mask = (1ULL << c->m) - 1;
    const hbl_fwin_t *w = &c->fw[idx >> c->m];
    c->idx    = idx;
    c->pa_cur = plat_walk_addr(&w->fam, (uint32_t)(idx & mask), 1);
}

/* Return the CURRENT member's VA and advance one Gray step.  Cheap path: the
 * same window and gi + 1, an xor of basis[ctz(gi + 1)]; a window edge or the
 * end of the worker's range re-seeks. */
static inline char *hbl_fam_next(hbl_fam_cursor_t *c)
{
    const uint64_t mask = (1ULL << c->m) - 1;
    const hbl_fwin_t *w = &c->fw[c->idx >> c->m];
    char *va = w->va + (c->pa_cur - w->pa);
    const uint64_t nx = c->idx + 1;
    if (nx >= c->i_start + c->i_count) { hbl_fam_seek(c, c->i_start); return va; }
    if ((nx & mask) == 0)              { hbl_fam_seek(c, nx);         return va; }
    c->pa_cur ^= w->fam.basis[__builtin_ctzll(nx & mask)];
    c->idx = nx;
    return va;
}

/* Cut the pool's flat index space [0, nfw << m) into @n contiguous ranges,
 * worker i getting [i*T/n, (i+1)*T/n) with both ends rounded DOWN to a
 * multiple of @chunk_lines (the kernels consume whole chunks), and never
 * shorter than one chunk.  Cursors of workers >= n are left alone.  Returns
 * the LAST worker's range length in lines (0 for n <= 0) -- the caller reports
 * it as the rung's stripe.  Must be called with the workers parked. */
static inline uint64_t hbl_fam_split(hbl_fam_cursor_t *cs, int nworkers, int n,
                                     const hbl_fwin_t *fw, int nfw, uint32_t m,
                                     uint64_t chunk_lines)
{
    if (n > nworkers) n = nworkers;
    if (n <= 0 || nfw <= 0 || chunk_lines == 0) return 0;
    const uint64_t T = (uint64_t)nfw << m;
    uint64_t per = 0;
    for (int i = 0; i < n; i++) {
        uint64_t a = (T * (uint64_t)i) / (uint64_t)n;
        uint64_t b = (T * (uint64_t)(i + 1)) / (uint64_t)n;
        a -= a % chunk_lines;
        b -= b % chunk_lines;
        if (b < a + chunk_lines) b = a + chunk_lines;
        if (b > T) b = T;
        if (b < a + chunk_lines) { a = T - chunk_lines; b = T; }
        cs[i].fw = fw; cs[i].nfw = nfw; cs[i].m = m;
        cs[i].i_start = a; cs[i].i_count = b - a;
        hbl_fam_seek(&cs[i], a);
        per = b - a;
    }
    return per;
}

#endif /* HBL_FAM_H */
