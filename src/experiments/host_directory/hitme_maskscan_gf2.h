/**
 * File: src/experiments/host_directory/hitme_maskscan_gf2.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the HitMe flip-mask scan
 *   (doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md): mask-list parsing,
 *   the GF(2) span/rank arithmetic that turns a set of kernel masks into an
 *   apparent-class count, the XOR-closure check, and the per-mask verdict
 *   rule table.
 *
 *   WHY THESE LIVE IN THEIR OWN FILE. Everything here is a pure function of
 *   numbers the probe measured -- no PMON, no core pinning, no hugepage. That
 *   makes them the only part of the experiment that can be tested on a laptop,
 *   and they are also the part that carries the CONCLUSION: `rank` and
 *   `2^rank` are what the run reports, and a sign error in the Gaussian
 *   elimination would produce a wrong, plausible class count that no hardware
 *   gate can catch. tests/unit/maskscan_rank_test.c pins them.
 *
 *   THE MODEL, AND WHAT IS ASSUMED. The oracle defines a conflict relation on
 *   set-index values. Model it as `f: set index -> class id` and probe, for a
 *   mask m, whether moving the candidates from `tset` to `tset ^ m` keeps the
 *   conflict:
 *
 *       conflict kept  => f(m ^ x) == f(x) for the probed x  => m in kernel(f)
 *       conflict gone  => f separates the two, m is NOT in the kernel
 *
 *   If f is XOR-LINEAR the kernel is a linear subspace, so
 *   `rank = nbits - dim(kernel)` and the number of apparent conflict classes
 *   is `2^rank`. Linearity is a HYPOTHESIS: msgf_closure_ok() and the probe's
 *   second-basepoint sweep are what test it, and the spec forbids reporting
 *   rank at all when either fails. The mask table is the measurement; rank is
 *   a compression of it.
 *
 *   VOCABULARY. The reported unit is "apparent conflict classes". Never
 *   "HitMe sets" -- the oracle sees a conflict relation, not an array.
 */

#ifndef __HITME_MASKSCAN_GF2_H__
#define __HITME_MASKSCAN_GF2_H__

#include <stdint.h>

/* the widest set-index domain this scan can address (PA[16:6] uses 11) */
#define MSGF_MAX_BITS 24

/* ---- the verdict rule table (spec section 4) ---------------------------
 * The cuts are #defines, not literals, because the unit test pins them and
 * because the asymmetry between them IS the argument: a kernel verdict needs
 * only the eviction itself (an eviction proves the group both allocated and
 * conflicted), while a nonkernel verdict needs a self arm to prove the flat
 * result was not simply a bucket whose build does not work. */
#define MSGF_KERNEL_CUT     50.0   /* flip evict% at/above this = kernel     */
#define MSGF_NONKERNEL_CUT  10.0   /* flip evict% at/below this = flat       */
#define MSGF_SELF_CUT       80.0   /* self arm must evict this much to back  */
#define MSGF_PROMOTE_CUT    20.0   /* screen -> full reps (spec Phase 2)     */

typedef enum {
    MSGF_V_KERNEL = 0,   /* f(m ^ x) == f(x): the mask is ignored by f       */
    MSGF_V_NONKERNEL,    /* f separates m from 0, backed by the self arm     */
    MSGF_V_AMBIGUOUS,    /* between the cuts: re-run, then invalid           */
    MSGF_V_BUILD_BROKEN, /* flat, but the self arm did not evict either      */
    MSGF_V_INVALID,      /* still ambiguous after the re-run                 */
    MSGF_V_THIN_BUCKET,  /* fewer than K + 8 congruent lines: never measured */
    MSGF_V_N
} msgf_verdict_t;

/* Decide one mask. @have_self = 0 means no self arm was run yet, which turns
 * a flat flip arm into MSGF_V_BUILD_BROKEN rather than a nonkernel verdict --
 * the caller is expected to run the self arm and ask again. */
msgf_verdict_t msgf_mask_verdict(double flip_evict_pct, int have_self,
                                 double self_evict_pct);

/* Stable CSV/JSON token for a verdict. Never NULL. */
const char *msgf_verdict_name(msgf_verdict_t v);

/* ---- mask list parsing -------------------------------------------------- */

/* Parse a comma-separated list of masks, each `0x..` hex or decimal, into
 * @out (at most @max). Every mask must be nonzero (zero is the anchor arm,
 * which is not a flip) and must fit in @nbits. Returns the count, or -1 after
 * printing why to stderr with @what as the option name. */
int msgf_parse_masks(const char *s, uint32_t *out, int max, int nbits,
                     const char *what);

/* ---- GF(2) span over the set-index domain ------------------------------- */

typedef struct {
    /* piv[k] is the basis vector whose HIGHEST set bit is k, or 0 when that
     * pivot is free. Keeping the basis in pivot-indexed form (rather than a
     * plain list) is what makes reduction a single descending pass with no
     * re-scan: after XORing piv[k] the vector's bits above k are untouched,
     * so a later, lower pivot can never resurrect an earlier one. */
    uint32_t piv[MSGF_MAX_BITS];
    int      n;                 /* dim(span) = number of occupied pivots    */
} msgf_basis_t;

void msgf_basis_init(msgf_basis_t *B);

/* Add @v to the span. Returns 1 when it raised the dimension, 0 when @v was
 * already in the span (or is 0). */
int msgf_basis_add(msgf_basis_t *B, uint32_t v);

/* Is @v in the span? 0 is always in the span. PURE. */
int msgf_in_span(const msgf_basis_t *B, uint32_t v);

static inline int msgf_dim(const msgf_basis_t *B) { return B->n; }

/* rank(f) = nbits - dim(kernel), clamped at 0. */
int msgf_rank(const msgf_basis_t *B, int nbits);

/* apparent conflict classes = 2^rank. */
uint64_t msgf_classes(int rank);

/* ---- closure ------------------------------------------------------------ */

/* Every unordered pair (i<j) of @v, XORed, into @out. Returns the count, or
 * -1 if it would exceed @max. Used to generate the Phase 2 pair arms. */
int msgf_pairs(const uint32_t *v, int n, uint32_t *out, int max);

/* The closure test the spec's closure_gate runs: for every measured mask with
 * a definite verdict, `mask in span(kernel)` must agree with
 * `verdict == kernel`. A kernel pair whose XOR measured nonkernel, and a
 * random mask that disagrees with the span prediction, both fail here.
 * @first_bad (may be NULL) receives the index of the first disagreement.
 * Returns 1 when everything agrees. PURE. */
int msgf_closure_ok(const msgf_basis_t *kernel, const uint32_t *mask,
                    const msgf_verdict_t *verdict, int n, int *first_bad);

#endif /* __HITME_MASKSCAN_GF2_H__ */
