/**
 * File: src/experiments/imc_pa_mapping/ipm_topo.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md (§3.1, §4 Phase A).
 *
 *   PHASE A's READ-ONLY HALF: what the machine says about itself before any
 *   candidate is classified -- the uncore PMU census, the EDAC controller and
 *   DIMM population, the NUMA shape, and the identity fields that make up
 *   `mapping_epoch`. Nothing here writes a register; ds §9 forbids touching
 *   IMC/TAD configuration at all.
 *
 *   AND THE ONE DECISION IT GATES. `imc_box` (a Linux PMU label) is not
 *   `imc_id` (a memory controller). ipm_boxmap_decide() is the `box_map_gate`
 *   of ds §5.2: it takes the read-only census PLUS the run's own measured
 *   evidence (which boxes carried classifier traffic, and which M2M box each
 *   one paired with) and only then fills the physical columns. Two independent
 *   evidences must agree or the columns stay EMPTY and the whole downstream
 *   experiment speaks in `imc_box` -- which is fine, and is what ds §10 blind
 *   spot 1 asks for.
 *
 *   THE DECISION FUNCTION IS PURE. It reads the struct, not the machine, so
 *   tests/unit drives it with a synthetic census -- including the cases that
 *   must FAIL the gate.
 */

#ifndef __IPM_TOPO_H__
#define __IPM_TOPO_H__

#include <stdint.h>
#include <stdio.h>

#include "ipm_vector.h"      /* IPM_MAX_BOX */

#define IPM_MAX_SOCK   2
#define IPM_MAX_MC     8
#define IPM_MAX_M2M    8

typedef struct {
    int  present;                 /* sysfs node existed                     */
    int  type;                    /* perf PMU type id                       */
    char cpumask[64];             /* verbatim, for the manifest             */
    int  on_sock[IPM_MAX_SOCK];   /* 1 = cpumask has a CPU of that package  */
} ipm_pmu_box_t;

typedef struct {
    int  present;
    int  sock;                    /* "Socket#N" from mc_name, -1 unknown    */
    int  imc_num;                 /* "IMC#k"    from mc_name, -1 unknown    */
    long size_mb;
    int  nchan_pop;               /* distinct Chan# seen in the DIMM labels */
    int  chan_max;                /* highest populated Chan#, -1 when none  */
} ipm_edac_mc_t;

typedef struct {
    /* uncore PMU census */
    int           n_imc_box;                     /* highest index + 1       */
    ipm_pmu_box_t imc[IPM_MAX_BOX];
    int           n_m2m_box;
    ipm_pmu_box_t m2m[IPM_MAX_M2M];

    /* EDAC */
    int           n_mc;                          /* mc* directories found   */
    ipm_edac_mc_t mc[IPM_MAX_MC * IPM_MAX_SOCK];
    int           mc_per_sock[IPM_MAX_SOCK];     /* controllers per socket  */
    int           chan_max_sock[IPM_MAX_SOCK];   /* highest populated Chan# */

    /* machine identity -- the mapping_epoch fields (ds §2) */
    char boot_id[64];
    char kernel[96];
    char cpu_model[128];
    int  nsock;
    int  nnode;
    int  nodes_per_sock;          /* > 1 would mean SNC/cluster mode is on  */
    int  node_sock[8];            /* NUMA node -> package, -1 = no CPUs     */
    char snc_mode[32];            /* "off" | "on" | "unknown"               */
} ipm_topo_t;

/* Read everything above. Returns 0 on success, -1 only when even
 * /sys/bus/event_source/devices is unreadable. A missing optional field is
 * left at its zero/"unknown" value rather than failing the run. */
int ipm_topo_read(ipm_topo_t *t);

/* Write the whole census as plain text to @f (for raw/topology.txt and
 * report.txt). Never abbreviates: this is the audit record of what the machine
 * looked like when the mapping was frozen. */
void ipm_topo_dump(const ipm_topo_t *t, FILE *f);

/* ---- box_map_gate (ds §5.2) --------------------------------------------- */

typedef struct {
    int  nbox;                       /* imc boxes the handle held on @sock  */
    int  box_id[IPM_MAX_BOX];        /* uncore_imc_N of each slot           */
    int  active[IPM_MAX_BOX];        /* 1 = carried classifier/stream traffic */
    int  m2m_of[IPM_MAX_BOX];        /* measured dominant m2m box, -1 unknown */
    /* filled ONLY when the gate passes; -1 otherwise */
    int  imc_id[IPM_MAX_BOX];
    int  channel_id[IPM_MAX_BOX];
    int  passed;
    char why[192];                   /* one line, pass or fail              */
} ipm_boxmap_t;

/*
 * Decide whether the physical names may be used, and fill them if so.
 *
 * The two independent evidences that must AGREE:
 *   E1  EDAC population -- @t says socket @sock has N controllers and the
 *       highest populated channel index is C. The number of ACTIVE imc boxes
 *       must equal N * (C + 1).
 *   E2  measured M2M pairing -- every active box names an M2M box, distinct
 *       active boxes that name the same M2M box must be the channels of one
 *       controller, and the count of distinct M2M boxes must equal N.
 *
 * On success imc_id = the paired M2M box index and channel_id is the rank of
 * the box within that controller (0 when only one channel is populated, which
 * is the only case E1 can currently confirm on this rig). On failure both
 * stay -1 and @passed is 0, with @why saying which evidence broke.
 *
 * PURE: reads @bm and @t, calls nothing.
 */
int ipm_boxmap_decide(ipm_boxmap_t *bm, const ipm_topo_t *t, int sock);

#endif /* __IPM_TOPO_H__ */
