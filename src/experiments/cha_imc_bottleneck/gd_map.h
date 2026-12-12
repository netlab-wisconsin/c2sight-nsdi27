/**
 * File: src/experiments/cha_imc_bottleneck/gd_map.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.1.
 *   Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §7.
 *
 *   THE SEED-RELATIVE PA -> imc_box MODEL. Not the same object as
 *   src/experiments/imc_pa_mapping/ipm_model.h: that one is a FITTED per-bit
 *   delta table produced by measuring one flip at a time, this one is the
 *   already-fitted XOR TERM SET plus ONE measured line per physical window.
 *
 *       b1(pa) = b1(seed) XOR (parity of PA[8]^PA[14]^PA[22] vs the seed's)
 *       b2(pa) = b2(seed) XOR (parity of PA[8]^PA[11]^PA[17]^PA[25] vs seed's)
 *       imc_box(pa) = 2*b1(pa) + 4*b2(pa)
 *
 *   WHY A SEED AND NOT A CONSTANT. The mapping run fitted the constant to 0 in
 *   all four of its windows, but four 1 GiB hugepages vary five high PA bits
 *   TOGETHER, so no individual bit above 29 is identifiable from them
 *   (doc/opened_issues/imc_pa_mapping/README.md §4.4). "No high-bit term" is
 *   therefore not established, and ds §3.1 forbids carrying a window's
 *   constant into the next window. One measured line per window absorbs
 *   whatever the high bits do, without claiming to know what that is.
 *
 *   BOX BIT 0 IS ALWAYS 0 HERE. Only four of the eight uncore_imc_N boxes are
 *   populated on this rig (the odd ones are the unpopulated second channel of
 *   each controller), so the low box-index bit never moves. A machine with an
 *   8-channel population needs a term set for bit 0 and a schema bump; this
 *   module refuses rather than guessing, see gd_map_parse_terms().
 *
 *   PURE: no hardware, no I/O, no allocation. tests/unit drives it directly.
 */

#ifndef GD_MAP_H
#define GD_MAP_H

#include <stddef.h>
#include <stdint.h>

/* Box-index bits this module models. Bit 0 is carried so the arithmetic is
 * uniform, but its term set must be empty on this rig (see the header note). */
#define GD_MAP_BOXBITS 3

/* ds §3.1, verbatim. These are the COMPILED-IN defaults; a run that is given
 * --imc-terms must agree with them or G_IMC_MODEL fails and the run stops. */
#define GD_MAP_TERM_B0 0ull
#define GD_MAP_TERM_B1 ((1ull << 8) | (1ull << 14) | (1ull << 22))
#define GD_MAP_TERM_B2 ((1ull << 8) | (1ull << 11) | (1ull << 17) | (1ull << 25))

/* The CLI spelling of the two non-empty term sets, box bit 1 then box bit 2,
 * '|'-separated, each a comma list of PA bit indices. */
#define GD_MAP_TERMS_DS "8,14,22|8,11,17,25"

typedef struct {
    uint64_t term[GD_MAP_BOXBITS]; /* term[k] = PA-bit mask XORed for box bit k */
    uint64_t seed_pa;
    int      seed_box;             /* -1 until gd_map_set_seed()               */
} gd_map_t;

/* The ds term set, seed unset. Never fails. */
void gd_map_init_ds(gd_map_t *m);

/**
 * gd_map_parse_terms - parse "b1|b2" into @out's term set, seed left unset.
 *
 * @spec: e.g. GD_MAP_TERMS_DS. Exactly two '|'-separated fields, each a
 *        non-empty comma list of decimal PA bit indices in [0, 63]. An empty
 *        field is accepted and means "this box bit is constant in a window",
 *        which is legal for bit 1 or 2 but makes that bit unusable.
 *
 * Returns 0, or -1 on a malformed spec (and @out is left untouched). A third
 * field is REFUSED rather than ignored: a machine that needs a term set for
 * box bit 0 is a different interleave and needs a schema bump, not a silently
 * dropped field.
 */
int gd_map_parse_terms(const char *spec, gd_map_t *out);

/* Write @spec-form back out (for the manifest). Returns @buf. */
char *gd_map_terms_str(const gd_map_t *m, char *buf, size_t n);

/* 1 when both term sets are identical, 0 otherwise. Seeds are ignored. */
int gd_map_terms_equal(const gd_map_t *a, const gd_map_t *b);

/* A stable 64-bit id of the term set alone -- the `imc_model_id` the CSV and
 * the manifest carry, so two runs that used different terms can never be
 * pooled by accident. PURE and endian-independent. */
uint64_t gd_map_terms_id(const gd_map_t *m);

/* Anchor the model on a MEASURED (@seed_pa, @seed_box). Returns 0, or -1 when
 * @seed_box is negative or not a box this term set can produce (an odd box
 * index while term[0] is empty). */
int gd_map_set_seed(gd_map_t *m, uint64_t seed_pa, int seed_box);

/* The imc_box of @pa, or -1 when no seed has been set. PURE. */
int gd_map_box_of(const gd_map_t *m, uint64_t pa);

/* Parity of @pa's bits under @mask -- exposed because the shadow-line chooser
 * needs it to pick lines that flip each term (ds §3.1: the shadow set must
 * cover 0/1 of every flippable XOR term inside the window). PURE. */
static inline int gd_map_parity(uint64_t pa, uint64_t mask)
{
    return __builtin_parityll(pa & mask);
}

/**
 * gd_map_shadow_pick - choose shadow PAs inside one window that exercise the
 * model, per ds §3.1.
 *
 * @base:   the window's base PA (page-aligned).
 * @bytes:  the window size.
 * @seed_pa: the measured seed, excluded from the result.
 * @want:   how many shadow lines to produce (>= 16 per the ds).
 * @rseed:  permutation seed, so the choice is reproducible from the manifest.
 * @out:    receives @want PAs.
 *
 * The first 2*GD_MAP_BOXBITS entries are chosen so that every term set that
 * has a flippable bit inside the window is seen at parity 0 AND at parity 1;
 * the rest are drawn pseudo-randomly across the window. Returns the number
 * written (may be < @want when the window is smaller than the term bits need),
 * or -1 on a bad argument. PURE.
 */
long gd_map_shadow_pick(uint64_t base, uint64_t bytes, uint64_t seed_pa,
                        long want, uint64_t rseed, uint64_t *out);

#endif /* GD_MAP_H */
