/**
 * File: include/experiments/coh_matrix/coh_cell.h
 * Author: Peichen Guo
 * Description:
 *   Single-cell driver for the CXL coherence test matrix. One call to
 *   coh_run_cell() drives:
 *
 *     - page allocation on host DRAM or HDM,
 *     - virt-to-phys resolution,
 *     - host_perf bracket open/start/stop/read,
 *     - the two-step (host op, device op) sequence in the order picked by
 *       the direction axis,
 *     - per-step TSC latency capture (host op, device op, readback),
 *     - readback to confirm the final cache-line value,
 *     - cleanup.
 *
 *   The whole point of this module: be the ONLY place that "knows" what
 *   RAR / RAW / WAR / WAW mean, what host_var + dev_var pick, and how
 *   direction interleaves the two ops. Everything else in src/test/ is a
 *   thin CLI driver that builds a spec and calls coh_run_cell().
 *
 *   Ordering naming convention (matches data-dependency literature, "X
 *   After Y" means Y happened first):
 *
 *     RAR   first op = R, second op = R
 *     RAW   first op = W, second op = R   (the "R after W" pattern)
 *     WAR   first op = R, second op = W   (the "W after R" pattern)
 *     WAW   first op = W, second op = W
 *
 *   Direction picks which side runs the FIRST op:
 *     COH_DIR_A — host first, device second
 *     COH_DIR_B — device first, host second
 */

#ifndef __COH_TEST_H__
#define __COH_TEST_H__

#include <stdint.h>
#include <stdio.h>
#include "device/traffic_generator.h"
#include "platform/plat_perf.h"

/* --- Axes ---------------------------------------------------------------- */

typedef enum { COH_RAR, COH_RAW, COH_WAR, COH_WAW } coh_ordering_t;
typedef enum { COH_DIR_A, COH_DIR_B }              coh_direction_t;
typedef enum { COH_HOST_CACHEABLE, COH_HOST_NC }   coh_host_var_t;
typedef enum {
    COH_DEV_RD_NC,        /* RdCurr   */
    COH_DEV_RD_SHARED,    /* RdShared */
    COH_DEV_RD_OWNED,     /* RdOwn    */
    COH_DEV_WR_NC,        /* WOWrInvF */
    COH_DEV_WR_OWNED,     /* RdOwnNoData */
    COH_DEV_WR_NC_PUSH,   /* ItoMWr */
} coh_dev_var_t;
typedef enum { COH_ORIGIN_HOST, COH_ORIGIN_HDM }   coh_origin_t;

/* --- Spec + result ------------------------------------------------------- */

typedef struct {
    coh_ordering_t  ordering;
    coh_direction_t direction;
    coh_host_var_t  host_var;
    coh_dev_var_t   dev_var;
    coh_origin_t    origin;
    int             pin_cpu;     /* sched_setaffinity target; -1 = no pin   */
    int             hdm_node;    /* -1 = auto-discover via hdm_discover()   */
    int             inter_op_delay_us; /* usleep between op1 and op2; 0 = none */
    /* Distinct values used to disambiguate readback outcomes.              */
    uint64_t        host_store_pattern;   /* used if host op is a store     */
    uint64_t        device_store_pattern; /* used if device op is a write   */
} coh_cell_spec_t;

/* --- Scratch buffer ----------------------------------------------------- */

/* Opaque per-test allocation. Used to be private to coh_run_cell(), now
 * hoisted so a single allocation can be reused across repeats and so the
 * caller can read out the PA range (e.g. to set the CLST filter window
 * before the cell starts). */
typedef struct coh_buf coh_buf_t;

#define COH_LINE_SIZE   64u                     /* x86 cacheline           */
#define COH_PAGE_SIZE   4096u                   /* host page; also alloc unit */
#define COH_BUF_MIN     COH_LINE_SIZE           /* smallest test window: 1 line */
#define COH_BUF_MAX     COH_PAGE_SIZE           /* largest:  1 page (64 lines) */

/* Allocate the per-cell scratch buffer for the given origin.
 *   @buf_size  test window size in bytes. Must be in [COH_BUF_MIN, COH_BUF_MAX]
 *              and a multiple of COH_LINE_SIZE. The OS-level allocation is
 *              always one full page (4 KiB, page-aligned) so the PA range
 *              never crosses a page boundary, but only the first @buf_size
 *              bytes are written by the test and reported via coh_buf_size().
 *   @hdm_node  for HDM origin, a CPU-less HDM NUMA node id (or pass -1 and
 *              use hdm_discover() upfront). Ignored when origin=HOST.
 *   @numa_node for HOST origin, -1 = no NUMA bind (kernel may migrate the
 *              page under AutoNUMA / THP collapse — coh_run_cell's PA-drift
 *              check will catch and fail any such migration); >= 0 = mbind
 *              the page to that node strictly (MPOL_BIND |
 *              MPOL_MF_MOVE | MPOL_MF_STRICT), which is the only reliable
 *              way to keep PA stable on hosts with kernel.numa_balancing=1.
 *              Ignored when origin=HDM (HDM lives on a CPU-less node and
 *              is immune to AutoNUMA migration).
 *   @h         tgen handle, required for HDM origin so coh_alloc can issue
 *              "Flush single DCOH cache line" extended ops to evict any
 *              stale DCOH device-cache state from a previous cell (the same
 *              HDM PFN gets recycled across cells; per IP UG §2.2.2.2
 *              device-cache evictions don't emit D2H, so this cleanup is
 *              CLST-invisible). May be NULL for HOST origin — HOST PAs are
 *              fresh each cell, so DCOH never holds stale state for them.
 *              If NULL is passed for HDM origin, the device-cache flush is
 *              skipped (a warning is logged) but the alloc still succeeds.
 * Returns NULL on failure (bad size, alloc failure, virt_to_phys failure). */
coh_buf_t *coh_alloc(coh_origin_t origin, int hdm_node, size_t buf_size,
                     int numa_node, tgen_handle_t *h);
void       coh_free(coh_buf_t *b);

/* Base byte address (physical) of the buffer. The PA range
 *   [coh_buf_phys(b), coh_buf_phys(b) + coh_buf_size(b))
 * is the exact window that coh_run_cell() writes/reads, and is the right
 * (addr,size) pair to hand to the CLST monitor as a PA filter. */
uintptr_t  coh_buf_phys(const coh_buf_t *b);
void      *coh_buf_virt(const coh_buf_t *b);   /* base virtual address     */
size_t     coh_buf_size(const coh_buf_t *b);   /* the configured buf_size  */
int        coh_buf_hdm_node(const coh_buf_t *b); /* -1 for host origin     */

/* Emit CLFLUSH for every cacheline coh_run_cell() touched across
 * repeats 0..n_repeats-1 (one cacheline per repeat, at line_at(buf, r),
 * wrapping mod n_lines = coh_buf_size(b)/COH_LINE_SIZE), then mfence.
 * Used by coh_runner's dealloc phase to deterministically drop the
 * device's DCOH copy: x86 CLFLUSH propagates through CHA as a H2D
 * SnpInv, so every line DCOH had cached generates exactly one counted
 * snoop on the CLST. After this returns, the device cache for those
 * lines is empty.
 *
 * @gap_us  microseconds to sleep BETWEEN each CLFLUSH (not before the
 *          first, not after the last). 0 = old tight burst. Spacing
 *          matters: empirically the FPGA / IP coalesces back-to-back
 *          SnpInvs on adjacent 64 B cachelines into a 128 B sector
 *          (half the expected CLST beats land). Spacing them out by
 *          even a few hundred microseconds lets every CLFLUSH produce
 *          its own CLST beat. */
void       coh_buf_clflush_touched(coh_buf_t *b, int n_repeats,
                                   int flush_gap_us);

/* Dealloc-phase verification readback. Reads the first 8 bytes of every
 * cacheline coh_run_cell() touched (lines 0..min(n_repeats, n_lines)-1)
 * with host_load_cacheable, summing per-line TSC latencies into
 * @out_total_ns and copying observed values into @out_values (must be
 * at least min(n_repeats, n_lines) elements; pass NULL to discard).
 *
 * Intended call sequence in coh_runner's dealloc phase:
 *   1. coh_buf_clflush_touched(buf, repeats, gap)  — invalidate everywhere
 *   2. usleep(dealloc_settle_ms)                   — let snoops settle
 *   3. coh_buf_readback_touched(buf, repeats, ...) — pull each line back
 *                                                    from main memory
 *   4. coh_free(buf)
 *
 * After step 1 every touched line is in I in every coherence agent, so
 * step 3 is guaranteed to miss all caches and hit main memory (or HDM
 * over CXL.mem). The observed values are what the test ultimately
 * "leaves behind" in storage. Returns the number of lines actually read. */
size_t     coh_buf_readback_touched(coh_buf_t *b, int n_repeats,
                                    uint64_t *out_values,
                                    uint64_t *out_total_ns);

typedef struct {
    /* Resource info */
    void           *virt_addr;
    uintptr_t       phys_addr;
    int             pinned_cpu;
    int             hdm_node_used;     /* meaningful only when origin=HDM   */

    /* Latency (TSC ticks AND nanoseconds; ns derived once at end) */
    uint64_t        host_op_ns;
    uint64_t        device_op_ns;       /* converted from device_op_cycles */
    uint32_t        device_op_cycles;   /* raw FPGA cycle counter           */
    uint64_t        cell_total_ns;

    /* What did the cell observe? */
    uint64_t        host_op_value;     /* loads: value seen by host; stores: 0 */
    tgen_status_t   tgen_status;
    host_perf_result_t perf;

    /* Per-step ordering for the report's "sequence" section */
    int             host_op_is_write;
    int             device_op_is_write;
    int             host_first;        /* 1 for dir A, 0 for dir B         */

    /* Status: 0 = OK; -1 = setup error; -2 = tgen error/hang; -3 = HDM mismatch */
    int             status;
    const char     *status_text;
} coh_cell_result_t;

/* --- Stringifiers (used by the per-cell report) ------------------------- */

const char *coh_ordering_str (coh_ordering_t);
const char *coh_direction_str(coh_direction_t);
const char *coh_host_var_str (coh_host_var_t);
const char *coh_dev_var_str  (coh_dev_var_t);
const char *coh_origin_str   (coh_origin_t);

/* Whether the second op of an ordering is a write (i.e. the device op
 * variant must be a write hint). True for RAW (R-after-W: 2nd is R, so
 * 1st is W — wait, see ordering naming above). Use the explicit helpers. */
int  coh_first_op_is_write (coh_ordering_t);
int  coh_second_op_is_write(coh_ordering_t);

/* "WAW.A.Hc.WR_OWNED.host" canonical cell name. Writes into @buf and
 * returns @buf. */
char *coh_cell_name(const coh_cell_spec_t *spec, char *buf, size_t bufsz);

/* --- Core driver -------------------------------------------------------- */

/* Run one cell on a pre-allocated scratch buffer.
 *
 * @h           opened via tgen_open()
 * @spec        ordering / direction / host_var / dev_var / origin / patterns
 * @buf         from coh_alloc()
 * @line_index  cacheline within the buffer; the runner uses (line_index %
 *              n_lines) where n_lines = coh_buf_size(buf)/COH_LINE_SIZE.
 *              Callers (coh_runner) pass the repeat index directly, so
 *              successive repeats land on adjacent cachelines and wrap
 *              when buf_size is small. With buf_size = 64 B (1 line) all
 *              repeats hit the same line; with 4 KiB they cycle through
 *              64 distinct lines packed into one page.
 *
 * Returns 0 on success; out->status carries finer-grained outcomes for
 * the report. */
int coh_run_cell(tgen_handle_t *h, const coh_cell_spec_t *spec,
                 coh_buf_t *buf, int line_index,
                 coh_cell_result_t *out);

/* Print the detailed per-cell report in the format §4.1 of the plan
 * specifies. @cmd_string is the literal argv'd command, included for
 * traceability. */
void coh_print_cell_report(FILE *fp, const coh_cell_spec_t *spec,
                           const coh_cell_result_t *res,
                           const char *cmd_string);

#endif /* __COH_TEST_H__ */
