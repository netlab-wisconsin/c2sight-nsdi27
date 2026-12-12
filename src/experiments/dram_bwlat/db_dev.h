/**
 * File: src/experiments/dram_bwlat/db_dev.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-dram-bwlat-ds.zh.md §3.1 (InterD /
 *   InterCD), §5 (`G_DEVICE`), §9 (dangerous actions).
 *   Execution plan: doc/specs/2026-08-28-dram-bwlat-plan.zh.md Task 5.
 *
 *   THE DEVICE PROBE: a SERIALIZED `RdCurr` walk of an arbitrary PA LIST on
 *   TGEN port 1, timed by the FPGA's own 400 MHz clock.
 *
 *   WHY ONE TASK PER PA. The traffic generator has no PA-list register. Its
 *   two address sources are a STRIDE cursor (addr + i*stride, one contiguous
 *   run) and the GF(2) WALKER (one XOR coset). A pool that is uniform over a
 *   16-CHA common set is neither: it is a scattered list. So each sample is
 *   its own single-beat task -- one MMIO programming burst, one 64 B read, one
 *   FPGA cycle count. That costs a host MMIO round trip per sample and buys
 *   exact control of which line is read, which is the whole point of the
 *   uniform pool. At ~10 us per sample a 128-sample window is ~1.3 ms, the
 *   same order as the host chase window it has to match.
 *
 *   THE TIMER IS THE DEVICE'S, NOT THE HOST'S. Each task reports its own PLD
 *   cycle count (TGEN_LAST_TASK_DONE[63:32], 2.5 ns per cycle), so the host's
 *   MMIO latency is NOT in the number. That also means the device y axis and
 *   the host y axis are different frames and must never be compared as
 *   absolute values (ds §3.1, §10 item 5).
 *
 *   NO DCOH ALLOCATION, AND WE CHECK. `RdCurr` (TGEN_HINT_RD_NC, hint 0x0)
 *   allocates nothing in the device cache by construction. db_dev_dcoh_probe()
 *   is the INVERTED HIT ORACLE that measures it instead of asserting it:
 *   re-read a sample of the lines just read, with NO flush in between, and a
 *   line that was cached would come back far faster. It runs OUTSIDE the
 *   counted window.
 *
 *   target_hdm IS HARD-WIRED TO 0. This experiment only ever reads host DRAM.
 *   Misdriving that bit wedges the DCOH MSHR and only a POWER CYCLE recovers
 *   it -- not a CXL reset. db_dev_run() refuses a PA that falls inside the
 *   discovered HDM node's range rather than trusting the caller's table.
 */

#ifndef DB_DEV_H
#define DB_DEV_H

#include <stddef.h>
#include <stdint.h>

#include "device/traffic_generator.h"

typedef struct {
    tgen_handle_t tg;
    int           open;
    /* The HDM node's PA range, from hdm_discover() + the kernel's resource
     * map. A PA inside it is REFUSED: see the header note. lo == hi == 0 means
     * "no HDM range was resolved", which is itself a refusal for any run that
     * opens the device. */
    uint64_t      hdm_lo, hdm_hi;
} db_dev_t;

typedef struct {
    /* per-hop-equivalent statistics, in ns, in the DEVICE frame */
    double   p25, p50, p75, p95, p99, mean;
    long     n;                 /* samples that completed with SUCCESS       */
    uint64_t issued;            /* tasks the host launched                   */
    uint64_t bstat_ar_fire;     /* port-1 AR beats the FPGA counted          */
    uint64_t bstat_ops_done;    /* BAT_OPS_DONE over the armed window        */
    uint64_t elapsed_ns;        /* host wall time of the walk                */
    int      status_bad;        /* tasks that did not return SUCCESS         */
    int      cycles_ovfl;       /* a task's 32-bit cycle counter saturated   */
    int      identities_ok;     /* tgen_bstat_check_identities()             */
    /* WRITE WINDOWS ONLY (db_dev_run_write). The read path leaves these 0,
     * which a caller must not read as "the write channels never fired" -- 
     * branch on which run function was called, never on the value. */
    uint64_t bstat_aw_fire;     /* port-1 AW beats accepted                  */
    uint64_t bstat_w_fire;      /* port-1 W beats accepted                   */
    uint64_t bstat_b_fire;      /* port-1 B responses returned               */
    uint64_t bstat_aw_stall;    /* AW cycles the fabric held us off          */
    uint64_t bstat_w_stall;
    uint64_t barrier_bad;       /* Write-Barrier ext-ops that did not SUCCEED */
    char     why[160];          /* first failure, for the report             */
} db_dev_res_t;

/**
 * db_dev_open - open the BAR, learn the HDM range, and leave the engine idle.
 *
 * @bdf: the device, e.g. "0000:bd:00.1".
 * Returns 0, or -1 with @why filled. On success the caller owns the handle
 * until db_dev_close(); every exit path, including a signal handler, must
 * reach db_dev_close() so no sticky register leaks into the next process.
 */
int  db_dev_open(db_dev_t *d, const char *bdf, char *why, size_t nwhy);

/**
 * db_dev_close - the full cleanup ladder.
 *
 * mode := 0, rate := 0, walker disarm, pressure disarm, soft reset, close.
 * A leaked TGEN_RATE cap or a leaked walk_en does not break THIS run -- it
 * silently breaks the next process, which is why the ladder is unconditional
 * and idempotent. NULL-safe.
 */
void db_dev_close(db_dev_t *d);

/**
 * db_dev_prepare - put the engine in the state a window expects.
 *
 * Soft reset, wait for DEVICE_READY, set TGEN_MODE_SERIALIZE, then arm BSTAT.
 * THE ARM COMES LAST: tgen_reset() folds into the BSTAT disarm strobe, so
 * arming first leaves an all-zero snapshot that reads as "the port never
 * fired" -- the exact opposite of the truth. Returns 0 / -1.
 */
int  db_dev_prepare(db_dev_t *d, char *why, size_t nwhy);

/**
 * db_dev_run - one timed window: @n serialized `RdCurr` reads of @pa[0..n).
 *
 * Every task uses skip_reset = 1 so the armed BSTAT window survives the whole
 * walk; db_dev_prepare() must have run immediately before. @label is passed to
 * plat_samples_label() and must be unique per window.
 *
 * *out is zeroed first, so a -1 return leaves an all-zero result -- check the
 * return code, a failure is not a measured zero. Returns 0, or -1 on a bad
 * argument, a PA inside the HDM range, or a register I/O error.
 */
int  db_dev_run(db_dev_t *d, const uint64_t *pa, long n, const char *label,
                db_dev_res_t *out);

/**
 * db_dev_run_write - one timed window: @n serialized full-line device WRITES.
 *
 * THE OPCODE IS `WOWrInvF`, AND IT IS NOT `WrCur`. The hint is
 * TGEN_HINT_WR_NC (write task, hint 4'b0000) on a FULL 64 B line, which this
 * IP's DCOH translates to `WOWrInvF` -- a non-allocating write that leaves
 * nothing in the device cache (doc/fpga_spec.md §4.7). `WrCur` is a CXL 3.0
 * opcode and this is a CXL 1.1/2.0 IP: it is not reachable through any hint,
 * so no capture can ever observe it and nothing this function produces may be
 * labelled with it. The experiment owner approved `WOWrInvF` as the named
 * fallback on 2026-09-01 on exactly that condition.
 *
 * THE COMPLETION BOUNDARY IS WRITE + WRITE-BARRIER, NOT THE B RESPONSE. A
 * plain write's B fires when the DCOH COMMITS it; the line may still be
 * draining to memory. Each sample here is therefore a write task followed by a
 * TGEN_HINT_EXT_BARRIER ext-op, and the timed cycle count is the pair -- the
 * same construction tgen_run_write_fence_timed() documents, open-coded so both
 * halves can carry skip_reset = 1 and leave the armed BSTAT window alive.
 *
 * ONE REQUEST IN FLIGHT: TGEN_MODE_SERIALIZE, set by db_dev_prepare().
 *
 * @pat_base: sample i writes pattern @pat_base + i, replicated x8 across the
 *            512-bit beat (fpga_spec §4: wdata = {8{cfg_pattern}}). The caller
 *            verifies by cold-reading any 8-byte word of line i and comparing
 *            against @pat_base + i, OUTSIDE the counted window.
 *
 * Same refusals as db_dev_run: an HDM PA or a misaligned PA is rejected before
 * the first register write. Returns 0 / -1.
 */
int  db_dev_run_write(db_dev_t *d, const uint64_t *pa, long n, uint64_t pat_base,
                      const char *label, db_dev_res_t *out);

/**
 * db_dev_dcoh_probe - the inverted no-allocation oracle. RUN IT OUTSIDE THE
 * COUNTED WINDOW.
 *
 * Re-reads @k of the @n PAs just walked, with NO host flush and no device
 * flush in between. A `RdCurr` leaves nothing behind, so every re-read must
 * still be a cold memory service; a line that HAD been allocated in the DCOH
 * would come back at a fraction of @cold_p50_ns.
 *
 * @hit_frac receives the fraction of re-reads below @ratio * @cold_p50_ns
 * (0.0 is the clean answer). @ops receives the number of re-reads actually
 * issued. Returns 0 / -1.
 */
int  db_dev_dcoh_probe(db_dev_t *d, const uint64_t *pa, long n, long k,
                       double cold_p50_ns, double ratio,
                       double *hit_frac, uint64_t *ops);

/**
 * db_dev_flush_host_cache - tgen_ext_flush_host(), the between-cell cleanup.
 *
 * Unconditional even though `RdCurr` should have left nothing: the cost is one
 * extended op and the alternative is discovering a stale DCOH line 200 cells
 * into a sweep. Returns 0 / -1.
 */
int  db_dev_flush_host_cache(db_dev_t *d);

#endif /* DB_DEV_H */
