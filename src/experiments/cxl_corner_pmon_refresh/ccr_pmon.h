/**
 * File: src/experiments/cxl_corner_pmon_refresh/ccr_pmon.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md
 *   sections 5.1 and 5.2.
 *
 *   THE WINDOW, AND WHY IT IS NOT pmon_phase(). Three things the existing
 *   reader in src/experiments/cacheline_latency/pmon_figs.c cannot do, all of
 *   them required here:
 *
 *     1. PER BOX. Its M2M/iMC output is a socket SUM. "Which controller"
 *        cannot be answered by a sum, and a sum's background is eight boxes
 *        wide when the signal is one box wide.
 *     2. RAW ARMS. It publishes WORK-IDLE with the negative clamped to 0. A
 *        confidence interval needs the arms separately and needs the negative.
 *     3. PREPARATION OUTSIDE. Its replay re-drives the construction inside
 *        the same enable. Here every arm is
 *            counters OFF -> construct -> baseline -> ON -> ops -> OFF -> read
 *        and a deliberate extra-preparation null proves it.
 *
 *   TWO SHUTTERS, BOTH CLOSED. MSR 0x2ff0 gates the CHA MSR counters; whether
 *   it also gates the perf uncore boxes is a property of the part and the
 *   kernel, not something a measurement may assume. So every window boundary
 *   drives BOTH the freeze bit and PERF_EVENT_IOC_ENABLE/DISABLE. The two are
 *   also verified separately in phase A -- ds section 5.2 says so in as many
 *   words.
 *
 *   NO MULTIPLEXING IN A MAIN RESULT. Four slots per iMC box, four per CHA
 *   box; a pass that wants five events is split into two passes rather than
 *   rotated. plat_imc_status_window() (L0, added for this experiment) reports
 *   per (box, event) whether the window's enabled and running nanoseconds were
 *   equal; anything else makes that counter UNAVAILABLE for the window. An
 *   unavailable counter is written as an empty field with a status, never 0.
 */

#ifndef CCR_PMON_H
#define CCR_PMON_H

#include <stdint.h>
#include <stdio.h>

#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"

/* One measurement pass = one CHA programming. The memory pass programs no CHA
 * event at all; the iMC/M2M handles stay open across every pass, so a CHA pass
 * carries its memory counters too and they are recorded as cross-checks. */
typedef enum {
    CCR_PASS_MEM = 0,     /* memory only: iMC CAS rd/wr + M2M reads/writes  */
    CCR_PASS_DIR,         /* directory lookups, OSB broadcast, snoops sent  */
    CCR_PASS_SF,          /* SF S/E/H state lookups + HitMe lookups         */
    CCR_PASS_TOR_INS,     /* TOR inserts by source queue: PRQ/RRQ/IPQ/all   */
    CCR_PASS_TOR_PRQ,     /* PRQ_NON_IOSF occupancy + inserts + clockticks  */
    CCR_PASS_TOR_RRQ,     /* RRQ occupancy + inserts + clockticks           */
    CCR_PASS_HITME,       /* HitMe hit/miss + directory updates             */
    /* Added 2026-09-09 for the HDM Host Bias breakdown refresh
     * (doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md section
     * 5.1). tor_ipq is the one that spec marks REQUIRED: the seven passes
     * above give the holder socket's IPQ *inserts* only, and an insert count
     * is not a lifetime. The encodings are cacheline_latency/pmon_figs.c's
     * PASS_R, PASS_B and plat_msr.h's block -- none of them are new here. */
    CCR_PASS_TOR_IPQ,     /* IPQ occupancy + inserts + clockticks            */
    CCR_PASS_SNOOP_SPLIT, /* SNOOPS_SENT bcst/direct x local/remote          */
    CCR_PASS_SNOOP_RESP,  /* snoop responses received, four bins             */
    CCR_PASS_PRQ_REJ,     /* PRQ ingress inserts and rejects                 */
    /* Added 2026-09-11 for llc_breakdown_counters (ds s6.2): the four LLC
     * request classes the llc_counter_smoke judged alive, same encodings as
     * cacheline_latency's PASS_S.  Not in cxl_corner_pmon_refresh's default
     * pass list (a new default would change what its published command lines
     * measure). */
    CCR_PASS_LLC_REQ,     /* LLC_LOOKUP DRd / RFO / local writes x2          */
    CCR_PASS_N
} ccr_pass_t;

const char *ccr_pass_name(ccr_pass_t p);
int         ccr_pass_parse(const char *s, ccr_pass_t *out);

/* Schema 2 writes op (tail-us=0) OR total (tail-us>0), from independently
 * rebuilt runs. TAIL is retained only for reading schema-1 artifacts. */
typedef enum { CCR_SEG_OP = 0, CCR_SEG_TAIL, CCR_SEG_TOTAL, CCR_SEG_N } ccr_seg_t;
const char *ccr_seg_name(ccr_seg_t s);

typedef enum {
    CCR_ARM_IDLE_BEFORE = 0, CCR_ARM_WORK, CCR_ARM_IDLE_AFTER,
    CCR_ARM_NULL_A, CCR_ARM_NULL_B, CCR_ARM_N
} ccr_arm_t;
const char *ccr_arm_name(ccr_arm_t a);

/* Slot budget. CHA and iMC boxes both have four general counters. */
#define CCR_MAX_EVT      4
#define CCR_IMC_EVTS     2   /* CAS_COUNT.RD, CAS_COUNT.WR                  */
#define CCR_M2M_EVTS     2   /* IMC_READS.ALL, IMC_WRITES.ALL               */

/* Slot order of the iMC and M2M handles, fixed so the CSV names cannot drift. */
enum { CCR_IMC_CAS_RD = 0, CCR_IMC_CAS_WR };
enum { CCR_M2M_RD = 0, CCR_M2M_WR };

typedef struct ccr_pmon ccr_pmon_t;

/* Open the four per-box memory handles (iMC and M2M, one per socket), borrowing
 * @cha. With NULL, raw memory snapshots remain available, but measured windows
 * fail boundary validation because no global shutter is available. Returns
 * NULL only when nothing at all opened. */
ccr_pmon_t *ccr_pmon_open(plat_cha_t *cha, int nsock);

/* Program the CHA boxes for @pass. Memory handles are untouched (they hold the
 * same events for the whole run, which is what lets a CHA pass carry a memory
 * cross-check). Returns 0, or -1 when the CHA handle is absent and @pass needs
 * one. */
int ccr_pmon_program(ccr_pmon_t *m, ccr_pass_t pass);

/* Both shutters. @on = 1 opens (counters run), 0 closes. Every window boundary
 * goes through here so the freeze bit and the perf ioctl can never drift
 * apart. Returns the number of perf fds the ioctl reached, or -1. */
int ccr_pmon_enable(ccr_pmon_t *m, int on);

/* Global-shutter call midpoints and their uncertainty spans. The perf enabled
 * time includes ioctl work under global freeze and is not this interval. */
typedef struct {
    uint64_t open_ns[2], close_ns[2], open_span_ns[2], close_span_ns[2];
    int ok[2];
} ccr_boundary_t;
void ccr_pmon_boundary(const ccr_pmon_t *m, ccr_boundary_t *out);

/* One snapshot of everything: CHA raw counters plus per-box iMC/M2M raw counts
 * with their per-event enabled/running/read_ok status. */
typedef struct {
    plat_cha_snap_t   cha;
    plat_imc_status_t imc[2];   /* [socket] */
    plat_imc_status_t m2m[2];
    uint64_t          ns;       /* CLOCK_MONOTONIC at the snapshot */
} ccr_snap_t;

/* Refuses an open window: full snapshots must not become measured traffic. */
int ccr_pmon_snap(ccr_pmon_t *m, ccr_snap_t *out);

/* ---- accessors over a pair of snapshots ---------------------------------- */

int  ccr_pmon_nsock(const ccr_pmon_t *m);
int  ccr_pmon_imc_nbox(const ccr_pmon_t *m, int sock);
int  ccr_pmon_m2m_nbox(const ccr_pmon_t *m, int sock);
int  ccr_pmon_imc_box_id(const ccr_pmon_t *m, int sock, int b);
int  ccr_pmon_m2m_box_id(const ccr_pmon_t *m, int sock, int b);
int  ccr_pmon_unavailable(const ccr_pmon_t *m);
int  ccr_pmon_cha_nevt(const ccr_pmon_t *m);
const char *ccr_pmon_cha_evt_name(const ccr_pmon_t *m, int slot);
uint8_t  ccr_pmon_cha_evt_event(const ccr_pmon_t *m, int slot);
uint8_t  ccr_pmon_cha_evt_umask(const ccr_pmon_t *m, int slot);
uint64_t ccr_pmon_cha_evt_ext(const ccr_pmon_t *m, int slot);

/* iMC/M2M window difference for one (socket, box slot, event slot). Returns 1
 * when the window was CLEAN (both reads ok, enabled == running, non-zero) and
 * writes @d; returns 0 and leaves @d untouched otherwise -- the caller must
 * then write the field EMPTY with an `unavailable` status. */
int ccr_win_imc(const ccr_snap_t *a, const ccr_snap_t *b,
                int sock, int box, int evt, int64_t *d,
                uint64_t *enabled_ns, uint64_t *running_ns);
int ccr_win_m2m(const ccr_snap_t *a, const ccr_snap_t *b,
                int sock, int box, int evt, int64_t *d,
                uint64_t *enabled_ns, uint64_t *running_ns);

/* CHA window difference for one (socket, cha, slot). CHA counters are MSR
 * reads with no enabled/running concept, so this is a plain masked difference;
 * `ok` is whether that CHA box is active on that socket. */
int64_t ccr_win_cha(const ccr_pmon_t *m, const ccr_snap_t *a,
                    const ccr_snap_t *b, int sock, int cha, int slot);

/* The WHOLE CHA difference in one pass. ccr_win_cha() rebuilds the full
 * 2 x 64 x 4 difference for every cell it is asked for, which is fine for a
 * handful of lookups and quadratic when an accumulator walks every box; the
 * window loop uses this instead. @out is zeroed when no CHA handle is open. */
void ccr_win_cha_all(const ccr_pmon_t *m, const ccr_snap_t *a,
                     const ccr_snap_t *b, plat_cha_delta_t *out);
int ccr_pmon_cha_active(const ccr_pmon_t *m, int sock, int cha);

/* Write the programmed event table of @pass to @f, one line per (pmu, slot),
 * for the manifest. */
/* The iMC / M2M event tables this experiment programs, so a caller writing a
 * per-box CSV row can name the event and its encoding instead of hard-coding a
 * second copy of the table. */
const plat_imc_evt_t *ccr_pmon_imc_evt(int *n);
const plat_imc_evt_t *ccr_pmon_m2m_evt(int *n);

void ccr_pmon_dump_events(const ccr_pmon_t *m, ccr_pass_t pass, FILE *f);

void ccr_pmon_close(ccr_pmon_t *m);

#endif /* CCR_PMON_H */
