/**
 * File: include/platform/plat_walk.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The host half of the device CHA x set walker
 *   (doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md §6.2): compile a
 *   (CHA, set) bucket into the affine subspace a0 ^ span{K_0..K_{m-1}} that
 *   the traffic generator's walker enumerates, and the golden model of what
 *   the walker emits. PURE: no I/O, no hardware. tests/unit/plat_walk_test.c
 *   pins every function here, because a sign error in the elimination would
 *   produce plausible addresses that hit the WRONG bucket and no hardware
 *   gate can see that (spec §13 item 5).
 *
 *   THE MODEL. plat_addr_map_t gives cha(pa) = base_cha ^ XOR delta[b] over
 *   the bits of (pa ^ base_pa) inside one 1 GiB window, and a verified
 *   set-index bit range. Over the FREE bits (window bits minus the set
 *   range) each delta[b] is a vector in GF(2)^w; the kernel of that linear
 *   map is exactly the set of bit-groups that can be flipped together
 *   without changing the slice. Augmented Gaussian elimination recovers a
 *   basis of that kernel as PA masks, and back-substitution through the same
 *   pivots moves a set-Y address onto slice X. Nothing here is a hash: the
 *   deltas are measured, `linear` is the hypothesis they were tested under,
 *   and plat_walk_solve() refuses a map whose `linear` is 0.
 *
 *   THE ONE INVARIANT, which every hardware gate reduces to
 *   (doc/tgen_walker_host_guide.md §1):
 *
 *       the i-th address consumed by a handshake
 *           == plat_walk_addr(BASE, K, m, i, gray)
 *
 *   so plat_walk_addr() is the reference for four separate consumers: this
 *   directory's unit test, the SHADOW_STEP comparison, the Verilator TB
 *   vectors (`plat_walk_test --emit-vectors`), and the ISSUE-phase ACC check.
 *   One function, four callers -- see the nine-copies-of-the-CHA-block note
 *   in the root CLAUDE.md for why that matters.
 *
 *   LIMIT: the hardware counter is 24 bits (TGEN_WALK_CNT_W), so the golden
 *   model tracks the walker only for i < 2^24. A caller that asks for more
 *   addresses than that is off-model, not merely imprecise.
 */
#ifndef __PLAT_WALK_H__
#define __PLAT_WALK_H__

#include <stdint.h>

#include "platform/plat_addr_map.h"

#define PLAT_WALK_MAX_M    16            /* TGEN_WALK_NBASIS: 16 basis registers  */
/* THE HOST-ONLY CEILING (host self-load ds 2026-09-03 §8).  PLAT_WALK_MAX_M is
 * a HARDWARE number -- the traffic generator has 16 basis registers -- and it
 * must stay 16 (tests/unit/tgen_abi_test.c pins TGEN_WALK_NBASIS == it).  It is
 * NOT a mathematical limit: the kernel of the slice map over one 1 GiB window's
 * 24 free bits has dimension 24 - 5 = 19 on this 32-slice part, and a host
 * probe that walks a whole slice needs all of it.  2^16 lines = 4 MiB is about
 * one LLC slice plus one L2, so a clamped family cannot be DRAM-bound; 2^19 =
 * 32 MiB is eight times that.
 *
 * So the STORAGE is sized for the host and the CLAMP stays a parameter: every
 * entry point that existed before still clamps at PLAT_WALK_MAX_M and every
 * FPGA consumer reads w->basis[0 .. w->m-1] with w->m <= 16, unchanged.  Only
 * plat_walk_solve_*_full() opens the array up. */
#define PLAT_WALK_MAX_M_HOST 24          /* PA[29:6] free bits: the whole window  */
#define PLAT_WALK_SET_FREE 0xFFFFFFFFu   /* "the whole CHA, any set"              */
#define PLAT_WALK_CHA_W    8             /* widest CHA id vector handled (4 used) */

/* EXTRA LINEAR CONSTRAINTS (E5, 2026-09-03).  A caller can pin, on top of the
 * slice and the set, any number of PARITIES over PA bits: parity(pa & mask)
 * == val.  The motivating one is the memory controller -- on this rig
 *
 *     imc_box = 2*(c1 ^ PA[8]^PA[14]^PA[22]) + 4*(c2 ^ PA[8]^PA[11]^PA[17]^PA[25])
 *
 * (doc/opened_issues/imc_pa_mapping/README.md §4.4) -- but nothing here knows
 * that.  L0 takes (mask, val) pairs and no imc vocabulary: this module
 * CONSUMES a measured model, it does not own one, and gd_map.h (which owns
 * the terms and the per-window seed) is L3.
 *
 * WHY NOT PIN THE BITS.  A parity is not a field.  Pinning PA[8], PA[14] and
 * PA[22] individually to fix one box bit kills THREE kernel dimensions where
 * the constraint costs one, and yields a sub-family rather than the box coset.
 * The right mechanism is the CHA one: widen the label each free bit carries,
 * so the kernel becomes "flips that change neither the slice nor the parity".
 *
 * ON THIS RIG ONE OF THE TWO BOX ROWS IS DEPENDENT.  Box bit 2's term set
 * {8,11,17,25} is the same GF(2) function as CHA bit 4 (imc README §4.3:
 * (cha >= 16) <=> (imc_box >= 4) on 1297/1297 lines), so once the slice is
 * pinned that row reduces to zero and m_full drops by ONE, not two.  A caller
 * that sees m_full drop by two on this map has a bug, and
 * tests/unit/plat_walk_test.c asserts exactly that. */
#define PLAT_WALK_MAX_LIN  4
#define PLAT_WALK_LBL_W    (PLAT_WALK_CHA_W + PLAT_WALK_MAX_LIN)

typedef struct {
    uint64_t mask;   /* PA bits, all inside [PLAT_ADDR_BIT_LO, _BIT_HI]        */
    int      val;    /* required parity of (pa & mask), 0 or 1                 */
} plat_walk_lin_t;

typedef struct {
    uint64_t base;                     /* a0: cha(base)==cha, set(base)==set    */
    /* Sized for the HOST ceiling; every entry point but the *_full() pair
     * still clamps m at PLAT_WALK_MAX_M, so basis[16..23] stay 0 for them. */
    uint64_t basis[PLAT_WALK_MAX_M_HOST]; /* K_j, each inside PLAT_ADDR_WIN_MASK */
    int      m;                        /* min(m_full, the caller's clamp)        */
    int      m_full;                   /* kernel dimension before the clamp      */
    int      npivot;                   /* rank of the slice map over free bits   */
    int      cha;
    uint32_t set;                      /* PLAT_WALK_SET_FREE when unconstrained,
                                        * else the exact set -- kept for the
                                        * callers and the dumps that predate the
                                        * band form; a BAND leaves it FREE       */
    /* THE SET CONSTRAINT IN ITS GENERAL FORM (ldir_sf_busy ds §8.5): which
     * bits of the set index are pinned, and to what. Both are expressed in
     * SET-INDEX space (bit k of the mask is PA bit set_lo + k), never in PA
     * space -- the map owns where the set field sits and a second encoding of
     * that is a second thing to get wrong.
     *   mask == 0                 : the whole slice, any set  (SET_FREE)
     *   mask == nsets - 1         : one exact set             (plat_walk_solve)
     *   mask == 1 << (nbits - 1)  : one HALF of the sets      (set_half)
     *   mask == ~(K - 1)          : a band of K adjacent sets (same_set(K))  */
    uint32_t set_mask;
    uint32_t set_val;                  /* already masked: (set_val & set_mask)   */
    /* The extra parity rows this family satisfies, kept so plat_walk_verify()
     * can re-check them address by address -- a constraint the verifier does
     * not know about is a constraint nothing enforces. */
    plat_walk_lin_t lin[PLAT_WALK_MAX_LIN];
    int             nlin;
} plat_walk_t;

/* 0 ok; -1 map unusable (empty, !linear, set range unverified, missing
 * delta, set out of range); -2 @cha unreachable from the pivots. When
 * m_full > PLAT_WALK_MAX_M the first MAX_M masks (ascending private bit) are
 * kept: any subset of the kernel still spans a valid sub-coset. */
int plat_walk_solve(const plat_addr_map_t *map, int cha, uint32_t set,
                    plat_walk_t *w);

/**
 * plat_walk_solve_band - the same solver with a PARTIAL set constraint.
 *
 * @set_mask / @set_val live in set-index space (see plat_walk_t). The bits
 * @set_mask selects are pinned to @set_val and are removed from the free set
 * the kernel is computed over; every other window bit stays free. So:
 *
 *     plat_walk_solve(map, cha, Y)              == solve_band(map, cha, nsets-1, Y)
 *     plat_walk_solve(map, cha, SET_FREE)       == solve_band(map, cha, 0, 0)
 *     set_half h (2048 sets)                    == solve_band(map, cha, 0x400, h << 10)
 *     same_set(K)                               == solve_band(map, cha,
 *                                                     (nsets - K) & (nsets - 1), band)
 *
 * FEWER PINNED BITS MEANS A BIGGER FAMILY, and that is the point: a half-set
 * constraint leaves 23 free bits where an exact set leaves 13, so m_full grows
 * and the clamp to PLAT_WALK_MAX_M bites. A clamped family is still entirely
 * inside the bucket -- it is a sub-coset of it, never a superset -- so the
 * addresses stay correct and only the COUNT is short. w->m_full says by how
 * much, and a caller that needs 2^k addresses must check 2^k <= 2^m itself.
 *
 * Return codes are plat_walk_solve()'s, plus -1 when @set_mask has bits
 * outside the verified set range's width.
 */
int plat_walk_solve_band(const plat_addr_map_t *map, int cha,
                         uint32_t set_mask, uint32_t set_val,
                         plat_walk_t *w);

/**
 * plat_walk_solve_lin - the band solver plus @nlin extra parity constraints.
 *
 * Every member of the family satisfies, on top of the slice and the set
 * predicate, parity(addr & lin[q].mask) == lin[q].val for every q.
 *
 * plat_walk_solve_band(map, cha, mask, val, w)
 *     == plat_walk_solve_lin(map, cha, mask, val, NULL, 0, w)
 * bit for bit, and the test pins that.
 *
 * Return codes are plat_walk_solve_band()'s, plus:
 *   -1  @nlin > PLAT_WALK_MAX_LIN, a row whose mask has bits outside the
 *       window's solvable range, or an unsatisfiable row (mask == 0, val == 1).
 *   -2  the (cha, parities) combination is unreachable -- which on this rig is
 *       the EXPECTED answer for half the (CHA, box) pairs, because a CHA
 *       reaches only two of the four populated boxes.  A -2 here is a fact
 *       about the hardware, not a failure of the caller.
 *
 * THE CALLER OWNS THE SEED.  For an imc_box row the value to pass is the
 * per-window constant folded in, i.e. gd_map_box_of()'s
 *   val_k = ((seed_box >> k) & 1) ^ parity(seed_pa & term[k]) ^ ((box >> k) & 1)
 * Passing a raw box index silently drops c1/c2 and pins the wrong coset.
 */
int plat_walk_solve_lin(const plat_addr_map_t *map, int cha,
                        uint32_t set_mask, uint32_t set_val,
                        const plat_walk_lin_t *lin, int nlin,
                        plat_walk_t *w);

/**
 * plat_walk_solve_max - the one solver, with the basis clamp exposed.
 *
 * Identical to plat_walk_solve_lin() except that @max_m, not PLAT_WALK_MAX_M,
 * is how many kernel masks are kept.  @max_m is clamped into
 * [0, PLAT_WALK_MAX_M_HOST]; every other argument, every return code and every
 * field of @w mean exactly what they mean there.
 *
 *   plat_walk_solve_lin(map, cha, mask, val, lin, nlin, w)
 *       == plat_walk_solve_max(map, cha, mask, val, lin, nlin,
 *                              PLAT_WALK_MAX_M, w)
 *
 * bit for bit, and tests/unit/plat_walk_test.c pins that -- the FPGA walker's
 * 16-register limit is a property of ITS consumer, not of the mathematics, and
 * duplicating the elimination to say so is how the two copies drift.
 *
 * A family solved with @max_m > PLAT_WALK_MAX_M MUST NOT be handed to the
 * traffic generator: it has more basis vectors than the hardware has registers.
 * Host-side walkers (the self-load probe's CHA-X family) are the only callers.
 */
int plat_walk_solve_max(const plat_addr_map_t *map, int cha,
                        uint32_t set_mask, uint32_t set_val,
                        const plat_walk_lin_t *lin, int nlin,
                        int max_m, plat_walk_t *w);

/* The host self-load probe's entry point: a whole slice, no set constraint, no
 * parity rows, the COMPLETE kernel (host self-load ds 2026-09-03 §2 `family`).
 *   == plat_walk_solve_max(map, cha, set_mask, set_val, NULL, 0,
 *                          PLAT_WALK_MAX_M_HOST, w) */
int plat_walk_solve_band_full(const plat_addr_map_t *map, int cha,
                              uint32_t set_mask, uint32_t set_val,
                              plat_walk_t *w);

/* The golden model. addr(i) = base ^ XOR_{code(i)[j]} basis[j],
 * code(i) = gray ? i ^ (i >> 1) : i. Only the low m bits of code matter, so
 * i >= 2^m walks the family again (reflected Gray for gray=1). */
uint64_t plat_walk_addr(const plat_walk_t *w, uint32_t i, int gray);

/* The golden digest of the first @n addresses: acc = rotl(acc,1) ^ addr(i).
 * Matches TGEN_WALK_ACC after a task that consumed n addresses.
 *
 * WEAK ON A COMPLETE FAMILY. The rotation has period 64, so a full-family
 * walk whose length is a multiple of 128 cancels itself: at m == 7 the digest
 * can only be 0 or ~0, and for m >= 8 it is identically 0, in BOTH code
 * orders and for every base and mask set. Pair it with cnt, and when it is
 * meant to discriminate use a length that is not a multiple of 128 (2^m - 1
 * is the natural choice). Guide §6.3. */
uint64_t plat_walk_acc(const plat_walk_t *w, uint32_t n, int gray);

/* Every one of the 2^m addresses: inside the window, cha_of()==cha, and
 * (set_of() & set_mask) == set_val -- which for a mask of 0 is no set test at
 * all and for a full mask is the exact-set test. Returns 1 when all pass,
 * else 0 and @first_bad (may be NULL) receives the failing index.
 *
 * THIS IS THE GATE YOU CANNOT SKIP. The solver is the only part of the
 * walker that can be wrong silently -- a bad elimination yields addresses
 * that are self-consistent, that the hardware reproduces exactly, and that
 * hit the wrong bucket. Follow it with ~8 plat_addr_cha_probe() spot checks
 * on the real machine. */
int plat_walk_verify(const plat_addr_map_t *map, const plat_walk_t *w,
                     uint32_t *first_bad);

/* Histogram of plat_addr_set_of() over the first @n addresses of @w (binary
 * order; the first 2^k members are the same set in either code order):
 * hist[set]++ for each, @hist has plat_addr_nsets(map) entries and is zeroed
 * first. Returns the LARGEST bucket -- the number ds 2026-08-21 §12's per-set
 * budget is judged on -- or -1 when the map has no verified set range or an
 * address leaves the window. PURE.
 *
 * A family is an affine subspace, and its first 2^k members are NOT spread
 * evenly over a band's K sets by construction: which sets they hit depends on
 * which PA[14:6] bits the kept masks carry. So the budget is checked on the
 * measured histogram, never assumed. */
long plat_walk_set_hist(const plat_addr_map_t *map, const plat_walk_t *w,
                        uint32_t n, uint32_t *hist);

/* Split into two disjoint half-families for the two tgen ports: both keep
 * basis[0..m-2]; p0.base = base ^ basis[m-1]. Returns -1 when m == 0. */
int plat_walk_split(const plat_walk_t *w, plat_walk_t *p1, plat_walk_t *p0);

/* Human-readable dump (base, m, m_full, npivot, the masks as bit lists), for
 * raw/basis_*.txt and stderr. @fp is a FILE *, void here so the header does
 * not drag <stdio.h> into every consumer; NULL means stderr. */
void plat_walk_print(const plat_walk_t *w, void *fp);

#endif /* __PLAT_WALK_H__ */
