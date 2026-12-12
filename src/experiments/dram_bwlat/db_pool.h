/**
 * File: src/experiments/dram_bwlat/db_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-dram-bwlat-ds.zh.md §3.3, §3.4.
 *   Execution plan: doc/specs/2026-08-28-dram-bwlat-plan.zh.md Task 2.
 *
 *   THE UNIFORM POOL. One hugepage arena on ONE home socket, cut into three
 *   line lists that are all UNIFORM over the common home-CHA set C:
 *
 *       probe        uniform over (C, M), the timed reads
 *       press_same   uniform over (C, M), disjoint from probe
 *       press_diff   uniform over (C, D), the same CHA template
 *
 *   WHAT MAKES IT DIFFERENT FROM ITS SIBLING. gd_pool (cha_imc_bottleneck)
 *   builds around ONE victim CHA X plus a companion set Y, because that
 *   experiment's question IS single-CHA concentration. This experiment forbids
 *   that construction (ds §0): the only axis that may move between the two arms
 *   is the memory controller, so both pressure lists come out of one common set
 *   with one weight template.
 *
 *   UNIFORM IN EVERY SLICE, NOT ONLY IN EXPECTATION. gd_pool shuffles each
 *   bucket globally, which makes a contiguous slice uniform over its CHAs only
 *   on average. Here every bucket is laid out ROUND-ROBIN over C: entry
 *   j*|C| + i comes from C[i]. Any contiguous run of k*|C| entries therefore
 *   holds EXACTLY k lines from every member of C -- which is what lets the
 *   per-worker shards, the probe chain and the ring wrap all stay uniform
 *   without a second argument. The freshness shuffle permutes GROUPS of |C|
 *   entries and the entries inside a group; neither can change a group's CHA
 *   census, so uniformity survives every wrap.
 *
 *   THE THREE LISTS ARE LINE-DISJOINT BY CONSTRUCTION, and the build proves it
 *   with a bitmap over arena line indices (DB_G_DISJOINT on failure).
 *
 *   WINDOW VERIFICATION IS NOT OPTIONAL. A 1 GiB window is kept only if its
 *   home CHA hammer localized, a sample of its lines agrees with the archived
 *   PA->CHA table, its imc seed classified above the purity bar, and enough
 *   shadow lines covering both parities of every flippable XOR term AGREED
 *   with the model. A window that fails is dropped WHOLE and still gets a row
 *   in raw/pool_windows.csv.
 *
 *   "DISAGREED" AND "EARNED NO LABEL" ARE DIFFERENT FACTS, and conflating them
 *   is what made this build fail four times on 2026-08-28 while the model was
 *   right every time. A shadow that CLASSIFIED and landed on a different box
 *   than the model predicts says the model is wrong here: zero of those are
 *   tolerated. A shadow whose WORK window did not stand clear of its matched
 *   IDLE window (`obs = -1`, the classifier's G_SIGNAL) says the instrument
 *   dropped out under someone else's memory traffic; it is not evidence in
 *   either direction. Measured that day: 15 of 16 shadows labelled, ALL 15
 *   agreeing, one unlabelled at purity 1.0000 -- and the window was dropped.
 *   The predicate is therefore `shadow_bad == 0 && shadow_agree >= the floor`,
 *   and raw/pool_lines.csv carries every line so the distinction is auditable.
 *
 *   SLICE TYPE. A handed-out slice is a `gd_slice_t` -- the sibling's type,
 *   reused verbatim so gd_press and gd_probe can be LINKED rather than forked
 *   (see module.mk). db_slice_t is an alias for it; nothing here uses gd_loc_t.
 */

#ifndef DB_POOL_H
#define DB_POOL_H

#include <stdint.h>
#include <stdio.h>

#include "platform/plat_addr_map.h"
#include "platform/plat_mem.h"
#include "platform/plat_pmon_cha.h"

#include "../cha_imc_bottleneck/gd_map.h"    /* the PA -> imc_box XOR model  */
#include "../cha_imc_bottleneck/gd_pool.h"   /* gd_slice_t                   */

#include "db_plan.h"

/* The line list handed to gd_press / gd_probe. Same object, project-local
 * name; see the header note above. */
typedef gd_slice_t db_slice_t;

/* ---- the three buckets -------------------------------------------------- */

typedef enum {
    DB_BK_PROBE      = 0,   /* (C, M), timed reads                            */
    DB_BK_PRESS_SAME = 1,   /* (C, M), pressure for imc_rel = same            */
    DB_BK_PRESS_DIFF = 2,   /* (C, D), pressure for imc_rel = diff            */
    DB_BK_N          = 3
} db_bucket_t;

const char *db_bucket_name(db_bucket_t b);

/* The bucket a pressure arm draws from. PURE. */
static inline db_bucket_t db_press_bucket(db_imc_rel_t r)
{
    return r == DB_IMC_SAME ? DB_BK_PRESS_SAME : DB_BK_PRESS_DIFF;
}

/* ---- why a window was dropped (raw/pool_windows.csv, manifest) ---------- */

#define DB_W_HAMMER    0x01u   /* no slice dominated at the window base       */
#define DB_W_CHACHECK  0x02u   /* a localized line disagreed with the map     */
#define DB_W_SEED      0x04u   /* the imc seed did not classify above purity  */
#define DB_W_SHADOW    0x08u   /* a shadow line DISAGREED with the XOR model  */
#define DB_W_SIGNAL    0x10u   /* too few shadows earned a label at all       */

/* ---- one window's verification record (raw/pool_windows.csv) ------------ */

typedef struct {
    int         window_id;
    int         attempt;
    plat_page_t page_kind;
    uint64_t    base_pa;
    int         base_cha;         /* -1 = the hammer did not localize        */
    uint64_t    seed_pa;
    int         seed_box;         /* -1 = unlabelled                         */
    double      seed_purity;
    int         shadow_n;         /* ATTEMPTED                               */
    int         shadow_labelled;  /* earned a box label above the purity bar */
    int         shadow_agree;     /* labelled AND equal to the model         */
    int         shadow_bad;       /* labelled AND DIFFERENT from the model   */
    double      shadow_purity_min;/* over the LABELLED ones; -1 = none       */
    int         cha_check_n, cha_check_bad;
    long        lines_kept;
    unsigned    drop_reasons;     /* DB_W_*                                  */
} db_window_t;

/* ---- configuration ------------------------------------------------------ */

typedef struct {
    /* placement */
    int          home_node;      /* NUMA node the arena is bound to           */
    int          home_sock;      /* socket that node belongs to               */
    plat_page_t  page;           /* PLAT_PAGE_1G unless a caller insists      */
    uint64_t     arena_bytes;

    int          box_m;          /* the probe's controller                    */
    int          box_d;          /* the alternate controller                  */
    const db_cha_set_t *c;       /* the common set; BORROWED, copied in       */

    /* verification */
    uint64_t     seed;
    long         shadow_min;     /* shadows ATTEMPTED; floor DB_SHADOW_FLOOR  */
    long         shadow_agree_min; /* shadows that must AGREE; floor 16       */
    int          cha_check;      /* random lines cross-checked per window     */
    int          hammer_k;       /* iterations per plat_addr_cha_probe()      */
    double       purity_min;
    uint32_t     class_ops;      /* classifier ops per WORK window            */
    int          class_cpu;      /* a home-socket cpu; the build pins to it   */

    /* split */
    long         probe_per_cha;  /* probe lines per CHA; 0 -> quota/8         */

    /* models */
    const plat_addr_map_t *map_ref;   /* BORROWED archived PA -> CHA table    */
    gd_map_t     imc;                 /* term set; the seed is set per window */
} db_pool_cfg_t;

typedef struct db_pool db_pool_t;

/* ---- build / free ------------------------------------------------------- */

/**
 * db_pool_build - allocate, verify, enumerate, balance, interleave.
 *
 * REPROGRAMS @cha with TOR_INSERTS.IA for the per-window hammer and returns
 * with that table loaded and the shutter CLOSED: the caller MUST reprogram for
 * its own measurement pass. It also pins the CALLING thread to cfg->class_cpu
 * and disables that core's prefetchers, and does NOT restore the caller's
 * affinity -- re-pin to the probe cpu afterwards.
 *
 * @win_csv (may be NULL) receives one raw/pool_windows.csv row per window
 * ATTEMPT, kept or dropped. @line_csv (may be NULL) receives one
 * raw/pool_lines.csv row per line the imc classifier touched -- every seed and
 * every shadow, of every attempt, with its measured box, its predicted box and
 * its purity. Nothing the classifier measured is discarded: a window that
 * fails is exactly the case where the per-line record is the evidence.
 * Both headers are written when the stream is at offset 0.
 * @why (may be NULL) receives a one-line failure reason.
 *
 * A non-NULL return is NOT a passing pool: check db_pool_gate_flags() for
 * DB_G_DISJOINT and db_pool_list_lines() for every list you mean to use.
 */
db_pool_t *db_pool_build(const db_pool_cfg_t *cfg, plat_cha_t *cha,
                         FILE *win_csv, FILE *line_csv, char *why, size_t nwhy);

void db_pool_free(db_pool_t *p);

/* ---- takes -------------------------------------------------------------- */

/* Lines in one bucket, or -1 on a bad argument. */
long db_pool_list_lines(const db_pool_t *p, db_bucket_t bk);

/* Lines per CHA in one bucket -- the quota the balance step settled on. */
long db_pool_per_cha(const db_pool_t *p, db_bucket_t bk);

/**
 * db_pool_take_probe - @want lines off the probe ring.
 *
 * @want is ROUNDED DOWN to a multiple of |C| so the slice is exactly uniform,
 * and the rounded value is what @out->n reports. Returns 0, or -1 when @want
 * rounds to 0 or exceeds the whole list (a REFUSAL, not a wrap).
 *
 * A take that would straddle the ring end re-permutes the bucket (groups and
 * within-group order, never across groups), resets the cursor, bumps the
 * generation and raises db_pool_recycled().
 */
int db_pool_take_probe(db_pool_t *p, long want, db_slice_t *out);

/**
 * db_pool_take_press - @want lines off a pressure ring, cut into @nworker
 * disjoint contiguous shards.
 *
 * @want is rounded DOWN to a multiple of @nworker * |C|, so every worker's
 * shard holds exactly the same number of lines and exactly the same number
 * from every member of C -- the round-robin CHA sharding plan Task 3 asks for.
 * Returns 0, or -1 when the rounded want is 0 or exceeds the list.
 * @whole (may be NULL) receives the union, for the flush and the CSV id.
 */
int db_pool_take_press(db_pool_t *p, db_bucket_t bk, long want, int nworker,
                       db_slice_t *per_worker, db_slice_t *whole);

/* ---- cell mechanics ----------------------------------------------------- */

/* CLFLUSH(OPT) every line of @s, then one _mm_sfence(). Run with the PMON
 * shutter CLOSED, and AFTER any chain build or prewalk. */
void db_pool_flush_slice(const db_slice_t *s);

/* Touch one word per 4 KiB of the whole arena so the PTE walk is out of the
 * timed window. Leaves one line per 4 KiB in cache -- flush AFTER this. */
void db_pool_prewalk(db_pool_t *p);

/* 1 when @a and @b share no line. A pointer-range test, exact for slices this
 * pool handed out and meaningless for a hand-built one. */
int db_slice_disjoint(const db_slice_t *a, const db_slice_t *b);

/* ---- address accessors (the device probe needs PAs, not VAs) ------------ */

/* The physical address of @va, or 0 when it is outside the arena. Walks the
 * kept windows; never calls plat_virt_to_phys(). */
uint64_t db_pool_pa_of(const db_pool_t *p, const volatile uint64_t *va);

/* The home CHA of @va from that window's rebased map, or -1. */
int db_pool_cha_of(const db_pool_t *p, const volatile uint64_t *va);

/**
 * db_pool_slice_cha_hist - count @s's lines per member of C.
 *
 * @hist must hold @n >= |C| entries and is zeroed first. Returns the number of
 * lines that fell OUTSIDE C (which must be 0 for a pool this module built), or
 * -1 on a bad argument. This is the PLANNED vector; the gates judge the
 * MEASURED one, from the per-CHA directory census.
 */
long db_pool_slice_cha_hist(const db_pool_t *p, const db_slice_t *s,
                            long *hist, int n);

/* ---- books -------------------------------------------------------------- */

int      db_pool_generation(const db_pool_t *p);
int      db_pool_recycled(const db_pool_t *p);
uint64_t db_pool_window_set_id(const db_pool_t *p);
int      db_pool_nwindows(const db_pool_t *p);
int      db_pool_nwindows_seen(const db_pool_t *p);
unsigned db_pool_gate_flags(const db_pool_t *p);      /* DB_G_DISJOINT only  */
unsigned db_pool_window_drop_reasons(const db_pool_t *p);  /* DB_W_* OR      */
long     db_pool_skipped_cha(const db_pool_t *p);
long     db_pool_skipped_imc(const db_pool_t *p);
uint64_t db_pool_arena_bytes(const db_pool_t *p);
const db_window_t *db_pool_window(const db_pool_t *p, int i);
const db_cha_set_t *db_pool_cha_set(const db_pool_t *p);

/* db_round_down_mult() -- both takes round DOWN to a whole number of groups --
 * lives in db_plan.h, so tests/unit can link it without the arena, the
 * classifier and the BAR. */

#endif /* DB_POOL_H */
