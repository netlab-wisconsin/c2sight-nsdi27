/**
 * File: src/experiments/hdm_host_bias_breakdown_refresh/hhb_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md
 *   section 3.
 *
 *   ONE POOL = 16 HDM cache lines with a MEASURED CHA index on EACH socket,
 *   distinct SF/LLC set ids, and a verified NUMA placement on the HDM node.
 *
 *   WHY THIS IS NOT ccr_pool_build(). That builder anchors a host-DRAM arena
 *   on the measured PA->CHA slice map and on the iMC box classifier. Neither
 *   applies here: the archived slice map is valid inside ONE 1 GiB host-DRAM
 *   window, and an HDM line has no host iMC box at all -- its media hangs off
 *   the CXL port, so a classifier that asks "which memory controller answered"
 *   is asking a question with no answer. What is left is the part that does
 *   transfer: hammer the line and read the argmax CHA, once per socket.
 *
 *   BOTH SOCKETS ARE MEASURED, NEITHER IS ASSUMED. ds section 3 forbids
 *   carrying host DRAM's C15 over and forbids assuming the two sockets index
 *   the same way. When no (ls_cha, rs_cha) pair has sixteen lines the ds's own
 *   fallback applies: group by the LS index alone, or in the worst case keep
 *   per-PA indices and aggregate over the verified group -- and SAY SO in
 *   `validation_status`, so a later reader cannot mistake a mixed pool's
 *   diluted per-CHA counts for a clean one's.
 *
 *   THE VIRGIN POOL. `probe_rs = 0` builds a pool the RS has never touched,
 *   which is the only honest way to construct ds section 4.2's `never_rs`
 *   rung: the RS-side hammer is itself an RS access, and running it would
 *   destroy the very history the control exists to create. Such a pool
 *   reports rs_cha = -1, not a guess.
 */

#ifndef HHB_POOL_H
#define HHB_POOL_H

#include <stdint.h>
#include <stddef.h>

#include "platform/plat_addr_map.h"
#include "platform/plat_pmon_cha.h"

#define HHB_POOL_LINES 16

typedef struct {
    int                line_id;
    volatile uint64_t *va;
    uint64_t           pa;
    int                ls_cha;      /* MEASURED on socket 1; -1 = unmeasured */
    int                rs_cha;      /* MEASURED on socket 0; -1 = unmeasured */
    uint32_t           set_id;
    int                hdm_ok;      /* get_mempolicy: page is on the HDM node */
} hhb_line_t;

typedef struct {
    char       pool_id[48];
    int        node;                /* the CXL HDM NUMA node                 */
    int        want_ls_cha;         /* -1 when the pool is not LS-grouped    */
    int        want_rs_cha;         /* -1 when the pool is not RS-grouped    */
    int        nline;
    hhb_line_t line[HHB_POOL_LINES];
    void      *arena;
    size_t     arena_bytes;
    int        probe_rs;
    char       validation_status[32]; /* cha_pair | ls_grouped | per_pa      */
    uint8_t    ls_set[64], rs_set[64]; /* the slices the pool occupies        */
    int        ls_nset, rs_nset;
    int        rs_slot_home, rs_slot_ia; /* which event localized the RS side */
    int        ncand, ncand_hdm;      /* candidates seen / on the HDM node   */
    unsigned   gate_flags;            /* CCR_G_* bits that FAILED            */
} hhb_pool_t;

typedef struct {
    int         node;            /* HDM node from hdm_discover()             */
    size_t      arena_bytes;
    int         cpu_ls;          /* a core on socket 1                       */
    int         cpu_rs;          /* a core on socket 0                       */
    plat_cha_t *cha;             /* programmed with a read-lighting event    */
    int         cha_slot;
    int         hammer_k;
    int         ncand;           /* candidate lines to hammer                */
    int         probe_rs;        /* 0 = the never_rs virgin pool             */
    const plat_addr_map_t *map;  /* set-index geometry only, never the slice */
    uint64_t    seed;
    const uint64_t *avoid_pa;    /* PAs another pool already owns            */
    int         navoid;
} hhb_pool_cfg_t;

/* Build one pool. Returns 0 when a pool was produced (check gate_flags and
 * nline), -1 when the arena or the HDM node was unusable. */
int hhb_pool_build(const hhb_pool_cfg_t *cfg, hhb_pool_t *out);

void hhb_pool_free(hhb_pool_t *p);

/* The 16 line pointers as line_state's batch API wants them. Returns the
 * count written, or -1 when @max is too small. */
int hhb_pool_lines(const hhb_pool_t *p, volatile uint64_t **out, int max);

/* 1 when the pool is full, every line verified on the HDM node, every set id
 * distinct, and every line grouped onto the same LS CHA. */
int hhb_pool_verified(const hhb_pool_t *p);

#endif /* HHB_POOL_H */
