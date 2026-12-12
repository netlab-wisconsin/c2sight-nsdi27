/**
 * File: src/platform/plat_walk.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The (CHA, set) -> affine-subspace solver and the walker's golden model.
 *   Contract and rationale: include/platform/plat_walk.h.
 *   Design spec: doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md §6.2.
 *   Host operating manual: doc/tgen_walker_host_guide.md §3.
 *
 *   PURE. No MMIO, no syscalls, no allocation. That is what lets the same
 *   code be the reference for the unit test, the Verilator TB vectors, the
 *   SHADOW_STEP comparison and the ISSUE-phase ACC check.
 */
#include <stdio.h>
#include <string.h>

#include "platform/plat_walk.h"

/* Pivot-indexed basis WITH tags (which PA bits were XORed to reach this
 * vector). msgf_basis_add() in src/experiments/host_directory/
 * hitme_maskscan_gf2.c keeps the reduced vector only; the walker needs the
 * tag -- the tag IS the answer -- so this is a new primitive, deliberately
 * not a second copy of that one. */
typedef struct {
    /* The label is the CHA vector in the low PLAT_WALK_CHA_W bits, plus one
     * bit per extra parity constraint above it (plat_walk.h).  Widening the
     * label rather than adding a second elimination is what keeps "flips that
     * change neither the slice nor the parity" a single kernel. */
    int      vec[PLAT_WALK_LBL_W];   /* vec[k] has highest set bit k, or 0  */
    uint64_t tag[PLAT_WALK_LBL_W];   /* the PA mask whose delta XOR is vec[k] */
} pw_piv_t;

/* One descending pass fully reduces: pivot k's vector has its MSB at k, so
 * XORing it can only touch bits below k, which the pass has not visited yet.
 * The tag rides along, which is the whole point -- it accumulates the PA
 * mask that produced the reduction. */
static void pw_reduce(const pw_piv_t *P, int *v, uint64_t *t)
{
    for (int k = PLAT_WALK_LBL_W - 1; k >= 0; k--)
        if (((*v >> k) & 1) && P->vec[k]) { *v ^= P->vec[k]; *t ^= P->tag[k]; }
}

static int pw_msb(int v) { int k = -1; while (v) { v >>= 1; k++; } return k; }

int plat_walk_solve(const plat_addr_map_t *map, int cha, uint32_t set,
                    plat_walk_t *w)
{
    /* The exact-set and whole-slice cases are the two ends of the band form.
     * ONE solver, two entry points: the alternative -- a second elimination
     * that "just handles the simple case" -- is how a sign error ends up in
     * one of them and not the other, and neither hardware gate can see it
     * (plat_walk.h, THE GATE YOU CANNOT SKIP). */
    if (!w) return -1;
    if (set == PLAT_WALK_SET_FREE) return plat_walk_solve_band(map, cha, 0, 0, w);
    uint32_t nsets = map ? plat_addr_nsets(map) : 0;
    if (nsets == 0 || set >= nsets) {                /* range never verified */
        memset(w, 0, sizeof *w);
        return -1;
    }
    int rc = plat_walk_solve_band(map, cha, nsets - 1, set, w);
    if (rc == 0) w->set = set;
    return rc;
}

int plat_walk_solve_band(const plat_addr_map_t *map, int cha,
                         uint32_t set_mask, uint32_t set_val,
                         plat_walk_t *w)
{
    /* One elimination, three entry points -- same argument as solve() ->
     * solve_band() above. */
    return plat_walk_solve_lin(map, cha, set_mask, set_val, NULL, 0, w);
}

int plat_walk_solve_lin(const plat_addr_map_t *map, int cha,
                        uint32_t set_mask, uint32_t set_val,
                        const plat_walk_lin_t *lin, int nlin,
                        plat_walk_t *w)
{
    /* The FPGA clamp, which is what every caller that predates the host
     * walker asks for. ONE elimination, four entry points. */
    return plat_walk_solve_max(map, cha, set_mask, set_val, lin, nlin,
                               PLAT_WALK_MAX_M, w);
}

int plat_walk_solve_band_full(const plat_addr_map_t *map, int cha,
                              uint32_t set_mask, uint32_t set_val,
                              plat_walk_t *w)
{
    return plat_walk_solve_max(map, cha, set_mask, set_val, NULL, 0,
                               PLAT_WALK_MAX_M_HOST, w);
}

int plat_walk_solve_max(const plat_addr_map_t *map, int cha,
                        uint32_t set_mask, uint32_t set_val,
                        const plat_walk_lin_t *lin, int nlin,
                        int max_m, plat_walk_t *w)
{
    if (!w) return -1;
    if (max_m < 0) max_m = 0;
    if (max_m > PLAT_WALK_MAX_M_HOST) max_m = PLAT_WALK_MAX_M_HOST;
    memset(w, 0, sizeof *w);
    if (!map || map->base_cha < 0 || !map->linear || cha < 0 ||
        cha >= (1 << PLAT_WALK_CHA_W))
        return -1;
    if (nlin < 0 || nlin > PLAT_WALK_MAX_LIN) return -1;
    if (nlin > 0 && !lin) return -1;
    /* A row is only meaningful if every bit it names is one this solver can
     * actually move.  A bit outside [BIT_LO, BIT_HI] belongs to another 1 GiB
     * window and can never be flipped inside this family, so a row that names
     * one is either unsatisfiable or a no-op depending on the base -- both are
     * caller bugs and neither should be guessed at. */
    const uint64_t solvable = (PLAT_ADDR_BIT_HI >= 63)
        ? ~0ULL << PLAT_ADDR_BIT_LO
        : ((1ULL << (PLAT_ADDR_BIT_HI + 1)) - 1) & (~0ULL << PLAT_ADDR_BIT_LO);
    for (int q = 0; q < nlin; q++) {
        if (lin[q].val != 0 && lin[q].val != 1) return -1;
        if (lin[q].mask & ~solvable)            return -1;
        if (lin[q].mask == 0 && lin[q].val)     return -1;   /* unsatisfiable */
    }
    w->cha = cha;
    for (int q = 0; q < nlin; q++) w->lin[q] = lin[q];
    w->nlin = nlin;
    w->set = PLAT_WALK_SET_FREE;   /* a band is not one set; solve() re-stamps
                                    * the exact case on its way out           */

    /* Start from the window base, line-aligned, and force the PINNED set bits
     * to @set_val. set_hi = -1 (below) leaves the "b is a pinned set bit"
     * test false for every b, i.e. all 24 window bits free. */
    uint64_t a = map->base_pa & ~((1ULL << PLAT_ADDR_BIT_LO) - 1);
    int set_lo = 0, set_hi = -1;
    if (set_mask) {
        uint32_t nsets = plat_addr_nsets(map);
        if (nsets == 0) return -1;                   /* range never verified */
        if (set_mask & ~(nsets - 1)) return -1;      /* mask wider than the field */
        set_val &= set_mask;
        set_lo = map->set_lo; set_hi = map->set_hi;
        uint64_t pin = (uint64_t)set_mask << set_lo;
        a = (a & ~pin) | ((uint64_t)set_val << set_lo);
    }
    w->set_mask = set_mask;
    w->set_val  = set_val;

    /* Augmented Gaussian elimination over GF(2), free bits ascending. Every
     * kernel mask contains a PRIVATE bit -- the b that produced it, which no
     * earlier pivot tag can carry because pivots only ever hold bits already
     * visited. That is what makes the masks automatically independent and the
     * 2^m addresses automatically distinct: no extra check is needed. */
    pw_piv_t P; memset(&P, 0, sizeof P);
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++) {
        /* PINNED set bits only. An UNPINNED set bit is an ordinary free bit
         * and must stay in the elimination -- dropping the whole set range
         * here (which is what the exact-set solver did, correctly, because
         * there every set bit was pinned) would silently shrink a band's
         * family by a factor of K. */
        if (b >= set_lo && b <= set_hi
            && ((set_mask >> (b - set_lo)) & 1u)) continue;
        int v = map->delta[b];
        /* The range guard applies to the MEASURED slice vector, before the
         * parity bits are OR'd in above it. */
        if (v < 0 || v >= (1 << PLAT_WALK_CHA_W)) return -1;  /* never measured */
        for (int q = 0; q < nlin; q++)
            v |= (int)__builtin_parityll((1ULL << b) & lin[q].mask)
                 << (PLAT_WALK_CHA_W + q);
        uint64_t t = 1ULL << b;
        pw_reduce(&P, &v, &t);
        if (v == 0) {                                    /* in the kernel */
            if (w->m_full < max_m) w->basis[w->m_full] = t;
            w->m_full++;
        } else {                                         /* new direction */
            int k = pw_msb(v);
            P.vec[k] = v; P.tag[k] = t; w->npivot++;
        }
    }
    w->m = w->m_full < max_m ? w->m_full : max_m;

    /* a0. The set bits feed the slice hash too, so cha(a) must be EVALUATED,
     * never assumed to be base_cha. Back-substitution only touches pivot
     * bits, and no pivot bit is a pinned bit, so the pinned set field
     * survives -- which is what plat_walk_verify() re-checks address by
     * address rather than trusting this paragraph. */
    int c1 = plat_addr_cha_of(map, a);
    if (c1 < 0) return -1;
    int need = c1 ^ cha;
    for (int q = 0; q < nlin; q++)
        need |= ((int)__builtin_parityll(a & lin[q].mask) ^ lin[q].val)
                << (PLAT_WALK_CHA_W + q);
    uint64_t t = 0;
    for (int k = PLAT_WALK_LBL_W - 1; k >= 0; k--)
        if ((need >> k) & 1) {
            /* Unreachable, and on this rig that is often the RIGHT answer: a
             * CHA reaches only two of the four populated boxes, so half the
             * (cha, box) pairs have no solution at all. */
            if (!P.vec[k]) return -2;
            need ^= P.vec[k]; t ^= P.tag[k];
        }
    w->base = a ^ t;
    if (plat_addr_cha_of(map, w->base) != cha) return -2;
    for (int q = 0; q < nlin; q++)
        if ((int)__builtin_parityll(w->base & lin[q].mask) != lin[q].val)
            return -2;
    return 0;
}

uint64_t plat_walk_addr(const plat_walk_t *w, uint32_t i, int gray)
{
    uint32_t code = gray ? (i ^ (i >> 1)) : i;
    uint64_t a = w->base;
    for (int j = 0; j < w->m; j++)
        if ((code >> j) & 1) a ^= w->basis[j];
    return a;
}

uint64_t plat_walk_acc(const plat_walk_t *w, uint32_t n, int gray)
{
    uint64_t acc = 0;
    for (uint32_t i = 0; i < n; i++)
        acc = ((acc << 1) | (acc >> 63)) ^ plat_walk_addr(w, i, gray);
    return acc;
}

int plat_walk_verify(const plat_addr_map_t *map, const plat_walk_t *w,
                     uint32_t *first_bad)
{
    uint64_t hi = w->base & ~PLAT_ADDR_WIN_MASK;
    for (uint32_t i = 0; i < (1u << w->m); i++) {
        uint64_t a = plat_walk_addr(w, i, 1);
        int bad = ((a & ~PLAT_ADDR_WIN_MASK) != hi) ||
                  (plat_addr_cha_of(map, a) != w->cha) ||
                  (w->set_mask != 0 &&
                   (plat_addr_set_of(map, a) & w->set_mask) != w->set_val);
        for (int q = 0; !bad && q < w->nlin; q++)
            bad = ((int)__builtin_parityll(a & w->lin[q].mask) != w->lin[q].val);
        if (bad) { if (first_bad) *first_bad = i; return 0; }
    }
    return 1;
}

long plat_walk_set_hist(const plat_addr_map_t *map, const plat_walk_t *w,
                        uint32_t n, uint32_t *hist)
{
    if (!map || !w || !hist) return -1;
    uint32_t nsets = plat_addr_nsets(map);
    if (nsets == 0) return -1;
    memset(hist, 0, (size_t)nsets * sizeof *hist);
    long mx = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t a = plat_walk_addr(w, i, 0);
        if ((a & ~PLAT_ADDR_WIN_MASK & ~((1ULL << PLAT_ADDR_BIT_LO) - 1))
            != (map->base_pa & ~PLAT_ADDR_WIN_MASK
                & ~((1ULL << PLAT_ADDR_BIT_LO) - 1)))
            return -1;
        uint32_t s = plat_addr_set_of(map, a);
        if (s >= nsets) return -1;
        if ((long)++hist[s] > mx) mx = hist[s];
    }
    return mx;
}

int plat_walk_split(const plat_walk_t *w, plat_walk_t *p1, plat_walk_t *p0)
{
    if (!w || !p1 || !p0 || w->m == 0) return -1;
    *p1 = *w; *p0 = *w;
    p1->m = p0->m = w->m - 1;
    p1->basis[w->m - 1] = p0->basis[w->m - 1] = 0;
    p0->base = w->base ^ w->basis[w->m - 1];
    return 0;
}

void plat_walk_print(const plat_walk_t *w, void *fp)
{
    FILE *f = fp ? (FILE *)fp : stderr;
    if (!w) return;
    fprintf(f, "base 0x%llx cha %d set %d set_mask 0x%x set_val 0x%x "
            "m %d m_full %d npivot %d\n",
            (unsigned long long)w->base, w->cha,
            w->set == PLAT_WALK_SET_FREE ? -1 : (int)w->set,
            w->set_mask, w->set_val,
            w->m, w->m_full, w->npivot);
    for (int j = 0; j < w->m; j++) {
        fprintf(f, "K%-2d 0x%016llx {", j, (unsigned long long)w->basis[j]);
        for (int b = 0; b < 64; b++)
            if ((w->basis[j] >> b) & 1) fprintf(f, " %d", b);
        fprintf(f, " }\n");
    }
}
