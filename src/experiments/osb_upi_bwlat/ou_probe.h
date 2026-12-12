/**
 * File: src/experiments/osb_upi_bwlat/ou_probe.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   THE PROBE: one S1-local read of an S1-homed line whose only copy is
 *   Modified on S0, taken in two constructions that differ ONLY in whether
 *   the home CHA has a HitMe entry for it. ds §3.1.
 *
 *       GDIR    flush V              -> M@S0 + dir=A@S1, no HitMe entry
 *               S0 holder store V
 *               TIMED S1 read V      -> the directory is on the path unless
 *                                       OSB has already broadcast the snoop
 *
 *       HITME   flush V              -> the same holder, the same snoop, the
 *               S1 pre-store V          same UPI crossing -- but the S0 RFO
 *               S0 holder store V       is served by a FORWARD from S1, which
 *               TIMED S1 read V         is the one construction on this part
 *                                       that allocates a HitMe entry
 *
 *   THE TWO PATTERNS ARE DIFFERENT ON PURPOSE. The pre-store writes `pre_pat`
 *   and the holder writes `m_pat`; the timed read must observe `m_pat`. A
 *   stale forward of the pre-store copy is then a counted MISMATCH rather
 *   than an invisible wrong answer.
 *
 *   NO FLUSH BETWEEN CONSTRUCTION AND THE TIMED OP, EVER. The flush at the
 *   FRONT normalises whatever the previous sample left; a flush after the
 *   holder's store would deallocate the very entry the HitMe arm is built to
 *   hit (measured on this rig 2026-08-27: hit/op 1.00 -> 0.00, dir/op
 *   0.00 -> 1.00). Front flush and back flush are not the same act.
 *
 *   THREE STATIONS, ONE TOKEN, AND WHY THEY ARE PINNED THREADS. Each step
 *   must run on its own core on its own socket: a station that migrated would
 *   turn the S0 holder's store into an S1-local write and the construction
 *   would silently become a different corner. The stations are created once,
 *   pinned and ramped once, and hand a token around -- station k of sample i
 *   runs when the token reads i * 3 + k. The token line is supplied by the
 *   CALLER out of a control arena whose home CHA is neither the probe's nor
 *   the pressure's, because the waiting station spins on it across the socket
 *   boundary for the whole of every sample and those polls would otherwise
 *   land on the counter under measurement.
 *
 *   THE HOLDER ROTATES. `--probe-holder-cpus` may name several S0 cores;
 *   sample i is held by list[i % n]. Only one victim is live at a time (the
 *   next sample's front flush kills it), so rotation is not about capacity --
 *   it is about not making one core's store buffer and L2 the whole
 *   experiment's serialisation point.
 */

#ifndef __OU_PROBE_H__
#define __OU_PROBE_H__

#include <stddef.h>
#include <stdint.h>

#include "ou_plan.h"

#define OU_PROBE_MAX_HOLDERS 8
#define OU_PROBE_MAX_SAMPLES 262144

typedef struct ou_probe ou_probe_t;

typedef struct {
    int   cpu_pre;                              /* S1: flush + pre-store    */
    int   cpu_holder[OU_PROBE_MAX_HOLDERS];     /* S0: the M holder(s)      */
    int   nholder;
    int   cpu_req;                              /* S1: the timed read       */
    int   pin_freq;

    void **lines;        /* the victim pool, CALLER-OWNED                   */
    size_t nlines;

    /* The cross-socket handshake line. Its home CHA must be NEITHER the
     * probe's X NOR any pressure CHA -- see the header. NULL falls back to an
     * internal allocation and the run must then treat every per-op counter as
     * unbounded from below. */
    void  *ctl_line;
} ou_probe_cfg_t;

ou_probe_t *ou_probe_open(const ou_probe_cfg_t *cfg);
void        ou_probe_close(ou_probe_t *p);

/* Start a free-running burst in @regime and RETURN IMMEDIATELY. The stations
 * keep taking samples -- cycling through the victim pool -- until
 * ou_probe_stop() is called, so the probe covers the whole counted window
 * instead of a fixed prefix of it. @gap_ns is spun before each sample.
 * Returns 0, or -1 on a bad state. */
int ou_probe_start(ou_probe_t *p, ou_regime_t regime, uint64_t gap_ns);

/* Ask the stations to retire the sample in flight and park. */
void ou_probe_stop(ou_probe_t *p);

typedef struct {
    size_t   n;                  /* timed reads recorded                    */
    uint64_t setup_ops;          /* untimed construction writes issued      */
    uint64_t mismatches;         /* timed reads that saw the wrong pattern  */
    double  *lat_ns;             /* per-sample, owned by the probe          */
    double  *hot_ns;             /* the in-situ L1-hot bracket floor        */
    double   p25, p50, p75, p95;
    double   hot_p50;
} ou_probe_res_t;

/* Block until the stations park, then fill @out. The arrays live inside the
 * probe and stay valid until the next ou_probe_start(). Returns 0, or -1. */
int ou_probe_wait(ou_probe_t *p, ou_probe_res_t *out);

/* Drop every recorded sample. Call it when a WINDOW starts, not per
 * micro-window: a window's latency distribution is the union of its slices. */
void ou_probe_window_reset(ou_probe_t *p);

/* The construction writes ONE sample issues in @regime: 1 for gdir, 2 for
 * hitme. The pressure-only subtraction has to match these exactly. */
int ou_probe_setup_ops_per_sample(ou_regime_t regime);

#endif /* __OU_PROBE_H__ */
