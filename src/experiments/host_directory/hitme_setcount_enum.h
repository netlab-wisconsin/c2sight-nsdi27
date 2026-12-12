/**
 * File: src/experiments/host_directory/hitme_setcount_enum.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the HitMe set-count scan
 *   (doc/specs/2026-08-22-hitme-set-count-ds.zh.md section 8): the two
 *   enumerators phases A and B build their candidate lists with, the phase-A
 *   per-bit verdict rule table, the A2 fold rule, the class-count reduction
 *   `2^(nbits + h_A + h_C)`, and the phase-B2 bisection bookkeeping.
 *
 *   WHY THESE LIVE IN THEIR OWN FILE -- the same reason hitme_maskscan_gf2.c
 *   does. Everything here is a pure function of an address map and a set of
 *   measured percentages: no PMON, no core pinning, no hugepage. That makes
 *   it the only part of the experiment `make check` can gate on a laptop, and
 *   it is also the part that carries the CONCLUSION. Two of the failure modes
 *   the design spec names outright are pure-logic failures that no hardware
 *   gate can catch:
 *
 *     - a truncated fill (spec section 9.2). `hsc_enum_all_sets()` reporting
 *       fewer lines than it promised looks exactly like "no aliasing", i.e.
 *       it MANUFACTURES the headline result. The count it returns is what the
 *       probe's fill_count_gate compares against, so the count has to be
 *       right here first.
 *     - a wrong class reduction. The run reports
 *       `apparent_classes_per_cha`; an off-by-one in the exponent produces a
 *       plausible power of two that reads as a measurement.
 *
 *   VOCABULARY. The reported unit is "apparent conflict classes per CHA".
 *   Never "HitMe sets": the eviction oracle sees a conflict relation, and any
 *   structure that merely shares an index with HitMe produces the same one.
 *
 *   "SURVIVE" MEANS THE VICTIM SURVIVED (was not evicted) everywhere in this
 *   file and in the set-count spec. The maskscan spec uses the opposite
 *   convention ("the CONFLICT survives"), so do not carry a sentence across.
 */

#ifndef __HITME_SETCOUNT_ENUM_H__
#define __HITME_SETCOUNT_ENUM_H__

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_addr_map.h"

/* ---- phase A: the per-bit verdict rule table (spec section 4 phase A) ----
 * The cuts are #defines, not literals, because the unit test pins them and
 * because the asymmetry is the argument: `self_b` is the POSITIVE control
 * that makes a flat `flip_b` mean "this bit is in the index" instead of
 * "this bucket's build does not work". Without it a broken half is
 * indistinguishable from a discovery. */
#define HSC_SELF_CUT        80.0   /* self_b must evict at least this       */
#define HSC_NONINDEX_FRAC    0.5   /* flip_b >= this x self_b  => not index  */
#define HSC_INDEX_CUT        5.0   /* flip_b <= this           => in index   */
#define HSC_FOLD_CUT        50.0   /* A2 pair evict% at/above  => folded     */

typedef enum {
    HSC_BIT_NONINDEX = 0,     /* flipping b keeps the conflict: b not in the
                               * index -- the expected, boring answer        */
    HSC_BIT_INDEX,            /* flipping b kills the conflict: b IS in it   */
    HSC_BIT_FOLDED,           /* A2: b is XORed into an existing index bit   */
    HSC_BIT_AMBIGUOUS,        /* between the cuts -- add reps and re-run     */
    HSC_BIT_FLIP_BUILD_BROKEN,/* self_b did not evict: flip_b is unreadable  */
    HSC_BIT_N
} hsc_bit_verdict_t;

/* Decide one hi-bit from its two arms. @self_pct < 0 means the self arm was
 * not run, which is HSC_BIT_FLIP_BUILD_BROKEN by the same rule: a flip arm
 * with no positive control is not a measurement. PURE. */
hsc_bit_verdict_t hsc_bit_verdict(double flip_pct, double self_pct);

/* Stable CSV/JSON token. Never NULL. */
const char *hsc_bit_verdict_name(hsc_bit_verdict_t v);

/* A2 (spec section 4 phase A2, direction corrected 2026-08-22): the pair mask
 * {b, i}. EVICT means the conflict was kept, i.e. flipping both bits left the
 * index unchanged, i.e. b is XORed into index bit i and adds no classes.
 * Returns 1 when @pair_evict_pct says "folded". PURE. */
int hsc_fold_says_folded(double pair_evict_pct);

/* apparent conflict classes per CHA = 2^(nbits + h_a + h_c). @h_a may be
 * negative (A2 folds subtract). Returns 0 when the exponent is out of range
 * (< 0 or > 62), which callers must treat as "do not report a class count".
 * PURE. */
uint64_t hsc_classes(int nbits, int h_a, int h_c);

/* ---- the enumerators ---------------------------------------------------- */

/* Every line id in [0, @nline) of the window based at @pa0 whose slice is
 * @cha and whose set index is @set, optionally filtered to those with
 * PA[@bit] == @val. @bit < 0 disables the filter, which makes this exactly
 * sx_enum(). @skip_id (pass (size_t)-1 for none) is dropped -- the victim
 * must never appear in its own candidate list, and the `self` arm draws from
 * the half the victim lives in. Returns the number written, at most @max.
 * PURE (arithmetic over the map; it never touches the memory). */
size_t hsc_enum_bit(const plat_addr_map_t *M, uint64_t pa0, size_t nline,
                    int cha, uint32_t set, int bit, int val,
                    size_t skip_id, size_t *out, size_t max);

/* What one hsc_enum_all_sets() call produced. n_lines is the number written;
 * the probe's fill_count_gate compares it against n_sets * fill_k and voids
 * the whole phase when they differ (spec section 5.2). */
typedef struct {
    size_t n_lines;
    int    n_sets;         /* sets that matched the group filter            */
    int    n_sets_short;   /* of those, how many held fewer than fill_k     */
    int    truncated;      /* @max ran out -- always a void run             */
} hsc_fill_t;

/* Phase B's fill list: @fill_k lines from EVERY set of @cha except
 * @skip_set, restricted to the sets with (set & @set_mask) == @set_val,
 * emitted SET-MAJOR ROTATED -- slot r of every set before slot r+1 of any.
 *
 * The rotation is not cosmetic. The candidates of one set all share PA[16:6]
 * and land in one private-cache set on the building core, so a chunk that
 * held many lines of one set would lose its M copies before the requester's
 * load arrived and build nothing. Rotated, any window of n_sets consecutive
 * entries holds each set at most once, so a chunk of n_sets is safe.
 *
 * Lines are taken in ascending PA order within each set. Returns 0, or -1 on
 * a bad argument or an allocation failure (@st is still filled in). */
int hsc_enum_all_sets(const plat_addr_map_t *M, uint64_t pa0, size_t nline,
                      int cha, uint32_t skip_set, int fill_k,
                      uint32_t set_mask, uint32_t set_val,
                      size_t *out, size_t max, hsc_fill_t *st);

/* ---- phase B2: the alias bisection (spec section 4 phase B2) ------------
 * Only reached when `fill_other_only` evicts, i.e. when SOME other PA[16:6]
 * class shares the victim's physical set. The search halves the 2047 other
 * sets by one index bit at a time: the half that evicts holds the alias.
 *
 * The state is the pair (mask, val) describing "the sets s' with
 * (s' & mask) == val", plus how many bits are decided. Keeping it as a pair
 * rather than an explicit list is what makes each layer one fill arm instead
 * of an enumeration. */
typedef struct {
    uint32_t mask;      /* bits decided so far                              */
    uint32_t val;       /* their values                                     */
    int      depth;     /* popcount(mask), maintained                       */
} hsc_bisect_t;

void hsc_bisect_init(hsc_bisect_t *B);

/* The next undecided bit and the two halves to fill. Writes the bit index
 * (0-based within the set-index domain) to @bit_out, the new mask to
 * @mask_out, and the two vals: @val_same keeps the victim's value of that
 * bit, @val_diff flips it. Returns 0 when every bit is decided (@nbits bits)
 * or on a bad argument, 1 otherwise. PURE. */
int hsc_bisect_next(const hsc_bisect_t *B, uint32_t victim_set, int nbits,
                    int *bit_out, uint32_t *mask_out,
                    uint32_t *val_same, uint32_t *val_diff);

/* Commit one layer's answer. PURE (mutates only @B). */
void hsc_bisect_take(hsc_bisect_t *B, uint32_t mask, uint32_t val);

/* 1 once every bit is decided, i.e. (mask, val) names ONE set. PURE. */
int hsc_bisect_done(const hsc_bisect_t *B, int nbits);

#endif /* __HITME_SETCOUNT_ENUM_H__ */
