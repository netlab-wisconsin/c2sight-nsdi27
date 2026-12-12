/**
 * File: src/experiments/hitme_bwlat/hb_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   PLACEMENT: which physical lines a cell is allowed to use. ds section 3.5.
 *
 *   Four constraints have to hold at once and every one of them is a way a
 *   bwlat curve can be a plausible artifact:
 *
 *     home CHA      probe victims and same-arm pressure both home to S0 CHA X;
 *                   diff-arm pressure homes to a different S0 CHA Y.
 *     SET HALF      probe and pressure live in DISJOINT halves of the
 *                   PA[16:6] set index. HitMe is indexed by the SAME PA[16:6]
 *                   as the LLC and the local SF (measured, 82-mask flip scan,
 *                   empty kernel) and its per-(CHA,set) conflict cardinality
 *                   is ~24 -- so a shared set half would let the pressure
 *                   CAPACITY-EVICT the probe's stale entries and the curve
 *                   would be a replacement ladder wearing a bandwidth costume.
 *     IMC BALANCE   same- and diff-arm pressure must drive the same mixture of
 *                   memory controllers. imc_box is a pure GF(2) XOR of a few
 *                   PA bits (measured; imc_pa_mapping), so this is COMPUTED
 *                   and then verified per line, not sampled.
 *     REACHABILITY  a CHA reaches only HALF the controllers, because the high
 *                   CHA-id bit and the controller-PAIR bit are the same
 *                   address function. Y must therefore come from X's own
 *                   reachability half or G_IMC_BALANCE is unsatisfiable and
 *                   the failure looks exactly like undersampling.
 *
 *   PURE. Everything here is arithmetic over a measured plat_addr_map_t plus
 *   the measured imc XOR table; no hardware, no privilege. That is what lets
 *   tests/unit/hb_pool_test.c drive it with a synthetic map.
 */

#ifndef __HB_POOL_H__
#define __HB_POOL_H__

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_addr_map.h"

/* ---- the measured PA -> iMC box function --------------------------------
 * doc/opened_issues/imc_pa_mapping/README.md; model artifact
 * log/imc_pa_mapping/<run>/imc_model.json, "model_verdict": "gf2_xor",
 * holdout accuracy 1.0 over 282 addresses, table window-invariant over four
 * 1 GiB windows on both sockets.
 *
 *   box_bit0 = 0                                   (only even boxes exist)
 *   box_bit1 = PA[8] ^ PA[14] ^ PA[22]
 *   box_bit2 = PA[8] ^ PA[11] ^ PA[17] ^ PA[25]
 *
 * The active boxes are {0, 2, 4, 6}. Bit 2 is also the reachability half:
 * CHA 0..15 reach {0,2}, CHA 16..31 reach {4,6}.
 *
 * The lowest PA bit in the table is 8, so the CHANNEL INTERLEAVE GRANULARITY
 * IS 256 B, not one line: four consecutive lines share a controller. A pool
 * enumerated with a 64 B step is not sweeping controllers, and an
 * imc_cas_vector judged on it is judged on a mixture the enumerator invented.
 * hb_pool_imc_box() is the one place that knows this. */
int hb_pool_imc_box(uint64_t pa);

/* The controller-reachability half of a CHA id: 0 for the boxes {0,2}, 1 for
 * {4,6}. Returns -1 for a negative id. Y is a legal diff-CHA for X only when
 * the two halves match. */
int hb_pool_cha_half(int cha);

/* 1 iff @y is a legal diff-CHA for victim @x: a different slice in the same
 * reachability half. */
int hb_pool_diff_cha_ok(int x, int y);

/* The PA[16:6] set index under @m's VERIFIED range, and its half. The half is
 * the top bit of the index -- PA[16] with the measured 6:16 range -- which
 * splits the 2048 sets into two contiguous, equal, disjoint groups.
 * hb_pool_set_half() returns -1 when @m's set range was never verified: a
 * caller must NOT fall back to a guessed PA[16:6] (plat_addr_map.h's own
 * rule), because a wrong half silently merges the two pools. */
int hb_pool_set_half(const plat_addr_map_t *m, uint64_t pa);

/* ---- enumeration --------------------------------------------------------- */

/* What a pool must satisfy. @cha < 0 means "any"; @set_half < 0 means "any";
 * @imc_box < 0 means "any". @step is the PA stride the enumerator walks in
 * bytes and MUST be recorded in the manifest -- see the 256 B note above.
 * @stride_lines is applied on top of the filter, so a caller that wants one
 * line per 256 B controller block passes step = 256. */
typedef struct {
    int      cha;
    int      set_half;
    int      imc_box;
    uint64_t step;
} hb_pool_req_t;

/* A selected pool: parallel virt/phys arrays the caller owns. */
typedef struct {
    void    **virt;
    uint64_t *phys;
    size_t    n;
    size_t    cap;
} hb_pool_t;

int  hb_pool_init(hb_pool_t *p, size_t cap);
void hb_pool_free(hb_pool_t *p);

/* Walk [@vbase, @vbase + @bytes) whose first line has physical address
 * @pbase (one physically contiguous chunk), appending every line that matches
 * @req until the pool is full. Returns the number APPENDED. A line whose CHA
 * or set the map cannot answer for is skipped, never guessed. */
size_t hb_pool_fill(hb_pool_t *p, const plat_addr_map_t *m,
                    void *vbase, uint64_t pbase, uint64_t bytes,
                    const hb_pool_req_t *req);

/* Fill @p with @want lines balanced EQUALLY over the boxes listed in
 * @boxes[@nbox], round-robin, so the backing-IMC mixture is a construction
 * rather than a statistic (the "computed then verified" rule above). Returns
 * the number appended; short of @want means the window ran out.
 * @skip_phys/@nskip is an optional exclusion list (already-claimed lines),
 * kept sorted by the caller; pass NULL/0 for none. */
size_t hb_pool_fill_balanced(hb_pool_t *p, const plat_addr_map_t *m,
                             void *vbase, uint64_t pbase, uint64_t bytes,
                             int cha, int set_half, uint64_t step,
                             const int *boxes, int nbox, size_t want,
                             const uint64_t *skip_phys, size_t nskip);

/* Take @n lines off the FRONT of @p into @out (which must have room), and
 * advance @p's cursor past them. This is how one-shot probe banks are handed
 * out: a probe line is used ONCE (a HitMe hit deallocates the entry it hit),
 * so a bank is never rewound. Returns the number taken. */
size_t hb_pool_take(hb_pool_t *p, size_t *cursor, size_t n,
                    void **out_virt, uint64_t *out_phys);

/* Verification, for the manifest and for G_IMC_BALANCE / G_CHA_REL /
 * G_SET_SPLIT: recount @p line by line and report what it actually holds. */
typedef struct {
    size_t n;
    size_t n_cha_ok;        /* lines whose predicted CHA == @cha            */
    size_t n_half_ok;       /* lines in @set_half                           */
    size_t box_count[8];    /* how many lines per imc box                   */
    double box_imbalance;   /* max|share - 1/nbox_seen| over the seen boxes */
} hb_pool_audit_t;

void hb_pool_audit(const hb_pool_t *p, const plat_addr_map_t *m,
                   int cha, int set_half, hb_pool_audit_t *out);

/* "0:512;2:512" -- the sorted box:count list of an audit, for the manifest
 * and for the imc_cas_vector column's planned-weight twin. Returns @buf. */
char *hb_pool_box_vector(const hb_pool_audit_t *a, char *buf, size_t n);

/* 1 iff no physical line appears in both pools. O(n log n) via a sort of a
 * scratch copy the caller supplies (@scratch must hold a->n + b->n u64). */
int  hb_pool_disjoint(const hb_pool_t *a, const hb_pool_t *b, uint64_t *scratch);

#endif /* __HB_POOL_H__ */
