/**
 * File: src/experiments/cha_imc_bottleneck/gd_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md §3.1.
 *   Execution plan: doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md §2, §7.
 *
 *   THE ADDRESS POOL: turn hugepages into five disjoint line lists chosen by
 *   (home CHA, imc_box), each one VERIFIED on the machine before it is used.
 *
 *   THE FIVE LISTS (ds §3.1):
 *       probe    (CHA X, IMC M)
 *       SS       (CHA X, IMC M), disjoint from probe
 *       SD       (CHA X, IMC D)
 *       DS       (CHA in Y, IMC M)
 *       DD       (CHA in Y, IMC D)
 *   DS and DD are built from the SAME companion set Y, with the same per-CHA
 *   quota and the same permutation seed, so the two `diff CHA` arms differ
 *   only in the controller they aim at.
 *
 *   ENUMERATION IS NOT EVIDENCE, TWICE OVER. Every window gets BOTH predicates
 *   re-established on the machine before any of its lines enter a list:
 *     - the slice map's base_cha is HAMMERED (plat_addr_cha_probe), because
 *       the archived map has no high table and cannot answer for a window it
 *       was not measured in; the low delta table is reused, which is what
 *       cha_hash_verify 2026-08-22 licenses;
 *     - the imc model's seed is CLASSIFIED (ipm_class, IPM_ACT_HOST), and at
 *       least @shadow_min further lines are classified and must agree with the
 *       prediction, covering every flippable XOR term at both parities.
 *   A window that fails either is DROPPED WHOLE and counted; it never
 *   contributes a single line.
 *
 *   GENERATIONS, NOT FRESH PHYSICAL PAGES. hugetlb hands the same PFNs back
 *   after a free, so "a fresh pool per cell" is not constructible on this rig
 *   (plan §2). Instead each bucket is a shuffled ring with a cursor: slices
 *   handed out inside one generation are disjoint, and a wrap re-shuffles and
 *   bumps gd_pool_generation(). COLDNESS COMES FROM THE PRE-WINDOW FLUSH
 *   (gd_pool_flush_slice), not from PA freshness -- which is what ds §3.2 asks
 *   for anyway. gd_pool_recycled() is how the manifest says it happened.
 */

#ifndef GD_POOL_H
#define GD_POOL_H

#include <stdint.h>
#include <stdio.h>

#include "platform/plat_addr_map.h"
#include "platform/plat_mem.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"

#include "gd_map.h"
#include "gd_plan.h"

/* One physical window's verification record -- one row of
 * raw/pool_windows.csv (ds §7.1). */
typedef struct {
    int         window_id;
    plat_page_t page_kind;
    uint64_t    base_pa;
    int         base_cha;         /* hammered; -1 = the hammer did not localize */
    uint64_t    seed_pa;
    int         seed_box;         /* classified; -1 = unlabelled                */
    double      seed_purity;
    int         shadow_n;         /* shadow lines classified                    */
    int         shadow_bad;       /* predicted != observed                      */
    double      shadow_purity_min;
    int         cha_check_n;      /* map cross-checks hammered in this window   */
    int         cha_check_bad;
    long        lines_kept;       /* lines this window put into the five lists  */
    unsigned    gate_flags;       /* GD_G_IMC_MODEL (seed/shadow) or
                                  * GD_G_MAP_EPOCH (the base_cha hammer or the
                                  * per-window map cross-check) when the window
                                  * was dropped                              */
} gd_window_t;

/* One handed-out sub-pool. @lines points INTO the pool and stays valid until
 * the next take on the same bucket bumps the generation -- copy nothing, hold
 * nothing across a cell. */
typedef struct {
    volatile uint64_t **lines;
    long                n;
    int                 generation;
    uint64_t            id;      /* stable hash of (bucket, offset, n, gen)  */
} gd_slice_t;

typedef struct gd_pool gd_pool_t;

typedef struct {
    int          home_node;      /* NUMA node the arena is bound to           */
    int          home_sock;      /* package that node belongs to              */
    plat_page_t  page;           /* PLAT_PAGE_1G or PLAT_PAGE_2M              */
    uint64_t     arena_bytes;    /* rounded up to @page                       */
    int          cha_x;
    int          box_m;
    int          box_d;
    const gd_cha_set_t *y;       /* companion CHAs; borrowed                  */
    uint64_t     seed;           /* permutation seed                          */
    long         shadow_min;     /* ds §3.1: at least 16. A SMALLER value is
                                  * RAISED to 16 by the build, not honoured --
                                  * the ds has no weaker form of this check.  */
    int          cha_check;      /* map cross-checks per window. 0 disables the
                                  * per-window G_MAP_EPOCH cross-check entirely
                                  * (auditable as cha_check_n = 0, but a run
                                  * that wants the gate must pass >= 8).      */
    int          hammer_k;       /* plat_addr_cha_probe iterations            */
    double       purity_min;     /* ds §3.1: 0.95                             */
    uint32_t     class_ops;      /* host classifier ops per WORK window. The
                                  * WORK/IDLE drain is compiled in at 200 us
                                  * (the mapping probe's --settle-us default);
                                  * a campaign that needs to move it needs a
                                  * field here first.                         */
    int          class_cpu;      /* a HOME-socket cpu; caller must be able to
                                  * pin to it (the classifier and the hammer
                                  * both run there)                           */
    long         probe_reserve;  /* lines of the (X,M) bucket kept for the
                                  * probe; 0 = one eighth of the bucket       */
    const plat_addr_map_t *map_ref;  /* the archived low table; borrowed      */
    gd_map_t     imc;            /* term set; the seed is set per window      */
} gd_pool_cfg_t;

/**
 * gd_pool_build - allocate, verify, enumerate, shuffle.
 *
 * @cha:  an OPEN plat_cha_t. This function REPROGRAMS it (it needs
 *        TOR_INSERTS.IA for the hammer) and leaves it programmed with that
 *        table and the shutter closed -- the caller must reprogram for its own
 *        measurement pass afterwards.
 * @win_csv: (may be NULL) receives raw/pool_windows.csv rows, header included
 *        when the file is empty.
 * @why:  (may be NULL) a one-line reason on failure.
 *
 * Returns the pool, or NULL when no window survived verification or the arena
 * could not be allocated. A pool that came back non-NULL may still be short:
 * check gd_pool_list_lines() for every list you intend to use, and
 * gd_pool_gate_flags() for GD_G_DISJOINT / GD_G_IMC_MODEL.
 *
 * The caller must already be pinned to @cfg->class_cpu-compatible state: this
 * function pins itself to cfg->class_cpu for the verification pass and does
 * NOT restore the caller's affinity.
 */
gd_pool_t *gd_pool_build(const gd_pool_cfg_t *cfg, plat_cha_t *cha,
                         FILE *win_csv, char *why, size_t nwhy);

void gd_pool_free(gd_pool_t *p);

/* Total lines in one list. GD_LOC_N means "the probe list". -1 on a bad
 * argument. */
long gd_pool_list_lines(const gd_pool_t *p, gd_loc_t which);

/* Take @want lines from the probe list. Returns 0, or -1 when @want exceeds
 * the whole list (which is a REFUSAL, not a wrap). */
int gd_pool_take_probe(gd_pool_t *p, long want, gd_slice_t *out);

/**
 * gd_pool_take_press - take @want lines of @loc and cut them into @nworker
 * DISJOINT per-worker slices.
 *
 * @per_worker: receives @nworker slices; slice i gets ceil/floor of
 *              @want/@nworker lines and they never overlap.
 * @whole:      (may be NULL) the union, for the disjointness check and the CSV
 *              pool id.
 *
 * Returns 0, or -1 when @want exceeds the list (a REFUSAL: a run that would
 * have to wrap inside one window is not a measurement of a sustained rate,
 * ds §10 item 5).
 */
int gd_pool_take_press(gd_pool_t *p, gd_loc_t loc, long want, int nworker,
                       gd_slice_t *per_worker, gd_slice_t *whole);

/* CLFLUSH every line of @s and fence. This is what makes the window cold
 * (ds §3.2); it must run with the PMON shutter CLOSED. */
void gd_pool_flush_slice(const gd_slice_t *s);

/* Touch one byte per 4 KiB of the slice's pages so the PTE walk is not inside
 * the timed window (ds §3.2 "prewalk PTE"), then flush every line again.
 * Safe to call once per cell; it is the flush that must be last. */
void gd_pool_prewalk(gd_pool_t *p);

/* 1 when @a and @b share no line. PURE-ish (reads the slices only). */
int gd_slice_disjoint(const gd_slice_t *a, const gd_slice_t *b);

int      gd_pool_generation(const gd_pool_t *p);
int      gd_pool_recycled(const gd_pool_t *p);      /* any bucket ever wrapped */
uint64_t gd_pool_window_set_id(const gd_pool_t *p);
int      gd_pool_nwindows(const gd_pool_t *p);      /* windows KEPT            */
int      gd_pool_nwindows_seen(const gd_pool_t *p); /* windows attempted       */
const gd_window_t *gd_pool_window(const gd_pool_t *p, int i);
unsigned gd_pool_gate_flags(const gd_pool_t *p);
/* Lines the map refused to answer for, and lines whose imc_box was unknown --
 * both are SKIPS, never guesses, and a large count is a real finding. */
long gd_pool_skipped_cha(const gd_pool_t *p);
long gd_pool_skipped_imc(const gd_pool_t *p);
/* The arena, for the manifest. */
uint64_t gd_pool_arena_bytes(const gd_pool_t *p);

#endif /* GD_POOL_H */
