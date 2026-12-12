/**
 * File: src/experiments/dram_rw_bwlat/rw_wprobe.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md
 *                (rev 2) §2.2.3, §5.3, §5.5.
 *   Execution plan:
 *                doc/specs/2026-09-01-dram-bwlat-write-probe-extension-plan.zh.md
 *                §4.3, Task 2.
 *
 *   THE HOST WRITE PROBE: a `CLFLUSH`-triggered dirty writeback, timed one
 *   line at a time.
 *
 *   IT IS NOT STORE LATENCY, AND THE DISTINCTION IS THE WHOLE REASON THIS FILE
 *   EXISTS. A cacheable store retires into the store buffer; the interval
 *   between its retirement and the moment its data reaches media is unbounded
 *   and unobservable from the core. Timing a store and calling the result a
 *   write latency invents a quantity. What CAN be timed is the operation that
 *   forces a specific dirty line out: CLFLUSH, followed by a fence that makes
 *   its completion an instant. That is what the write-probe panels plot, and
 *   `probe_completion = clflush_mfence` says so in every row.
 *
 *   THREE PHASES, AND ONLY THE MIDDLE ONE IS INSIDE THE SHUTTER:
 *
 *       rw_wprobe_seed()    full-line cacheable stores + MFENCE   (shutter
 *                           CLOSED, pressure PARKED)
 *       rw_wprobe_resident() the dirty-state survival check       (still out)
 *       rw_wprobe_run()     the timed CLFLUSH+MFENCE per line     (INSIDE)
 *       rw_wprobe_verify()  cold readback of every payload        (shutter
 *                                                                  CLOSED)
 *
 *   Seeding inside the window would put the stores' RFO traffic into an x axis
 *   whose entire meaning is a direction (ds §9 item 15). That ordering is a
 *   construction discipline, not something a gate can repair afterwards.
 *
 *   WHAT PROVES THE LINE WAS DIRTY. Two witnesses, and they answer different
 *   halves of the question:
 *
 *     - rw_wprobe_resident() samples k of the seeded lines with a timed load
 *       just before the window. A fast hit means the line is still in this
 *       core's private cache; since nothing but our own full-line stores has
 *       touched it, resident implies dirty. This is the CONSTRUCTION check,
 *       and it is what G_PROBE_STATE reads.
 *     - the iMC's write CAS per timed op, measured by the caller in the solo
 *       windows. A flush of a dirty line owes exactly one write CAS; a flush
 *       of a line that was already evicted owes none. This is the OUTCOME
 *       check, and it is what G_PROBE_MEDIA reads.
 *
 *   The second is the stronger claim and the one that catches the failure mode
 *   this probe actually has: at high pressure the LLC/SF can back-invalidate
 *   the probe's private copy between the seed and the flush, and the timed
 *   CLFLUSH then measures a no-op. Keep the slice SMALL and the seed-to-flush
 *   gap SHORT; `--wprobe-lines` is frozen per campaign and recorded in the
 *   manifest.
 */

#ifndef RW_WPROBE_H
#define RW_WPROBE_H

#include <stdint.h>

#include "../dram_bwlat/db_pool.h"

enum { RW_FENCE_SFENCE = 0, RW_FENCE_MFENCE = 1, RW_FENCE_LOAD = 2 };

/* "sfence" / "mfence" / "mfence+load"; "?" on a bad value. This string is what
 * `probe_completion` and the caption must carry. PURE. */
const char *rw_fence_name(int fence);
int         rw_fence_parse(const char *s, int *out);

typedef struct {
    long     samples;        /* lines to seed and time; one flush each        */
    double   ramp_floor_ns;  /* the caller's measured ramp floor, for the CSV */
    /* Lines sampled by rw_wprobe_resident(). 0 disables the check, which sets
     * state_ok = 0 rather than 1: "I did not ask" is not "it passed". */
    long     resident_k;
    /* WHICH FENCE CLOSES THE TIMED INTERVAL. ds §2.2.3 requires this to be
     * chosen by MEASUREMENT and then written into the spec, the raw metadata
     * and the caption -- not assumed. Phase 0 sweeps it.
     *   RW_FENCE_SFENCE  store fence
     *   RW_FENCE_MFENCE  full fence; the SDM orders CLFLUSH with MFENCE
     *   RW_FENCE_LOAD    MFENCE, then a dependent load of the flushed line,
     *                    which cannot retire until the line is fetched again
     * The third is the only one that waits on the MEMORY SYSTEM rather than on
     * the core's own ordering, and it is therefore the only one that can turn
     * a posted writeback into a timed interval -- at the price of measuring a
     * flush AND a refill. See rw_fence_name(). */
    int      fence;
    /* A load at or below this many ns counts as a private-cache hit. The
     * default (see rw_wprobe_cfg_default) is well under a DRAM service and
     * well above an L1 hit, so it separates resident from evicted without
     * trying to tell L1 from L2. */
    double   resident_ns;
} rw_wprobe_cfg_t;

typedef struct {
    double   p25, p50, p75, p95, p99, mean;
    long     n;                 /* lines actually timed                       */
    uint64_t elapsed_ns;
    uint64_t nop_bracket_ticks; /* the frame subtracted from every sample     */

    /* G_PROBE_STATE inputs. resident_checked == 0 means the check did not run
     * and state_ok is 0. */
    long     resident_checked;
    long     resident_hits;
    int      state_ok;

    /* G_PROBE_DATA inputs, filled by rw_wprobe_verify(). */
    long     verify_checked;
    long     verify_bad;
    int      data_ok;
} rw_wprobe_res_t;

/* Sensible frozen defaults; the caller overrides samples from the CLI. */
void rw_wprobe_cfg_default(rw_wprobe_cfg_t *c);

/**
 * rw_wprobe_seed - write a fresh full-line payload into every line of @s.
 *
 * Line i gets @pat_base + i in all eight 8-byte words, so a later readback can
 * tell "the write landed" from "the line already held this" -- a constant
 * payload would make rw_wprobe_verify() prove nothing.
 *
 * Ordinary CACHEABLE stores, deliberately: the line must end up dirty in this
 * core's private cache, which is the state the timed CLFLUSH then evicts. An
 * NT store would bypass the cache and leave nothing to flush.
 *
 * Ends with MFENCE. CALL WITH THE SHUTTER CLOSED AND THE PRESSURE PARKED.
 * Returns 0 / -1.
 */
int rw_wprobe_seed(const db_slice_t *s, uint64_t pat_base);

/**
 * rw_wprobe_resident - the dirty-state survival check (G_PROBE_STATE).
 *
 * Times a load on @cfg->resident_k evenly spaced lines of @s and counts how
 * many came back at or under @cfg->resident_ns. A load HIT on an M line leaves
 * it M, so this observes the state without destroying it.
 *
 * Fills @out->resident_checked / _hits / state_ok and touches nothing else.
 * CALL OUTSIDE THE COUNTED WINDOW. Returns 0 / -1.
 */
int rw_wprobe_resident(const rw_wprobe_cfg_t *cfg, const db_slice_t *s,
                       rw_wprobe_res_t *out);

/**
 * rw_wprobe_run - the timed window: one CLFLUSH + @cfg->fence per line of @s.
 *
 * ONE SAMPLE IS ONE LINE. Unlike the read probe there is no dependent chain to
 * build -- each flush is independent, so there is nothing to serialize and no
 * hop divisor. The per-sample frame (two rdtscp's and their fences) is
 * measured as a MINIMUM over a calibration burst and subtracted, the same
 * treatment gd_probe gives its chase.
 *
 * WHY MFENCE, MEASURED NOT ASSUMED (Phase 0, 2026-09-01). SFENCE orders
 * STORES; it does not wait for a posted CLFLUSH, and it left p50 at the 2 ns
 * timer floor on 256 lines whose write CAS was 1.34 per op -- the writeback
 * plainly happened, outside the timed interval. MFENCE reached 125 ns with the
 * media account unchanged. MFENCE plus a dependent load of the flushed line
 * reached 242 ns but raised the read CAS from 0.32 to 2.61 per op, so it times
 * a flush AND a refill. If a future measurement changes this, change it here
 * AND in ds §2.2.3 AND in the caption -- all three, or the published completion
 * boundary stops matching the code.
 *
 * @label goes to plat_samples_label() and must be unique per window. Returns
 * 0 / -1; *out's latency fields are left zero on failure, so check the return
 * code -- a failure is not a measured zero.
 */
int rw_wprobe_run(const rw_wprobe_cfg_t *cfg, const db_slice_t *s,
                  const char *label, rw_wprobe_res_t *out);

/**
 * rw_wprobe_verify - cold readback of every payload (G_PROBE_DATA).
 *
 * Flushes each line first, so the value read comes from memory rather than
 * from a copy the verification itself installed. Fills @out->verify_checked /
 * _bad / data_ok. CALL WITH THE SHUTTER CLOSED. Returns 0 / -1.
 */
int rw_wprobe_verify(const db_slice_t *s, uint64_t pat_base,
                     rw_wprobe_res_t *out);

#endif /* RW_WPROBE_H */
