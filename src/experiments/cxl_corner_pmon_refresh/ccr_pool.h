/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md
 *   sections 3.1, 3.2 and 5.4 (G_TOPOLOGY_MAP).
 *
 *   ONE POOL = 16 cache lines that share a home CHA and a target iMC box and
 *   sit in DIFFERENT verified SF/LLC sets, plus the measured evidence for each
 *   of those claims. Latency, PMON, the state witness and the controls all run
 *   over THIS list, which is what closes the ds's oldest complaint: the old
 *   timed phase and the old `--cha-bucket` PMON phase used different addresses
 *   and different directory histories, so their two halves could never be
 *   stitched into one breakdown.
 *
 *   EVERY LINE IS MEASURED, NOT PREDICTED. The measured PA->CHA slice map
 *   (plat_addr_map) and the seed-relative PA->imc_box model (gd_map) are used
 *   to SHORTLIST candidates cheaply; the 16 that survive are then each hammered
 *   for their CHA on both sockets and classified for their iMC box. A model
 *   agreeing with itself is not evidence, and "same CHA index" from an earlier
 *   run is a candidate, not a verification.
 *
 *   THE iMC SEED. gd_map is seed-relative on purpose: four 1 GiB hugepages
 *   move five high PA bits together, so no high bit is identifiable and a
 *   window's fitted constant may not be carried into the next window. Each
 *   pool therefore measures ONE line's box with the classifier and anchors the
 *   model on it. That measured anchor is also the run's `control_dram_classifier`
 *   positive control -- it is a NON-ALLOCATING forced-DRAM read, and ds
 *   section 3.2 forbids letting it pose as the cold-I corner of the matrix.
 */

#ifndef CCR_POOL_H
#define CCR_POOL_H

#include <stdint.h>

#include "ccr_plan.h"
#include "device/traffic_generator.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_mem.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_walk.h"

#define CCR_POOL_LINES 16

typedef struct {
    int                line_id;
    volatile uint64_t *va;
    uint64_t           pa;
    int                cha_home;   /* measured on the HOME socket           */
    int                cha_req;    /* measured on LS, the requester socket  */
    uint32_t           set_id;     /* plat_addr_set_of                      */
    int                imc_box;    /* MEASURED box slot on the home socket  */
    int                imc_box_id; /* uncore_imc_N of that slot             */
    int                m2m_box;    /* dominant M2M box slot, cross-check    */
    int                cha_verified;
    int                imc_verified;
    double             purity;     /* classifier purity for this line       */
} ccr_line_t;

typedef struct {
    char        pool_id[40];
    ccr_home_t  home;
    int         home_node;
    int         want_cha;          /* the home CHA every line must hash to  */
    int         want_box;          /* the iMC box slot every line must use  */
    int         nline;
    ccr_line_t  line[CCR_POOL_LINES];
    plat_buf_t  buf;
    plat_walk_t walk;             /* m=4 only for a verified walk pool */
    uint64_t    seed_pa;           /* the classifier-anchored line          */
    int         seed_box;
    double      seed_purity;
    int64_t     seed_cas_rd;       /* positive control: CAS reads / op      */
    int64_t     seed_m2m_rd;
    uint64_t    seed_ops;
    unsigned    gate_flags;        /* CCR_G_* bits that FAILED              */
} ccr_pool_t;

/* Everything the build needs that it must not discover for itself. */
typedef struct {
    ccr_home_t          home;
    int                 home_node;      /* NUMA node of the home socket     */
    int                 probe_cpu_home; /* a core ON the home socket        */
    int                 probe_cpu_ls;   /* a core on LS (requester side)    */
    uint64_t            arena_bytes;    /* ds section 3.1: 32 MiB            */
    plat_page_t         page;           /* PLAT_PAGE_2M per ds section 3.1   */
    int                 want_cha;       /* -1 = take the first CHA that fills */
    int                 want_box;       /* -1 = take the box the seed lands on */
    int                 hammer_k;       /* CHA probe iterations              */
    uint32_t            class_ops;      /* classifier ops per window         */
    int                 settle_us;
    const plat_addr_map_t *map;         /* the measured slice table          */
    plat_cha_t         *cha;            /* programmed with a read-lighting event */
    int                 cha_slot;       /* which slot that event is in       */
    plat_imc_t         *imc;            /* per-box iMC on the HOME socket    */
    plat_imc_t         *m2m;            /* per-box M2M on the HOME socket    */
    tgen_handle_t      *tgen;           /* may be NULL: host classifier then */
    uint64_t            seed;           /* candidate permutation seed        */
    int                 walk;           /* require one sixteen-line family */
} ccr_pool_cfg_t;

/*
 * Build one pool. Returns 0 on success. -1 means the arena or the map was
 * unusable; a pool that allocated but could not FILL is returned with
 * nline < CCR_POOL_LINES and CCR_G_TOPOLOGY_MAP set in gate_flags -- the ds
 * forbids continuing with an under-filled bucket, so the caller must fail the
 * pool, not shrink the plan around it.
 */
int ccr_pool_build(const ccr_pool_cfg_t *cfg, ccr_pool_t *out);

/* Free the arena. Safe on a zeroed or already-freed pool. */
void ccr_pool_free(ccr_pool_t *p);

/* The 16 line pointers as the batch API of line_state wants them. Returns the
 * count written, or -1 when @max is too small. */
int ccr_pool_lines(const ccr_pool_t *p, volatile uint64_t **out, int max);

/* Lowest purity over the verified lines; 0.0 for an empty pool. */
double ccr_pool_purity(const ccr_pool_t *p);

/* 1 when every line was CHA- and iMC-verified onto (want_cha, want_box) and
 * every set_id is distinct. This is G_TOPOLOGY_MAP's pool half. */
int ccr_pool_verified(const ccr_pool_t *p);

#endif /* CCR_POOL_H */
