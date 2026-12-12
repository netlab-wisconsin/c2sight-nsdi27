/**
 * File: src/experiments/imc_pa_mapping/ipm_class.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md (§3.3, §3.4, §5.1).
 *
 *   THE CLASSIFIER: one candidate cache line in, one per-box CAS vector out.
 *
 *   Two actors, and they are NOT interchangeable evidence (ds §10 blind spot
 *   5). They may only be compared on the TARGET LABEL, never on the CAS count:
 *
 *     IPM_ACT_DEV   the FPGA traffic generator issues @ops serialized
 *                   `RdCurr` reads at the candidate's PA with target_hdm = 0.
 *                   RdCurr does not allocate in the DCOH, so repeat number
 *                   two is not a device-cache hit. This is the primary
 *                   classifier: it never runs on a host core, so no host
 *                   prefetcher, no host cache state and no core-side
 *                   speculation is in the loop.
 *     IPM_ACT_HOST  a pinned host core runs `clflush; mfence; load` @ops
 *                   times. Used to CROSS-VALIDATE the label from the other
 *                   side of the link, and to keep the run alive when the FPGA
 *                   is unavailable.
 *
 *   THE WINDOW is WORK then a matched-wall-time IDLE (ds §5.1), read from the
 *   SAME per-box handles, so ambient DRAM traffic is subtracted rather than
 *   assumed away. The net vector is what carries the label; the raw WORK and
 *   IDLE halves are kept for raw/cas_vectors.csv, because a rejected cell must
 *   still be auditable.
 *
 *   M2M IS A CROSS-CHECK, NOT A SECOND OPINION. The dominant `uncore_m2m_N`
 *   is recorded next to the dominant `uncore_imc_N` for the box_map_gate; it
 *   never overrides the iMC label.
 */

#ifndef __IPM_CLASS_H__
#define __IPM_CLASS_H__

#include <stdint.h>

#include "device/traffic_generator.h"
#include "ipm_vector.h"

typedef enum {
    IPM_ACT_DEV  = 0,
    IPM_ACT_HOST = 1
} ipm_actor_t;

/* Slot order of the iMC event table this module expects (see IPM_IMC_EVT in
 * ipm_class.c): read CAS, write CAS, RPQ inserts. */
enum { IPM_EV_CAS_RD = 0, IPM_EV_CAS_WR, IPM_EV_RPQ_INS, IPM_EV_N };

typedef struct {
    ipm_actor_t    actor;
    tgen_handle_t *tg;        /* IPM_ACT_DEV only; must be open           */
    uint8_t        dev_hint;  /* TGEN_HINT_RD_NC unless a caller overrides */
    uint32_t       ops;       /* classifier ops per WORK window           */
    int            host_cpu;  /* IPM_ACT_HOST: recorded, caller pins      */
    plat_imc_t    *imc;       /* per-box iMC handle on the home socket    */
    plat_imc_t    *m2m;       /* per-box M2M handle, may be NULL          */
    int            settle_us; /* drain between WORK and IDLE              */
} ipm_class_t;

typedef struct {
    ipm_vec_t vec;                     /* WORK / IDLE / net CAS_RD per box */
    int       m2m_nbox;
    int64_t   m2m_work[IPM_MAX_BOX];
    int64_t   m2m_idle[IPM_MAX_BOX];
    int64_t   m2m_net[IPM_MAX_BOX];
    int       m2m_dom;                 /* dominant M2M box slot, -1 none   */
    uint64_t  completed_ops;           /* actor's own completion count     */
    uint64_t  elapsed_ns;              /* WORK window wall time            */
    uint32_t  dev_cycles;              /* FPGA-side cycles, device arm only */
    int       rc;                      /* actor return code, 0 = ok        */
} ipm_cell_t;

/* The iMC and M2M event tables this module programs. Exposed so the probe can
 * open the handles itself (they outlive a cell) and so the manifest can record
 * exactly what was counted. @n receives the table length. */
const plat_imc_evt_t *ipm_imc_evt(int *n);
const plat_imc_evt_t *ipm_m2m_evt(int *n);

/*
 * Classify ONE candidate.
 *
 * @va  the candidate's virtual address, mapped and resident. Needed by the
 *      host actor, and used by BOTH actors to CLFLUSH the line out of the host
 *      cache first -- a device RdCurr against a line sitting in some core's L2
 *      is answered by the cache, not by DRAM, and would classify nothing.
 * @pa  the candidate's physical address. What the traffic generator drives.
 *
 * Returns 0 when the window ran (which is NOT the same as "the cell passed a
 * gate" -- read @out and call ipm_vec_gates()), -1 on a bad argument or a
 * counter read failure. An actor error is reported in @out->rc, not here:
 * a device task that came back STOPPED is a measurement result with a raw
 * vector attached, and must reach the CSV.
 */
int ipm_class_run(ipm_class_t *c, volatile uint64_t *va, uint64_t pa,
                  ipm_cell_t *out);

/* Name of @actor for the CSV `classifier` column: "dev" / "host". */
const char *ipm_actor_name(ipm_actor_t a);

#endif /* __IPM_CLASS_H__ */
