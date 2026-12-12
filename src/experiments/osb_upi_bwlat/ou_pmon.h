/**
 * File: src/experiments/osb_upi_bwlat/ou_pmon.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   ONE WINDOW, THREE COUNTER DOMAINS: the socket-1 CHAs (MSR), the six UPI
 *   link boxes (perf uncore, three per package) and both sockets' memory
 *   controllers (perf uncore). ds 2026-08-28-osb-upi-bwlat-ds.zh.md §5.1.
 *
 *   THE WINDOW BOUNDARY IS DOUBLE, AND THAT IS NOT BELT-AND-BRACES.
 *   MSR 0x2ff0 freezes the CHA counters. Whether it also gates the perf
 *   uncore boxes is a property of the part and the kernel, and an experiment
 *   may not assume it: if it does not, every "frozen" rearm phase would still
 *   be counted on the UPI side and the pressure-only subtraction would be
 *   against a window that includes the pool rebuild. So ou_pmon_begin/end
 *   drive BOTH the shutter and PERF_EVENT_IOC_ENABLE/DISABLE, which makes the
 *   counted region the same region either way. Phase 0 reports the frozen-gap
 *   delta so the question is answered on the record rather than assumed.
 *
 *   WHY A WINDOW ACCUMULATES MANY SLICES. The pressure pool is ONE-SHOT -- a
 *   line may be read once per counted slice, and a reader that runs off the
 *   end of its shard sets `exhausted` -- so a counted window is a few hundred
 *   microseconds at most. A full CHA snapshot is about a millisecond of preads -- more than
 *   the slice it would bracket. The instrument therefore snapshots ONCE per
 *   slice boundary and ADDS the delta into an accumulator, and the rearm time
 *   between slices simply lies outside every snapshot pair.
 *
 *   ALL-CHA SUM *AND* CHA X, BOTH KEPT. An OSB broadcast is counted on the
 *   CHA that issued it, and the probe's requests are spread over whichever
 *   CHAs the requester's own traffic touches -- so OSB.* and SNOOPS_SENT.*
 *   are read as the ALL-CHA SUM of the home socket. DIR_LOOKUP and HITME_HIT
 *   are properties of the probe line's home and are read at CHA X. Keeping
 *   both vectors is what lets a gate notice when the two disagree.
 *
 *   A DEAD fd IS NOT A ZERO. plat_imc_unavailable() is checked per handle and
 *   surfaced as `upi_unavail`; the caller writes the affected columns EMPTY
 *   and fails G_UPI_BOX rather than publishing a link share computed out of a
 *   vector with a hole in it.
 */

#ifndef __OU_PMON_H__
#define __OU_PMON_H__

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "ou_plan.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"

#define OU_SOCKS      2
#define OU_UPI_BOXES  PLAT_UPI_BOXES
#define OU_SLOTS      PLAT_CHA_SLOTS

/* ---- what each pass programs (ds §5.1), by SLOT ------------------------- */
/*
 * The names below are the ONLY way a caller should reach a slot. Writing
 * `d.cha_all[1]` and remembering that slot 1 is SNOOPS_SENT.LOCAL in pass O
 * but OSB.OFF_PWRHEURISTIC in pass Q is exactly how a cross-pass comparison
 * ends up comparing two different events.
 */
#define OU_EV_OSB_LOCAL_READ    "osb_local_read"
#define OU_EV_SNOOPS_LOCAL      "snoops_local"
#define OU_EV_DIR_LOOKUP_SNP    "dir_lookup_snp"
#define OU_EV_HITME_HIT         "hitme_hit"
#define OU_EV_OSB_OFF_PWR       "osb_off_pwr"
#define OU_EV_SNOOPS_BCST_LOCAL "snoops_bcst_local"
#define OU_EV_SNOOPS_DIRECT_LOC "snoops_direct_local"
/* CHA X's INGRESS, and it answers a question no other counter here can.
 *
 * The `fwd` pressure reads node-0 memory, so those lines are HOMED on S0 and
 * nothing they do is accounted on an S1 CHA as home -- OSB.LOCAL_READ at CHA X
 * is clean by construction whether or not the pool was sieved. But the request
 * still ENTERS S1 through the requester-side proxy CHA that the address hashes
 * to, and 1 line in 32 hashes to X. TOR_INSERTS.IA is what that box counts.
 *
 * So "pressure-only leaves CHA X alone" cannot be shown with OSB.LOCAL_READ;
 * ds section 4 Phase 0 item 3 says so explicitly. Pass C carries this instead
 * of SNOOPS_SENT.LOCAL (which pass O already has), which costs pass C its
 * G_SNOOP judgement -- ou_pass_gates() drops it automatically from the slot
 * table, so there is no second place to keep in sync. */
#define OU_EV_TOR_IA            "tor_ia"

#define OU_EV_UPI_CLOCKTICKS    "upi_clockticks"
#define OU_EV_TXL_ALL_DATA      "txl_all_data"
#define OU_EV_TXL_NON_DATA      "txl_non_data"
#define OU_EV_TXQ_INSERTS       "txq_inserts"
#define OU_EV_TXQ_OCC           "txq_occ"
#define OU_EV_TXL0P             "txl0p_cycles"
#define OU_EV_RXL0P             "rxl0p_cycles"
#define OU_EV_RXL_ALL_DATA      "rxl_all_data"
#define OU_EV_RXL_NON_DATA      "rxl_non_data"
#define OU_EV_RXQ_INSERTS       "rxq_inserts"

/* Slot of @name in @pass, or -1 when that pass does not carry it. PURE, and
 * the reason a caller can never index the wrong event. */
int ou_cha_slot(ou_pass_t pass, const char *name);
int ou_upi_slot(ou_pass_t pass, const char *name);

/* The programmed tables, for the manifest dump. @n receives the slot count. */
const plat_cha_evt_t *ou_cha_table(ou_pass_t pass, int *n);
const plat_imc_evt_t *ou_upi_table(ou_pass_t pass, int *n);
const plat_imc_evt_t *ou_imc_table(int *n);

/* ---- one measured window ------------------------------------------------ */

typedef struct {
    uint64_t counted_ns;                 /* summed open-shutter time        */
    int      slices;                     /* begin/end pairs accumulated     */

    /* CHA, home socket only. */
    double   cha_all[OU_SLOTS];          /* sum over every active CHA       */
    double   cha_x[OU_SLOTS];            /* the probe's home CHA            */
    int      cha_nactive;

    /* UPI, per socket: the 3-link sum and the per-link vector. */
    double   upi[OU_SOCKS][OU_SLOTS];
    double   upi_box[OU_SOCKS][OU_UPI_BOXES][OU_SLOTS];
    int      upi_nbox[OU_SOCKS];
    int      upi_unavail;                /* dead (box, event) fds, both sox */

    /* iMC, per socket. */
    double   imc_rd[OU_SOCKS], imc_wr[OU_SOCKS];
    int      imc_unavail;
} ou_win_t;

/* ---- WHICH GATES A PASS CAN EVEN JUDGE --------------------------------- */
/*
 * A gate a pass does not carry the counter for MUST NOT BE REQUIRED OF IT.
 * Four CHA counters and four UPI counters per pass is the whole budget, so
 * pass Q spends its four CHA slots on the power heuristic and the two snoop
 * shapes and has no DIR_LOOKUP, no HITME_HIT and no SNOOPS_SENT.LOCAL; pass C
 * spends its UPI slots on the Rx side and has no TxL_FLITS at all.
 *
 * MEASURED 2026-08-28: without this, every pass-Q cell of the Phase 0 oracle
 * was rejected for `gdir,hitme,snoop` and every pass-C cell for `press_dir`
 * -- gates that had nothing to read, reported as construction failures. A
 * rejection for a counter that was never programmed is not evidence, it is
 * noise in the one column an operator uses to decide whether to keep running.
 *
 * The caller intersects: required &= ou_pass_gates(pass). The gates that
 * survive in every pass are the structural ones -- topology, data validity,
 * frequency, the UPI box census and the cross-pass anchor -- which is exactly
 * the set that does not depend on which four events are loaded.
 */
uint32_t ou_pass_gates(ou_pass_t pass);

/* ---- WHICH SOCKET'S COUNTER IS "THIS DIRECTION" ------------------------ */
/*
 * THE MAPPING THE WHOLE EXPERIMENT RESTS ON -- THREE HELPERS, NOT ONE.
 *
 * The pressure is a PEER-MEMORY COLD READ and `fwd`/`rev` name the REQUEST
 * direction (ds §3.2). The 64 B response travels the OTHER way. So "this
 * direction's socket" is not one answer, it is THREE. This header used to
 * export a single tx/rx pair; that is a standing invitation to read the
 * request side and label it data, so both old names are gone and the grep
 * for them is part of the no-hardware regression:
 *
 *     fwd   S1 readers cold-load S0 memory
 *           request/header  S1 Tx -> S0 Rx      request_tx = S1
 *           returned data   S0 Tx -> S1 Rx      data_tx = S0, data_rx = S1
 *     rev   S0 readers cold-load S1 memory
 *           request/header  S0 Tx -> S1 Rx      request_tx = S0
 *           returned data   S1 Tx -> S0 Rx      data_tx = S1, data_rx = S0
 *
 * Getting it backwards does not crash and does not read zero -- both links
 * carry traffic in both directions -- it just labels the `rev` column with
 * the `fwd` number, and the direction result inverts. There is no hardware
 * gate that can catch that, which is why these are pure functions with a
 * test that asserts every cell of the table above.
 *
 * WHICH ONE EACH CONSUMER WANTS:
 *   G_PRESS_DIR, the x axis, G_RATE_MATCH's flit comparison, the per-link
 *   share            -> ou_dir_data_tx_sock()   (returned data)
 *   the request/header witness and the requester-side Tx queue pressure
 *                    -> ou_dir_request_tx_sock()
 *   the pass-C cross-check of the data side
 *                    -> ou_dir_data_rx_sock()   (against data_tx)
 *
 * Never cross-check a request Tx against a data Rx: they are different flits
 * travelling in different directions and they have no reason to agree.
 *
 * @grp is OU_PG_FWD / OU_PG_REV. Each returns the socket, or -1.
 */
int ou_dir_request_tx_sock(int grp);
int ou_dir_data_tx_sock(int grp);
int ou_dir_data_rx_sock(int grp);

/* The share of one socket's TxL data traffic carried by its BUSIEST link, in
 * @slot. One saturated link inside a healthy-looking aggregate is a different
 * machine from three evenly loaded ones, and the ds refuses to plot the sum
 * when they diverge. Returns -1 when the vector has a hole in it. */
double ou_upi_max_link_share(const ou_win_t *w, int sock, int slot);

/* ---- the handle --------------------------------------------------------- */

typedef struct ou_pmon ou_pmon_t;

typedef struct {
    int home_sock;     /* the socket whose CHAs are read (S1 here)          */
    int cha_x;         /* the probe line's home CHA on that socket          */
    int want_imc;      /* 0 skips the iMC handles (they are never optional
                        * for a formal run; the flag is for a smoke)        */
} ou_pmon_cfg_t;

/* Opens the CHA MSR handle and, per socket, the UPI and iMC perf handles.
 * Returns NULL only when the CHA side is unavailable -- a missing UPI box is
 * REPORTED (upi_unavail), not fatal, because "which box is missing" is
 * exactly what G_UPI_BOX has to be able to say. */
ou_pmon_t *ou_pmon_open(const ou_pmon_cfg_t *cfg);
void       ou_pmon_close(ou_pmon_t *p);

/* Program every domain for @pass. Leaves the shutter CLOSED and the perf
 * counters DISABLED -- i.e. nothing counts until ou_pmon_begin(). Returns 0
 * or -1. Reprogramming between passes is expected; reprogramming inside a
 * window is not (the accumulator is zeroed here). */
int ou_pmon_program(ou_pmon_t *p, ou_pass_t pass);

/* Start a counted SLICE: snapshot while frozen, then open the shutter and
 * enable the perf counters. */
void ou_pmon_begin(ou_pmon_t *p);

/* End the slice: freeze, disable, snapshot, and ADD the delta (and the
 * elapsed time) into the accumulator. */
void ou_pmon_end(ou_pmon_t *p);

/* Zero the accumulator. Call it when a new WINDOW starts, not per slice. */
void ou_pmon_window_reset(ou_pmon_t *p);

/* Copy the accumulator out. */
void ou_pmon_window_read(const ou_pmon_t *p, ou_win_t *out);

/* The counters observed while the shutter was CLOSED, over the whole life of
 * the handle. It is the direct evidence for the question the header raises:
 * if MSR 0x2ff0 does NOT gate the perf uncore, this is where the rearm
 * traffic would show up. A formal run records it; Phase 0 reports it. */
void ou_pmon_frozen_read(const ou_pmon_t *p, ou_win_t *out);

/* ---- the window arithmetic the gates read ------------------------------- */

/* NET = loaded - mean(pressure-only before, after), per CHA slot, with the
 * duration match already applied by the caller (each of the three windows is
 * normalised to its own counted_ns first). Every net is signed and NONE are
 * clamped: see ou_net_event() in ou_plan.h. */
void ou_win_net_probe(const ou_win_t *loaded, const ou_win_t *pa,
                      const ou_win_t *pb, double noise_frac,
                      double *net_all, double *net_x, int *ok);

/* Rate of @slot per second over @w's counted time. -1 when nothing counted. */
double ou_win_cha_rate(const ou_win_t *w, int slot, int at_x);
double ou_win_upi_rate(const ou_win_t *w, int sock, int slot);

/* Dump the programmed tables of @pass into @f as manifest lines. */
void ou_pmon_dump_tables(FILE *f, ou_pass_t pass);

#endif /* __OU_PMON_H__ */
