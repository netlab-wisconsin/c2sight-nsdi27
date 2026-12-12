/**
 * File: src/experiments/hitme_s1_batch/hs_probe.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   THE PROBE: one fresh victim line taken through
 *
 *       untimed   S1 builder write V        -> M@S1
 *       untimed   S0 holder  write V        -> M@S0 + A(S0) at the S1 home
 *       TIMED     S1-local ownership write  -> the HitMe hit under measurement
 *
 *   (ds section 3.5), repeated for a burst of samples inside a pressure
 *   window. Two adapters share every untimed step and differ only in who
 *   issues the last one:
 *     IntraC   a pinned socket-1 core, timed with host_store_cacheable()
 *              (store + mfence, so the RFO is on the critical path).
 *     IntraCD  the socket-1-attached CXL device, `WR_OWNED`
 *              (RdOwnNoData/RdOwn + write), timed by the traffic generator's
 *              own 400 MHz counter. NOT RdCurr: RdCurr is not an ownership
 *              write and would not consume the A entry.
 *
 *   THREE STATIONS, ONE TOKEN. Each step must run on its own pinned core --
 *   a builder that migrated between sockets would spray remote reads across
 *   the home package, and a remote read served WITHOUT a forward is exactly
 *   the flow that deallocates the entry the next step is supposed to hit. So
 *   the three (four, with the device) threads are created once, pinned and
 *   ramped once, and hand one token around: station k of sample i runs when
 *   the token reads i * 3 + k.
 *
 *   THE VICTIM IS RECYCLED, AND THAT IS SAFE HERE. The sequence is a complete
 *   rebuild from whatever state the line was left in, and it ends at M@S1 --
 *   which is exactly its own starting point. Only ONE victim is live at a
 *   time, so the pool never has two A entries competing for the reserved
 *   visible set's ~24 conflict slots. What is NOT safe is leaving the device
 *   holding it: an IntraCD sample therefore ends with a single-line DCOH
 *   flush, outside the timing bracket, before the line may be reused.
 *
 *   NO FLUSH BETWEEN CONSTRUCTION AND THE TIMED OP, EVER. A CLFLUSH reaches
 *   the home CHA and was MEASURED on this rig (2026-08-27) to deallocate the
 *   entry: hit/op 1.00 -> 0.00, dir/op 0.00 -> 1.00. It is a control, not a
 *   preparation step (ds section 3.2).
 */

#ifndef __HS_PROBE_H__
#define __HS_PROBE_H__

#include <stddef.h>
#include <stdint.h>

#include "hs_plan.h"
#include "device/traffic_generator.h"
#include "platform/plat_pmon_cha.h"

#define HS_PROBE_MAX 4096

typedef struct hs_probe hs_probe_t;

typedef struct {
    int  cpu_b1;        /* socket-1 builder: the first, allocating write     */
    int  cpu_b0;        /* socket-0 holder: the write that leaves A(S0)      */
    int  cpu_p;         /* socket-1 probe core: the timed IntraC store       */
    int  cpu_dev;       /* socket-0 device station: issues the tgen task     */
    tgen_handle_t *tg;  /* NULL disables the IntraCD adapter                 */
    /* The per-op CENSUS taps. See hs_probe_census(). */
    plat_cha_t *cha;
    int         cha_sock;
    int         cha_id;
    /* THE CONTROL ARENA, AND WHY IT IS THE CALLER'S TO CHOOSE.
     *
     * The stations hand work over through a token, and whichever station is
     * waiting SPINS on it -- across the socket boundary, because the three
     * stations are on both packages. That is a shared line being read at
     * memory speed from the other socket for the whole of every bracket. If
     * it happens to home to the CHA under measurement, every one of those
     * polls is a remote request landing on the counter.
     *
     * MEASURED 2026-08-28: with the control block left where malloc() put it,
     * the census floor (two adjacent counter reads with NO operation between
     * them) read 1.04 HitMe hits per op in one run and 0.098 in another --
     * the difference being nothing but which CHA the allocator's page landed
     * the token line on. A 1/op oracle cannot be read through that.
     *
     * So the caller supplies an ARRAY of HS_PROBE_CTL_LINES pointers, each to
     * one 64 B-aligned line whose home CHA it has checked is NOT the measured
     * one. It is an array and not a base pointer because consecutive lines
     * have DIFFERENT home CHAs -- the slice hash reads PA[6] upward -- so a
     * contiguous block cannot be all-safe. NULL falls back to an internal
     * allocation, and the run must then treat the per-op figures as unbounded
     * from below. */
    void *const *ctl_lines;
} hs_probe_cfg_t;

/* Cache lines hs_probe_open() wants in cfg->ctl. */
#define HS_PROBE_CTL_LINES 8

/* THE PER-OP CENSUS, and why a window bracket cannot replace it.
 *
 * A counter bracket around a whole probe sample counts all THREE of its
 * writes: the S1 builder write and the S0 holder write both reach the same
 * home CHA and both do a HitMe lookup of their own. The first hardware run of
 * 2026-08-28 measured lookup/op = 4.1 that way and the A-entry oracle could
 * not be read off it at all.
 *
 * With the census on, the final station STOPS either side of its own op and
 * the CONTROLLER reads the home CHA's four counters there, so the deltas
 * cover the timed op alone. That is the only figure ds section 4's oracle
 * (`lookup ~ 1/op, hit high, dir ~ 0/op`) can be decided on.
 *
 * THE READS COME FROM THE CONTROLLER, AND THAT IS NOT A CONVENIENCE. A pread
 * on /dev/cpu/N/msr is a syscall, and a syscall issued from a SOCKET-1 core
 * touches socket-1 kernel lines -- one in thirty-two of which homes to the CHA
 * being read. Measured 2026-08-28: the same census taken from the probe core
 * (cpu 36, socket 1) carried a floor of 15.3 lookups and 12.1 directory
 * lookups per op, while the identical census taken from a socket-0 core
 * carried 0.59 and 0.09. The controller sits on socket 0, so its preads reach
 * socket 1 as an IPI to one core running a tiny handler instead of a full VFS
 * path on the measured socket.
 *
 * A matched empty read-read pair is still subtracted as a floor. The
 * controller must call hs_probe_census_pump() while the burst runs -- the
 * stations block waiting for it. Off by default; it is for the PARKED Phase-0
 * oracle, not for a loaded rate cell. */
void hs_probe_census(hs_probe_t *p, int on);

/* Serve one census handshake if a station is waiting at its op. Call it in
 * the poll loop while a burst runs. Returns 1 if a sample was served. */
int hs_probe_census_pump(hs_probe_t *p);

hs_probe_t *hs_probe_open(const hs_probe_cfg_t *cfg);
void        hs_probe_close(hs_probe_t *p);

/* Which construction a burst uses.
 *   NORMAL   ds section 3.5: S1 write, S0 write, timed S1 write. The line
 *            carries an A(S0) entry when the timed op arrives.
 *   NOENTRY  the same victim is INVALIDATED first and the S1 builder write is
 *            OMITTED, so the S0 write is served from MEMORY and leaves no
 *            entry (a memory-served remote request allocates nothing --
 *            measured 0.0000 hit/op in two earlier campaigns). The timed S1
 *            write then takes the directory-miss path.
 *
 *            The invalidation is a CLFLUSH issued BEFORE any construction
 *            write, which is a different act from the one ds section 3.2
 *            forbids: what may never happen is a flush BETWEEN construction
 *            and the timed op, because that flush deallocates the entry the
 *            probe is meant to hit.
 *
 *            At the batch level ds section 5.3 names two controls,
 *            `alloc_noentry` and `lookup_miss`. At the PROBE level they are
 *            the same three instructions -- the probe's timed op IS its
 *            lookup -- so there is one construction here and the row's
 *            `pressure_action` column carries which control it belongs to.
 */
typedef enum { HS_CONS_NORMAL = 0, HS_CONS_NOENTRY, HS_CONS_N } hs_cons_t;
const char *hs_cons_name(hs_cons_t c);

typedef struct {
    size_t   n;                     /* samples completed                     */
    double   lat_ns[HS_PROBE_MAX];  /* per-sample timed final op             */
    uint64_t ticks[HS_PROBE_MAX];   /* raw TSC ticks / FPGA cycles           */
    uint64_t at_ns[HS_PROBE_MAX];   /* CLOCK_MONOTONIC instant of each op    */
    uint64_t setup_ops;             /* untimed writes issued                 */
    uint64_t final_ops;             /* timed ops issued                      */
    uint64_t dev_fail;              /* device tasks that did not report SUCCESS */
    uint64_t dev_status_last;       /* the last tgen status seen             */
    double   census[PLAT_CHA_SLOTS];      /* summed home-CHA deltas of the
                                           * TIMED op                        */
    double   census_floor[PLAT_CHA_SLOTS];/* the same bracket with NO op in
                                           * it: four pread()s of kernel
                                           * traffic, which must be
                                           * subtracted                      */
    uint64_t census_n;              /* timed ops the census covered           */
} hs_probe_res_t;

/* Post a burst of @n samples over @lines / @phys and RETURN IMMEDIATELY; the
 * caller runs its pressure phase and polls. @gap_ns is spun at the start of
 * each sample, on the builder core. Returns 0, or -1 on a bad argument or a
 * path whose adapter is not available. */
int hs_probe_start(hs_probe_t *p, hs_path_t path, hs_cons_t cons,
                   void **lines, uint64_t *phys, size_t n, uint64_t gap_ns);

int hs_probe_busy(const hs_probe_t *p);

/* Block until the burst retires and fill @out. Returns 0, or -1 on timeout. */
int hs_probe_wait(hs_probe_t *p, hs_probe_res_t *out);

/* start + wait, for a caller with nothing to do inside the burst. */
int hs_probe_run(hs_probe_t *p, hs_path_t path, hs_cons_t cons,
                 void **lines, uint64_t *phys, size_t n, uint64_t gap_ns,
                 hs_probe_res_t *out);

/* The untimed writes one sample issues under @cons: 2 normally, 1 for the
 * two controls. The probe-only subtraction has to match these exactly. */
int hs_probe_setup_ops_per_sample(hs_cons_t cons);

#endif /* __HS_PROBE_H__ */
