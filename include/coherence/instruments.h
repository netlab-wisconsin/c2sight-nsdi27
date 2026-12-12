/**
 * File: include/coherence/instruments.h
 * Author: Peichen Guo
 * Description:
 *   L2: one WORK−IDLE measurement window over the CHA uncore PMU.
 *
 *   THE IDLE DEFINITION (fixed 2026-06-15, and load-bearing):
 *
 *     IDLE = the start state is established exactly as in WORK (built while
 *     the counters are shuttered, so construction is never counted), the
 *     measured op is OMITTED, and a CPU-only spin of matching length stands
 *     in for it. NET = WORK − IDLE then means "the measured op's own
 *     coherence cost on the established state".
 *
 *     This definition replaced an earlier one on 2026-06-15. Runs before and
 *     after that date are NOT comparable, and any analysis citing an old run
 *     must first check which IDLE it used.
 *
 *   This module owns the window mechanics only: shutter, snapshot,
 *   difference, and the WORK−IDLE subtraction. It deliberately does NOT own
 *   a pass loop or a callback interface — the repo's experiments differ too
 *   much in shape, and the pass loop is ten lines the caller writes. The
 *   reference shape to copy is the "oq3" methodology
 *   (src/experiments/hdm_coherence/hdm_xsocket_snoop.c):
 *
 *     for each PASS (a set of <=4 events):        4 passes x 4 counters
 *         inst_open(pass_events)                  = 16 figures
 *         for each REP:
 *             build the state       (shuttered — never counted)
 *             inst_begin; RUN THE OP;   inst_end     -> WORK
 *             build the state again (shuttered)
 *             inst_begin; MATCHED SPIN; inst_end; inst_mark_idle
 *             inst_net -> accumulate per-CHA, report mean[min,max]
 *         inst_close
 *
 *   NET is SIGNED and per [socket][cha][slot]. A negative net is real
 *   information (the idle window caught more ambient than the work window),
 *   not an error to clamp. Summing ~34 CHAs is where the noise lives — read
 *   single CHAs where the effect concentrates.
 *
 *   Needs root (per-cpu MSR). ONE user of the CHA PMU per machine — the
 *   counters, the shutter and the freeze bit are all global state.
 */

#ifndef COHERENCE_INSTRUMENTS_H
#define COHERENCE_INSTRUMENTS_H

#include "platform/plat_pmon_cha.h"

typedef struct inst inst_t;

/* Program @evts (at most PLAT_CHA_SLOTS) on every CHA of @nsock sockets.
 * Counters come up SHUTTERED — nothing counts until inst_begin(). Returns
 * NULL if the PMU could not be opened or programmed (not root, no MSR). */
inst_t *inst_open(const plat_cha_evt_t *evts, int nevts, int nsock);

/* Open the shutter and snapshot the window start. */
void inst_begin(inst_t *in);

/* Snapshot the window end and close the shutter. The completed window is
 * held as "the last window" until the next inst_begin(). */
void inst_end(inst_t *in);

/* Declare the window that just ended the IDLE baseline. Typically called
 * after every idle rep; the latest call wins. */
void inst_mark_idle(inst_t *in);

/* NET = (last window) − (idle baseline), signed, per [socket][cha][slot].
 * Returns 0, or -1 if no idle baseline has been marked yet. */
int inst_net(const inst_t *in, plat_cha_delta_t *out);

/* The last window's raw delta (48-bit masked, clamped), no idle subtraction.
 * For RAW-mode reporting and for debugging a weird net. */
void inst_last(const inst_t *in, plat_cha_delta_t *out);

/* Number of active CHAs on @sock (passthrough, for per-CHA reporting). */
int inst_nactive(const inst_t *in, int sock);

/* Close the shutter, release the PMU (the global freeze is reopened so later
 * perf users see live counters), free. NULL-safe. */
int inst_close(inst_t *in);

#endif /* COHERENCE_INSTRUMENTS_H */
