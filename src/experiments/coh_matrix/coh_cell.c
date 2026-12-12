/**
 * File: src/experiments/coh_matrix/coh_cell.c
 * Author: Peichen Guo
 * Description: Implementation of coh_test.h. See header for design notes.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sched.h>
#include <sys/mman.h>
#include <numa.h>
#include <numaif.h>      /* mbind, MPOL_BIND, MPOL_MF_MOVE, MPOL_MF_STRICT  */
#include <immintrin.h>   /* _mm_clflush, _mm_mfence */

#include "experiments/coh_matrix/coh_cell.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "platform/plat_perf.h"
#include "device/hdm_discover.h"
#include "util.h"

/* ============================ Axis helpers ============================ */

const char *coh_ordering_str(coh_ordering_t o)
{
    switch (o) {
        case COH_RAR: return "RAR";
        case COH_RAW: return "RAW";
        case COH_WAR: return "WAR";
        case COH_WAW: return "WAW";
    }
    return "??";
}

const char *coh_direction_str(coh_direction_t d)
{
    return d == COH_DIR_A ? "A" : "B";
}

const char *coh_host_var_str(coh_host_var_t v)
{
    return v == COH_HOST_CACHEABLE ? "Hc" : "Hn";
}

const char *coh_dev_var_str(coh_dev_var_t v)
{
    switch (v) {
        case COH_DEV_RD_NC:     return "RD_NC";
        case COH_DEV_RD_SHARED: return "RD_SHARED";
        case COH_DEV_RD_OWNED:  return "RD_OWNED";
        case COH_DEV_WR_NC:     return "WR_NC";
        case COH_DEV_WR_OWNED:  return "WR_OWNED";
        case COH_DEV_WR_NC_PUSH:return "WR_NC_PUSH";
    }
    return "??";
}

const char *coh_origin_str(coh_origin_t o)
{
    return o == COH_ORIGIN_HOST ? "host" : "hdm";
}

int coh_first_op_is_write(coh_ordering_t o)
{
    /* "X After Y": Y is first. RAW (R-after-W) → first is W. */
    return (o == COH_RAW || o == COH_WAW);
}

int coh_second_op_is_write(coh_ordering_t o)
{
    return (o == COH_WAR || o == COH_WAW);
}

static int dev_var_is_write(coh_dev_var_t v)
{
    return v == COH_DEV_WR_NC || v == COH_DEV_WR_OWNED || v == COH_DEV_WR_NC_PUSH;
}

static uint8_t dev_var_to_hint4(coh_dev_var_t v)
{
    switch (v) {
        case COH_DEV_RD_NC:      return TGEN_HINT_RD_NC;
        case COH_DEV_RD_SHARED:  return TGEN_HINT_RD_SHARED;
        case COH_DEV_RD_OWNED:   return TGEN_HINT_RD_OWNED;
        case COH_DEV_WR_NC:      return TGEN_HINT_WR_NC;
        case COH_DEV_WR_OWNED:   return TGEN_HINT_WR_OWNED;
        case COH_DEV_WR_NC_PUSH: return TGEN_HINT_WR_NC_PUSH;
    }
    return 0;
}

char *coh_cell_name(const coh_cell_spec_t *s, char *buf, size_t n)
{
    snprintf(buf, n, "%s.%s.%s.%s.%s",
             coh_ordering_str(s->ordering),
             coh_direction_str(s->direction),
             coh_host_var_str(s->host_var),
             coh_dev_var_str(s->dev_var),
             coh_origin_str(s->origin));
    return buf;
}

/* ============================ Op execution ============================ */

/* Run the host's op according to spec. is_write picks store vs load. */
static void do_host_op(const coh_cell_spec_t *spec, int is_write,
                       volatile uint64_t *p, host_op_result_t *r)
{
    if (is_write) {
        uint64_t v = spec->host_store_pattern;
        if (spec->host_var == COH_HOST_CACHEABLE) host_store_cacheable(p, v, r);
        else                                      host_store_nc       (p, v, r);
    } else {
        if (spec->host_var == COH_HOST_CACHEABLE) host_load_cacheable (p, r);
        else                                      host_load_nc        (p, r);
    }
}

/* Run the device op. is_write should match the dev_var (caller guarantees
 * via the matrix spec validation in coh_run_cell). target_hdm is derived
 * from the buffer origin — must be 1 for HDM PAs per IP user guide
 * §2.2.2.4 (see doc/hdm_wedge_issue.md). */
static int do_device_op(tgen_handle_t *h, const coh_cell_spec_t *spec,
                        int is_write, uint64_t phys_addr,
                        tgen_status_t *out_status, uint32_t *out_cycles)
{
    uint8_t hint       = dev_var_to_hint4(spec->dev_var);
    int     target_hdm = (spec->origin == COH_ORIGIN_HDM) ? 1 : 0;
    /* For write tasks, chain a follow-up read so the FPGA cycle counter
     * spans the B-response AND a read at the same address. A bare write
     * returns B almost immediately (transport ack); the follow-up read
     * forces the write to commit before the timer stops, giving a
     * meaningful "write latency" measurement. RD_NC (RdCurr) keeps the
     * DCOH state from the write unchanged. */
    tgen_config_t cfg = {
        .address        = phys_addr,
        .pattern        = is_write ? spec->device_store_pattern : 0,
        .pattern_delta  = 0,
        .times          = 1,
        .stride         = 64,
        .cache_hint     = hint,
        .read_hint      = TGEN_HINT_RD_NC,
        .is_write       = is_write ? 1 : 0,
        .do_followup_rd = is_write ? 1 : 0,
        .target_hdm     = target_hdm,
    };
    return tgen_run_timed(h, &cfg, out_status, out_cycles);
}

/* ============================ Allocation ============================== */

struct coh_buf {
    void        *base;          /* always a 4 KiB page-aligned mapping     */
    size_t       buf_size;      /* configured test window (64..4096 B)     */
    size_t       n_lines;       /* buf_size / COH_LINE_SIZE                */
    int          is_numa_alloc;
    int          hdm_node;
    uintptr_t    phys_base;
};

coh_buf_t *coh_alloc(coh_origin_t origin, int hdm_node, size_t buf_size,
                     int numa_node, tgen_handle_t *h)
{
    /* Validate: must be in [LINE..PAGE] and a multiple of one cacheline.
     * Keeping the OS allocation to one page guarantees the entire test
     * window lives in a single 4 KiB physical page — the CLST PA filter
     * can then be set to exactly (phys_base, buf_size) with no aliasing. */
    if (buf_size < COH_BUF_MIN || buf_size > COH_BUF_MAX ||
        (buf_size % COH_LINE_SIZE) != 0) {
        fprintf(stderr,
                "[coh_test] coh_alloc: bad buf_size %zu — must be a multiple "
                "of %u in [%u, %u]\n",
                buf_size, COH_LINE_SIZE, COH_BUF_MIN, COH_BUF_MAX);
        return NULL;
    }

    coh_buf_t *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->buf_size = buf_size;
    b->n_lines  = buf_size / COH_LINE_SIZE;
    b->hdm_node = -1;

    if (origin == COH_ORIGIN_HOST) {
        /* Always allocate a full page so the test window cannot straddle a
         * page boundary regardless of the configured buf_size. */
        b->base = aligned_alloc(COH_PAGE_SIZE, COH_PAGE_SIZE);
        if (!b->base) { free(b); return NULL; }
        memset(b->base, 0, COH_PAGE_SIZE);
        /* PA-stability defenses are opt-in. Without them the kernel can
         * migrate our anonymous page mid-test — we observed the PA jumping
         * between repeats 5 and 6 of an 8-repeat sweep on a host with
         * kernel.numa_balancing=1. Two independent kernel mechanisms can
         * do this:
         *
         *   (a) AutoNUMA balancing — migrates pages toward the CPU touching
         *       them. Defeated by setting an MPOL_BIND policy on the VMA
         *       (AutoNUMA respects user-set policies). Requires the caller
         *       to pass @numa_node >= 0.
         *
         *   (b) khugepaged THP collapse — folds 4 KiB anon pages into 2 MiB
         *       hugepages, reassigning the PFN. Defeated by MADV_NOHUGEPAGE.
         *       Always applied (cheap, no down-side, even on hosts where THP
         *       is in 'madvise' mode).
         *
         * With @numa_node = -1 (default), the buffer is left free to migrate
         * — coh_run_cell's per-line PA-drift check (see below) will catch
         * and fail the cell if migration happens, so a silent under-count
         * isn't possible. With @numa_node >= 0 the caller takes an active
         * stance and the page stays put. */
        if (madvise(b->base, COH_PAGE_SIZE, MADV_NOHUGEPAGE) != 0) {
            DEBUG("[coh_test] madvise(NOHUGEPAGE) failed (continuing): %s\n",
                  strerror(errno));
        }
        if (numa_node >= 0 && numa_available() >= 0) {
            /* 1024-bit mask — plenty for any plausible NUMA topology. */
            unsigned long nodemask[16] = {0};
            if ((size_t)numa_node < sizeof(nodemask) * 8) {
                nodemask[numa_node / 64] |= (1UL << (numa_node % 64));
                if (mbind(b->base, COH_PAGE_SIZE, MPOL_BIND, nodemask,
                          sizeof(nodemask) * 8,
                          MPOL_MF_MOVE | MPOL_MF_STRICT) != 0) {
                    fprintf(stderr,
                            "[coh_test] mbind(node=%d) failed: %s — the "
                            "page is NOT pinned; coh_run_cell's PA-drift "
                            "check will catch any mid-test migration.\n",
                            numa_node, strerror(errno));
                }
            } else {
                fprintf(stderr,
                        "[coh_test] numa_node %d out of range, skipping "
                        "mbind\n", numa_node);
            }
        }
        if (mlock(b->base, COH_PAGE_SIZE) != 0) {
            /* mlock failure is non-fatal — pages still resident because
             * we just memset them — but warn. */
            DEBUG("[coh_test] mlock failed (continuing): %s\n", strerror(errno));
        }
        /* memset wrote every byte → every cacheline is now M in host
         * cache. That pollutes the cell's starting state (e.g. dev_op
         * RdOwn against host-M lands DCOH in M instead of E, and DIR_B
         * dev_op RdShared forces a host writeback before granting S).
         * CLFLUSH every line in the test window so memory holds zeros
         * and host cache is cleanly I before any cell starts. */
        char *p = (char *)b->base;
        for (size_t off = 0; off < buf_size; off += COH_LINE_SIZE)
            _mm_clflush(p + off);
        _mm_mfence();
        b->is_numa_alloc = 0;
    } else {
        /* numa_alloc_onnode rounds up to a page internally, so this is
         * also a 4 KiB-aligned, page-sized allocation. */
        b->base = hdm_alloc(COH_PAGE_SIZE, hdm_node);
        if (!b->base) { free(b); return NULL; }
        if (hdm_verify_page(b->base, hdm_node) != 0) {
            hdm_free(b->base, COH_PAGE_SIZE);
            free(b);
            return NULL;
        }
        b->is_numa_alloc = 1;
        b->hdm_node      = hdm_node;
    }

    b->phys_base = virt_to_phys(b->base);
    if (b->phys_base == 0) {
        if (b->is_numa_alloc) hdm_free(b->base, COH_PAGE_SIZE);
        else { munlock(b->base, COH_PAGE_SIZE); free(b->base); }
        free(b);
        return NULL;
    }

    /* HDM cell-to-cell isolation. Without this, the same HDM PFN can be
     * recycled across cells (numa_alloc_onnode hands the same page back
     * after numa_free), carrying DCOH device-cache state — and on Hc/
     * RD_OWNED-style cells that state can mask the new cell's RdOwn so the
     * dealloc CLFLUSH sees no directory bit and elides the SnpInv, giving
     * dealloc=0 in the CSV. Three steps, in order:
     *   1. Per-line "Flush single DCOH cache line" (target_hdm=1). Evicts
     *      any stale line; Modified lines are written back to HDM-DRAM (per
     *      IP UG §2.2.2.2 device-cache evictions emit no D2H, so this
     *      generates no CLST traffic and is safe to do before monitors
     *      start).
     *   2. memset(0) — overwrites HDM-DRAM with zeros via CXL.mem now that
     *      DCOH is empty (so no coherence races against cached lines, which
     *      this CXL 1.1/2.0 IP cannot back-invalidate).
     *   3. Per-line CLFLUSH(VA) + mfence — invalidates whatever the memset
     *      just allocated into host LLC.
     * The tgen handle is required for step 1; if the caller passed NULL we
     * fall back to step 2+3 only. */
    if (origin == COH_ORIGIN_HDM) {
        if (h) {
            for (size_t off = 0; off < buf_size; off += COH_LINE_SIZE) {
                uint64_t pa = (uint64_t)b->phys_base + off;
                tgen_status_t st = TGEN_STATUS_INVALID;
                if (tgen_ext_flush_line(h, pa, /*target_hdm*/ 1, &st) != 0 ||
                    st != TGEN_STATUS_SUCCESS) {
                    fprintf(stderr,
                            "[coh_test] coh_alloc: tgen_ext_flush_line"
                            "(0x%016lx, hdm) failed (status=0x%x); "
                            "skipping rest of DCOH cleanup\n",
                            (unsigned long)pa, (unsigned)st);
                    break;
                }
            }
        } else {
            fprintf(stderr,
                    "[coh_test] coh_alloc: HDM origin without tgen handle "
                    "— DCOH device-cache cleanup skipped, prior cell state "
                    "may leak into this run\n");
        }
        memset(b->base, 0, COH_PAGE_SIZE);
        char *p = (char *)b->base;
        for (size_t off = 0; off < buf_size; off += COH_LINE_SIZE)
            _mm_clflush(p + off);
        _mm_mfence();
    }

    return b;
}

void coh_free(coh_buf_t *b)
{
    if (!b) return;
    if (b->base) {
        if (b->is_numa_alloc) hdm_free(b->base, COH_PAGE_SIZE);
        else { munlock(b->base, COH_PAGE_SIZE); free(b->base); }
    }
    free(b);
}

uintptr_t coh_buf_phys(const coh_buf_t *b)     { return b ? b->phys_base : 0; }
void     *coh_buf_virt(const coh_buf_t *b)     { return b ? b->base      : NULL; }
size_t    coh_buf_size(const coh_buf_t *b)     { return b ? b->buf_size  : 0; }
int       coh_buf_hdm_node(const coh_buf_t *b) { return b ? b->hdm_node  : -1; }

void coh_buf_clflush_touched(coh_buf_t *b, int n_repeats,
                              int flush_gap_us)
{
    if (!b || !b->base || n_repeats <= 0) return;
    /* Cap at n_lines: with cacheline-stride wrap, the set of distinct
     * lines DCOH could have cached is exactly min(n_repeats, n_lines). */
    size_t n = (size_t)n_repeats;
    if (n > b->n_lines) n = b->n_lines;
    for (size_t r = 0; r < n; r++) {
        char *line = (char *)b->base + r * COH_LINE_SIZE;
        _mm_clflush(line);
        if (flush_gap_us > 0) {
            _mm_mfence();
            usleep((useconds_t)flush_gap_us);
        }
    }
    _mm_mfence();
}

size_t coh_buf_readback_touched(coh_buf_t *b, int n_repeats,
                                uint64_t *out_values,
                                uint64_t *out_total_ns)
{
    if (out_total_ns) *out_total_ns = 0;
    if (!b || !b->base || n_repeats <= 0) return 0;
    size_t n = (size_t)n_repeats;
    if (n > b->n_lines) n = b->n_lines;
    uint64_t total_ticks = 0;
    for (size_t r = 0; r < n; r++) {
        volatile uint64_t *p =
            (volatile uint64_t *)((char *)b->base + r * COH_LINE_SIZE);
        host_op_result_t rb = {0};
        host_load_cacheable(p, &rb);
        total_ticks += rb.latency_ticks;
        if (out_values) out_values[r] = rb.value_observed;
    }
    if (out_total_ns) *out_total_ns = host_tsc_to_ns(total_ticks);
    return n;
}

/* Pick the operating cacheline within the buffer. Wraps modulo n_lines
 * so the caller can pass an unbounded repeat counter. Negative falls
 * back to PID-modulo for standalone callers (the smoke tgen_test). */
static void *line_at(coh_buf_t *b, int line_index)
{
    size_t idx;
    if (line_index >= 0) idx = ((size_t)line_index) % b->n_lines;
    else                  idx = ((size_t)getpid())    % b->n_lines;
    return (char *)b->base + idx * COH_LINE_SIZE;
}

/* ============================ Pin ===================================== */

static int pin_cpu(int cpu)
{
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof(s), &s) != 0) {
        fprintf(stderr, "[coh_test] sched_setaffinity(cpu=%d) failed: %s\n",
                cpu, strerror(errno));
        return -1;
    }
    return 0;
}

/* ============================ Main driver ============================= */

int coh_run_cell(tgen_handle_t *h, const coh_cell_spec_t *spec,
                 coh_buf_t *buf, int line_index,
                 coh_cell_result_t *out)
{
    memset(out, 0, sizeof(*out));
    out->status      = -1;
    out->status_text = "init";

    if (!buf) {
        out->status_text = "coh_run_cell: buf is NULL";
        return -1;
    }

    /* Validate that the dev_var's R/W matches what the ordering+direction
     * implies for the device side. */
    int dev_is_write = dev_var_is_write(spec->dev_var);
    int dir_a = (spec->direction == COH_DIR_A);
    int first_w = coh_first_op_is_write(spec->ordering);
    int second_w = coh_second_op_is_write(spec->ordering);
    /* Direction A: host runs first op, device runs second op.
     * Direction B: device runs first op, host runs second op. */
    int host_is_write   = dir_a ? first_w : second_w;
    int device_is_write_expected = dir_a ? second_w : first_w;
    if (dev_is_write != device_is_write_expected) {
        out->status      = -1;
        out->status_text = "spec mismatch: dev_var R/W does not match ordering+direction";
        return -1;
    }
    out->host_op_is_write   = host_is_write;
    out->device_op_is_write = dev_is_write;
    out->host_first         = dir_a;

    /* Pin (best-effort). */
    if (spec->pin_cpu >= 0) {
        if (pin_cpu(spec->pin_cpu) == 0) out->pinned_cpu = spec->pin_cpu;
        else                              out->pinned_cpu = -1;
    }

    out->hdm_node_used = (spec->origin == COH_ORIGIN_HDM)
                          ? coh_buf_hdm_node(buf) : -1;

    volatile uint64_t *line = (volatile uint64_t *)line_at(buf, line_index);
    out->virt_addr = (void *)line;
    out->phys_addr = virt_to_phys((void *)line);
    if (out->phys_addr == 0) {
        out->status_text = "virt_to_phys failed (need root?)";
        return -1;
    }

    /* PA-stability diagnostic: the buffer's PA must NOT have drifted from
     * what coh_alloc captured. AutoNUMA balancing / THP collapse / memory
     * compaction can silently re-PFN an mlock'd anonymous page, which
     * leaves the CLST filter pointed at a stale PA and the dealloc
     * CLFLUSHes targeting a page DCOH never cached. We only WARN here
     * (and let the dev_op run at the new PA via the up-to-date phys_addr
     * we just resolved): the goal is to flag the migration in the runner
     * log so post-mortems are easy, not to abort the cell — that would
     * make the unbound default unusable. Pass --pin-numa / --numa-node N
     * to coh_runner if you want migration to be impossible. */
    uintptr_t expected_line_pa =
        coh_buf_phys(buf) + (uintptr_t)((char *)line - (char *)buf->base);
    if ((uintptr_t)out->phys_addr != expected_line_pa) {
        fprintf(stderr,
                "[coh_test] PA DRIFT at line_index=%d: expected 0x%016lx "
                "(base 0x%016lx + offset 0x%lx), got 0x%016lx. "
                "Buffer migrated mid-test (AutoNUMA / THP collapse / "
                "compaction). Continuing at new PA; pass --pin-numa or "
                "--numa-node N to coh_runner to make this impossible.\n",
                line_index,
                (unsigned long)expected_line_pa,
                (unsigned long)coh_buf_phys(buf),
                (unsigned long)((char *)line - (char *)buf->base),
                (unsigned long)out->phys_addr);
    }

    /* Open perf group; non-fatal if it fails. */
    host_perf_t *pf = NULL;
    if (host_perf_open(&pf) != 0) pf = NULL;

    /* Bracket. tsc_begin/end give us cell_total. host_op + device_op are
     * each separately TSC-bracketed inside their primitives (host_ops) or
     * around the tgen_run call (us). */
    host_op_result_t h_res = {0};
    tgen_status_t    tg_st = TGEN_STATUS_INVALID;
    uint32_t         dev_cycles = 0;
    int              dev_rc;

    if (pf) { host_perf_reset(pf); host_perf_enable(pf); }
    uint64_t cell_t0 = host_tsc_begin();

    if (dir_a) {
        /* host op first */
        do_host_op(spec, host_is_write, line, &h_res);
        if (spec->inter_op_delay_us > 0)
            usleep((useconds_t)spec->inter_op_delay_us);
        dev_rc = do_device_op(h, spec, dev_is_write,
                              (uint64_t)out->phys_addr, &tg_st, &dev_cycles);
    } else {
        /* device op first */
        dev_rc = do_device_op(h, spec, dev_is_write,
                              (uint64_t)out->phys_addr, &tg_st, &dev_cycles);
        if (spec->inter_op_delay_us > 0)
            usleep((useconds_t)spec->inter_op_delay_us);
        do_host_op(spec, host_is_write, line, &h_res);
    }

    uint64_t cell_ticks = host_tsc_end(cell_t0);
    if (pf) { host_perf_disable(pf); host_perf_read(pf, &out->perf); host_perf_close(pf); }

    /* Convert times to ns. device_op_ns comes from the FPGA-side cycle
     * counter (TGEN_LAST_TASK_DONE[63:32]) — much tighter than wrapping the
     * full CSR poll loop in host TSC, which would include MMIO read latency
     * and the polling cadence rather than the actual D2H request time.
     * Readback is no longer per-repeat — coh_runner does it once in the
     * dealloc phase via coh_buf_readback_touched(). */
    out->host_op_ns       = host_tsc_to_ns(h_res.latency_ticks);
    out->device_op_cycles = dev_cycles;
    out->device_op_ns     = tgen_cycles_to_ns(dev_cycles);
    out->cell_total_ns    = host_tsc_to_ns(cell_ticks);

    out->host_op_value   = h_res.value_observed;
    out->tgen_status     = tg_st;

    if (dev_rc != 0) {
        out->status      = -2;
        out->status_text = tgen_status_str(tg_st);
    } else {
        out->status      = 0;
        out->status_text = "OK";
    }

    /* Buffer is owned by the caller; do NOT free it here. */
    return out->status == 0 ? 0 : -1;
}

/* ============================ Report ================================== */

void coh_print_cell_report(FILE *fp, const coh_cell_spec_t *spec,
                           const coh_cell_result_t *res, const char *cmd)
{
    if (!fp) fp = stdout;
    char name[64];
    coh_cell_name(spec, name, sizeof(name));

    fprintf(fp, "========== cell %s ==========\n", name);
    if (cmd) fprintf(fp, "Command   : %s\n", cmd);
    fprintf(fp, "Address   : virt %p  →  phys 0x%016lx  (origin=%s",
            res->virt_addr, (unsigned long)res->phys_addr,
            coh_origin_str(spec->origin));
    if (spec->origin == COH_ORIGIN_HDM)
        fprintf(fp, ", node %d", res->hdm_node_used);
    fprintf(fp, ")\n");

    fprintf(fp, "CPU       : pinned to cpu %d  (TSC ticks/ns = %.4f)\n",
            res->pinned_cpu, host_timer_tsc_per_ns());

    /* Sequence section: print the two steps in the order they ran. */
    fprintf(fp, "Sequence  :\n");
    const char *host_label =
        res->host_op_is_write
          ? (spec->host_var == COH_HOST_CACHEABLE
                ? "host store(cacheable)" : "host store(MOVNTI/NC)")
          : (spec->host_var == COH_HOST_CACHEABLE
                ? "host load(cacheable)"  : "host load(clflush/NC)");
    char dev_label[64];
    snprintf(dev_label, sizeof(dev_label), "device tgen_run_%s(%s)",
             res->device_op_is_write ? "write" : "read",
             coh_dev_var_str(spec->dev_var));

    if (res->host_first) {
        fprintf(fp, "  step 1   : %-32s     [t=%8lu ns]\n",
                host_label, res->host_op_ns);
        fprintf(fp, "  step 2   : %-32s     [t=%8lu ns]\n",
                dev_label,  res->device_op_ns);
    } else {
        fprintf(fp, "  step 1   : %-32s     [t=%8lu ns]\n",
                dev_label,  res->device_op_ns);
        fprintf(fp, "  step 2   : %-32s     [t=%8lu ns]\n",
                host_label, res->host_op_ns);
    }
    fprintf(fp, "  cell total                                          "
                "[t=%8lu ns]\n", res->cell_total_ns);

    fprintf(fp, "Host PMU bracket:\n");
    fprintf(fp, "  L1d  rd  access=%lu  miss=%lu     wr access=%lu  miss=%lu\n",
            res->perf.l1d_rd_acc, res->perf.l1d_rd_miss,
            res->perf.l1d_wr_acc, res->perf.l1d_wr_miss);
    fprintf(fp, "  LL   rd  access=%lu  miss=%lu     wr access=%lu  miss=%lu\n",
            res->perf.ll_rd_acc, res->perf.ll_rd_miss,
            res->perf.ll_wr_acc, res->perf.ll_wr_miss);
    fprintf(fp, "  NODE rd  access=%lu  miss=%lu\n",
            res->perf.node_rd_acc, res->perf.node_rd_miss);

    fprintf(fp, "Tgen status: %s\n", tgen_status_str(res->tgen_status));
    fprintf(fp, "Status    : %s   (%s)\n",
            res->status == 0 ? "OK" : "ERROR",
            res->status_text ? res->status_text : "");

    /* Machine-readable result line at the very end — coh_matrix.py greps
     * for this. Don't change the format without updating the parser.
     * Readback is gone from the per-repeat record (moved to the dealloc
     * phase in coh_runner). */
    fprintf(fp, "RESULT cell=%s phys=0x%016lx host_op_ns=%lu dev_op_ns=%lu "
                "dev_op_cycles=%u cell_total_ns=%lu tgen=%s rc=%s\n",
            name, (unsigned long)res->phys_addr,
            res->host_op_ns, res->device_op_ns,
            (unsigned)res->device_op_cycles,
            res->cell_total_ns,
            tgen_status_str(res->tgen_status),
            res->status == 0 ? "PASS" : "FAIL");
    fflush(fp);
}
