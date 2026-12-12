/**
 * File: src/experiments/coh_matrix/coh_runner.c
 * Author: Peichen Guo
 * Description:
 *   Runs ONE matrix cell end-to-end in a single process so the test
 *   buffer's PA, the CLST monitor's filter, the CHA PMU sampler, and
 *   the FPGA driver all live together.
 *
 *   Pipeline:
 *     parse cell + flags
 *     coh_alloc(buf_size)               -> 64..4096 B buffer with known PA
 *     clst_mon_start(filter=buf range)  -> background poll thread
 *     plat_cha_sampler_start()                   -> background sampler thread
 *     sleep trigger-delay
 *     for r in 0..repeats-1:
 *       coh_run_cell(buf, page_index=r) -> one host+device step pair
 *       snapshot clst snoop count       -> per-repeat delta
 *       sleep repeat-gap
 *     stop monitors
 *     emit RESULT lines + CHA totals + CLST totals + SUMMARY
 *
 *   Output format is documented inline below the print_report() function;
 *   python/coh_matrix.py parses RESULT, CHA, CLST, and SUMMARY lines.
 *
 *   Replaces the previous "python/traffic_monitor.py wraps tgen_test"
 *   architecture (which couldn't tell clst_monitor the PA in advance
 *   because the PA lived in the tgen_test subprocess).
 */

#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "platform/plat_pmon_sampler.h"
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "util.h"

/* Pattern constants — kept here (rather than in coh_test.h) so the
 * runner is the single place that defines the on-disk RESULT format
 * and what gets written where. */
#define COHR_PATTERN_HOST    0xCCCCCCCCCCCCCCCCULL
#define COHR_PATTERN_DEVICE  0xBBBBBBBBBBBBBBBBULL

/* ============================ Config ============================ */

typedef struct {
    const char *bdf;
    /* Cell axes — parsed from --cell or set individually. */
    coh_ordering_t  ordering;
    coh_direction_t direction;
    coh_host_var_t  host_var;
    coh_dev_var_t   dev_var;
    coh_origin_t    origin;

    int    repeats;
    int    pin_cpu;
    int    hdm_node;
    int    repeat_gap_ms;
    int    trigger_delay_ms;
    int    no_clst_filter;
    int    cha_interval_ms;
    int    cha_core0;
    int    cha_core1;
    int    dealloc_settle_ms;
    int    dealloc_flush_gap_us;
    int    inter_op_delay_us;
    size_t buf_size;            /* test window in bytes; [64, 4096], 64-aligned */
    int    numa_node;           /* HOST-origin buffer NUMA bind: -1 = no bind  */

    const char *clst_beat_log_test_path;
    const char *clst_beat_log_dealloc_path;
    const char *cha_row_log_path;

    int         trace;                  /* enable HDM+TGEN unified-trace polling */
    const char *unified_trace_log_path; /* merged trace CSV path; NULL = off     */
    uint64_t    hdm_filter_addr;        /* HDM filter window start (DEVICE-OFFSET) */
    uint32_t    hdm_filter_lines;       /* HDM filter window length in lines; 0=off */
} cohr_cfg_t;

typedef struct {
    coh_cell_result_t cell;
    uint64_t          clst_h2d;   /* per-repeat delta */
} cohr_repeat_t;

/* ============================ Helpers ============================ */

static int parse_cell(const char *name, cohr_cfg_t *c)
{
    /* "ORD.DIR.HOSTVAR.DEVVAR.ORIGIN" */
    char buf[64];
    if (strlen(name) >= sizeof(buf)) return -1;
    strcpy(buf, name);

    char *tok[5] = {0}; int n = 0;
    char *save = NULL;
    for (char *p = strtok_r(buf, ".", &save); p && n < 5;
         p = strtok_r(NULL, ".", &save)) tok[n++] = p;
    if (n != 5) return -1;

    if      (!strcasecmp(tok[0], "RAR")) c->ordering = COH_RAR;
    else if (!strcasecmp(tok[0], "RAW")) c->ordering = COH_RAW;
    else if (!strcasecmp(tok[0], "WAR")) c->ordering = COH_WAR;
    else if (!strcasecmp(tok[0], "WAW")) c->ordering = COH_WAW;
    else return -1;

    if      (!strcasecmp(tok[1], "A")) c->direction = COH_DIR_A;
    else if (!strcasecmp(tok[1], "B")) c->direction = COH_DIR_B;
    else return -1;

    if      (!strcasecmp(tok[2], "Hc")) c->host_var = COH_HOST_CACHEABLE;
    else if (!strcasecmp(tok[2], "Hn")) c->host_var = COH_HOST_NC;
    else return -1;

    if      (!strcasecmp(tok[3], "RD_NC"))      c->dev_var = COH_DEV_RD_NC;
    else if (!strcasecmp(tok[3], "RD_SHARED"))  c->dev_var = COH_DEV_RD_SHARED;
    else if (!strcasecmp(tok[3], "RD_OWNED"))   c->dev_var = COH_DEV_RD_OWNED;
    else if (!strcasecmp(tok[3], "WR_NC"))      c->dev_var = COH_DEV_WR_NC;
    else if (!strcasecmp(tok[3], "WR_OWNED"))   c->dev_var = COH_DEV_WR_OWNED;
    else if (!strcasecmp(tok[3], "WR_NC_PUSH")) c->dev_var = COH_DEV_WR_NC_PUSH;
    else return -1;

    if      (!strcasecmp(tok[4], "host")) c->origin = COH_ORIGIN_HOST;
    else if (!strcasecmp(tok[4], "hdm"))  c->origin = COH_ORIGIN_HDM;
    else return -1;
    return 0;
}

static void usage(const char *prog)
{
    printf("Usage: %s <bdf> --cell <ORD.DIR.HV.DV.ORIG> [options]\n", prog);
    printf("\n");
    printf("Required:\n");
    printf("  <bdf>                         FPGA PF1 BDF, e.g. 0000:bd:00.1\n");
    printf("  --cell <name>                 e.g. RAR.A.Hc.RD_SHARED.host\n");
    printf("\n");
    printf("Optional:\n");
    printf("  --repeats N                   (default 4)\n");
    printf("  --repeat-gap-ms N             (default 1000)\n");
    printf("  --trigger-delay-ms N          delay between monitors start and first repeat (default 1500)\n");
    printf("  --pin-cpu N                   (default 1)\n");
    printf("  --hdm-node N                  (default: auto-discover when origin=hdm)\n");
    printf("  --no-clst-filter              disable CLST PA filter (default: filter = buf range)\n");
    printf("  --cha-interval-ms N           (default 500)\n");
    printf("  --cha-core-0 N --cha-core-1 N (defaults 0, 32; -1 to skip socket 1)\n");
    printf("  --dealloc-settle-ms N         settle window after coh_free for dealloc monitor (default 1000)\n");
    printf("  --dealloc-flush-gap-us N      usleep between cleanup CLFLUSHes in dealloc (default 1000; 0 = tight burst)\n");
    printf("  --inter-op-delay-us N         usleep between op1 and op2 within each repeat (default 100000)\n");
    printf("  --buf-size BYTES              scratch-buffer test window (64..4096, 64-aligned; default 4096)\n");
    printf("  --buf-lines N                 alias for --buf-size (N * 64 B; 1..64)\n");
    printf("  --pin-numa                    mbind host-origin buffer to a NUMA node (default 0 — already on)\n");
    printf("  --numa-node N                 NUMA node for the host-origin buffer mbind. Default 0; -1 disables binding.\n");
    printf("  --clst-beat-log-test <path>   per-cell beat log for test phase (default: none)\n");
    printf("  --clst-beat-log-dealloc <p>   per-cell beat log for dealloc phase (default: none)\n");
    printf("  --cha-row-log <path>          per-interval CHA row log (default: none)\n");
    printf("  --trace                       capture the HDM+TGEN unified event trace (default off)\n");
    printf("  --unified-trace-log <path>    write the merged per-cell event trace CSV (implies --trace; log/ only)\n");
    printf("  --hdm-filter-addr <byte>      HDM trace filter window start — DEVICE-OFFSET addr, NOT the PA\n");
    printf("  --hdm-filter-lines N          HDM trace filter window length in lines (0=off; implies --trace)\n");
}

/* ============================ Reporting ============================ */

/* RESULT line emitted once per repeat — parsed by python/coh_matrix.py.
 * Stable field set:
 *   RESULT cell=<name> repeat=<r> page=<n> phys=0x... host_op_ns=...
 *          dev_op_ns=... dev_op_cycles=... cell_total_ns=...
 *          tgen=success|... rc=PASS|FAIL clst_h2d=...
 *
 * Readback is no longer per-repeat — once all repeats are done and the
 * dealloc CLFLUSH + settle have run, coh_runner emits a single
 * DEALLOC_READBACK line summarising the verification reads.
 *
 * Followed by a SUMMARY line for the whole cell:
 *   SUMMARY cell=<name> repeats=<N> pass=<P> fail=<F> clst_h2d_total=...
 */
static void print_repeat_result(FILE *fp, const char *cell_name,
                                int repeat_idx, int page_index,
                                const coh_cell_result_t *r,
                                uint64_t clst_h2d_delta)
{
    fprintf(fp,
        "RESULT cell=%s repeat=%d page=%d phys=0x%016lx "
        "host_op_ns=%lu dev_op_ns=%lu dev_op_cycles=%u "
        "cell_total_ns=%lu tgen=%s rc=%s clst_h2d=%lu\n",
        cell_name, repeat_idx, page_index,
        (unsigned long)r->phys_addr,
        (unsigned long)r->host_op_ns,
        (unsigned long)r->device_op_ns,
        (unsigned)     r->device_op_cycles,
        (unsigned long)r->cell_total_ns,
        tgen_status_str(r->tgen_status),
        r->status == 0 ? "PASS" : "FAIL",
        (unsigned long)clst_h2d_delta);
    fflush(fp);
}

/* ============================ Main ============================ */

static volatile sig_atomic_t g_stop = 0;
static void on_sigint(int s) { (void)s; g_stop = 1; }

int main(int argc, char *argv[])
{
    if (argc < 2) { usage(argv[0]); return 1; }
    const char *bdf = argv[1];

    cohr_cfg_t cfg = {
        .bdf              = bdf,
        .ordering         = COH_WAW,
        .direction        = COH_DIR_B,
        .host_var         = COH_HOST_CACHEABLE,
        .dev_var          = COH_DEV_WR_OWNED,
        .origin           = COH_ORIGIN_HOST,
        .repeats          = 4,
        .pin_cpu          = 1,
        .hdm_node         = -1,
        .repeat_gap_ms    = 1000,
        .trigger_delay_ms = 1500,
        .no_clst_filter   = 0,
        .cha_interval_ms  = 500,
        .cha_core0        = 0,
        .cha_core1        = 32,
        .dealloc_settle_ms = 1000,
        .dealloc_flush_gap_us = 1000,
        .inter_op_delay_us = 100000,
        .buf_size          = COH_BUF_MAX,
        .numa_node         = 0,             /* bind to node 0 by default; */
                                            /* pass --numa-node -1 to disable */
    };
    int cell_set = 0;

    /* Shift past bdf so getopt sees the rest. */
    char **argv2 = argv + 1;
    char *saved  = argv[0];
    argv2[0] = saved;
    int argc2 = argc - 1;

    enum { O_CELL = 1000, O_REPEATS, O_REPEAT_GAP, O_TRIG_DELAY,
           O_PIN_CPU, O_HDM_NODE, O_NO_FILT,
           O_CHA_INT, O_CHA_C0, O_CHA_C1,
           O_CLST_LOG_TEST, O_CLST_LOG_DEALLOC, O_CHA_LOG,
           O_DEALLOC_SETTLE, O_DEALLOC_FLUSH_GAP, O_INTER_OP_DELAY,
           O_BUF_SIZE, O_BUF_LINES, O_PIN_NUMA, O_NUMA_NODE,
           O_TRACE, O_UNIFIED_TRACE, O_HDM_FILT_ADDR, O_HDM_FILT_LINES };
    static struct option opts[] = {
        {"cell",                 required_argument, 0, O_CELL},
        {"repeats",              required_argument, 0, O_REPEATS},
        {"repeat-gap-ms",        required_argument, 0, O_REPEAT_GAP},
        {"trigger-delay-ms",     required_argument, 0, O_TRIG_DELAY},
        {"pin-cpu",              required_argument, 0, O_PIN_CPU},
        {"hdm-node",             required_argument, 0, O_HDM_NODE},
        {"no-clst-filter",       no_argument,       0, O_NO_FILT},
        {"no_clst_filter",       no_argument,       0, O_NO_FILT},
        {"cha-interval-ms",      required_argument, 0, O_CHA_INT},
        {"cha-core-0",           required_argument, 0, O_CHA_C0},
        {"cha-core-1",           required_argument, 0, O_CHA_C1},
        {"dealloc-settle-ms",    required_argument, 0, O_DEALLOC_SETTLE},
        {"dealloc-flush-gap-us", required_argument, 0, O_DEALLOC_FLUSH_GAP},
        {"inter-op-delay-us",    required_argument, 0, O_INTER_OP_DELAY},
        {"buf-size",             required_argument, 0, O_BUF_SIZE},
        {"buf-lines",            required_argument, 0, O_BUF_LINES},
        {"pin-numa",             no_argument,       0, O_PIN_NUMA},
        {"numa-node",            required_argument, 0, O_NUMA_NODE},
        {"clst-beat-log-test",   required_argument, 0, O_CLST_LOG_TEST},
        {"clst-beat-log-dealloc",required_argument, 0, O_CLST_LOG_DEALLOC},
        {"cha-row-log",          required_argument, 0, O_CHA_LOG},
        {"trace",                no_argument,       0, O_TRACE},
        {"unified-trace-log",    required_argument, 0, O_UNIFIED_TRACE},
        {"hdm-filter-addr",      required_argument, 0, O_HDM_FILT_ADDR},
        {"hdm-filter-lines",     required_argument, 0, O_HDM_FILT_LINES},
        {"help",                 no_argument,       0, 'h'},
        {0,0,0,0}
    };
    int c;
    while ((c = getopt_long(argc2, argv2, "h", opts, NULL)) != -1) {
        switch (c) {
        case O_CELL:
            if (parse_cell(optarg, &cfg) != 0) {
                fprintf(stderr, "bad --cell %s\n", optarg);
                return 1;
            }
            cell_set = 1;
            break;
        case O_REPEATS:       cfg.repeats          = atoi(optarg); break;
        case O_REPEAT_GAP:    cfg.repeat_gap_ms    = atoi(optarg); break;
        case O_TRIG_DELAY:    cfg.trigger_delay_ms = atoi(optarg); break;
        case O_PIN_CPU:       cfg.pin_cpu          = atoi(optarg); break;
        case O_HDM_NODE:      cfg.hdm_node         = atoi(optarg); break;
        case O_NO_FILT:       cfg.no_clst_filter   = 1;            break;
        case O_CHA_INT:        cfg.cha_interval_ms  = atoi(optarg); break;
        case O_CHA_C0:         cfg.cha_core0        = atoi(optarg); break;
        case O_CHA_C1:         cfg.cha_core1        = atoi(optarg); break;
        case O_DEALLOC_SETTLE:    cfg.dealloc_settle_ms = atoi(optarg); break;
        case O_DEALLOC_FLUSH_GAP: cfg.dealloc_flush_gap_us = atoi(optarg); break;
        case O_INTER_OP_DELAY:    cfg.inter_op_delay_us = atoi(optarg); break;
        case O_BUF_SIZE:       cfg.buf_size          = (size_t)strtoul(optarg, NULL, 0); break;
        case O_BUF_LINES:      cfg.buf_size          = (size_t)strtoul(optarg, NULL, 0)
                                                       * COH_LINE_SIZE; break;
        /* --pin-numa is a toggle: opt in to NUMA binding, defaulting to
         * node 0. --numa-node N is explicit; it also implies --pin-numa. */
        case O_PIN_NUMA:
            if (cfg.numa_node < 0) cfg.numa_node = 0;
            break;
        case O_NUMA_NODE:
            cfg.numa_node = atoi(optarg);
            break;
        case O_CLST_LOG_TEST:    cfg.clst_beat_log_test_path    = optarg; break;
        case O_CLST_LOG_DEALLOC: cfg.clst_beat_log_dealloc_path = optarg; break;
        case O_CHA_LOG:        cfg.cha_row_log_path   = optarg;     break;
        case O_TRACE:          cfg.trace = 1;                       break;
        case O_UNIFIED_TRACE:  cfg.unified_trace_log_path = optarg;
                               cfg.trace = 1;                       break;
        case O_HDM_FILT_ADDR:  cfg.hdm_filter_addr  = strtoull(optarg, NULL, 0); break;
        case O_HDM_FILT_LINES: cfg.hdm_filter_lines = (uint32_t)strtoul(optarg, NULL, 0);
                               cfg.trace = 1;                       break;
        case 'h': usage(saved); return 0;
        default:  usage(saved); return 1;
        }
    }

    if (!cell_set) {
        fprintf(stderr, "--cell is required\n");
        return 1;
    }
    if (cfg.repeats < 1) cfg.repeats = 1;
    if (cfg.dealloc_flush_gap_us < 0) cfg.dealloc_flush_gap_us = 0;
    if (cfg.buf_size < COH_BUF_MIN || cfg.buf_size > COH_BUF_MAX ||
        (cfg.buf_size % COH_LINE_SIZE) != 0) {
        fprintf(stderr,
                "--buf-size/--buf-lines: %zu B is invalid — must be a multiple "
                "of %u in [%u, %u]\n",
                cfg.buf_size, COH_LINE_SIZE, COH_BUF_MIN, COH_BUF_MAX);
        return 1;
    }

    signal(SIGINT, on_sigint);

    /* PCI sanity check + tgen open. */
    if (check_pcie_command(bdf) != 0) return 1;
    tgen_handle_t h = {0};
    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "tgen_open(%s) failed\n", bdf);
        return 1;
    }
    if (avmm_check_version(bdf) != 0) { tgen_close(&h); return 1; }
    host_timer_calibrate();

    /* HDM node discovery (only matters for origin=hdm). */
    int hdm_node = cfg.hdm_node;
    if (cfg.origin == COH_ORIGIN_HDM && hdm_node < 0) {
        if (hdm_discover(&hdm_node) != 0) {
            fprintf(stderr, "[coh_runner] hdm_discover failed\n");
            tgen_close(&h);
            return 1;
        }
    }

    /* Allocate scratch buffer (once for all repeats). Pass the tgen handle
     * so HDM coh_alloc can flush the DCOH device cache for the buffer's PA
     * range before the test starts (HDM PFNs get recycled across cells
     * — without this cleanup, prior-cell DCOH state masks the new cell's
     * dev_op and the dealloc CLFLUSH then sees no directory bit). */
    coh_buf_t *buf = coh_alloc(cfg.origin, hdm_node, cfg.buf_size,
                               cfg.numa_node, &h);
    if (!buf) {
        fprintf(stderr, "[coh_runner] coh_alloc failed\n");
        tgen_close(&h);
        return 1;
    }
    uintptr_t pa  = coh_buf_phys(buf);
    size_t    sz  = coh_buf_size(buf);

    /* Resolve cell name string once. */
    coh_cell_spec_t spec = {
        .ordering             = cfg.ordering,
        .direction            = cfg.direction,
        .host_var             = cfg.host_var,
        .dev_var              = cfg.dev_var,
        .origin               = cfg.origin,
        .pin_cpu              = cfg.pin_cpu,
        .hdm_node             = hdm_node,
        .inter_op_delay_us    = cfg.inter_op_delay_us,
        .host_store_pattern   = COHR_PATTERN_HOST,
        .device_store_pattern = COHR_PATTERN_DEVICE,
    };
    char cell_name[64];
    coh_cell_name(&spec, cell_name, sizeof(cell_name));

    /* Open per-cell beat/row logs if requested. The dealloc beat log is
     * opened later — see "dealloc phase" below — so that the test phase
     * monitor doesn't keep its fd around past stop. */
    FILE *beat_fp_test = NULL, *row_fp = NULL;
    if (cfg.clst_beat_log_test_path) {
        beat_fp_test = fopen(cfg.clst_beat_log_test_path, "w");
        if (!beat_fp_test) {
            fprintf(stderr, "fopen(%s): %s\n",
                    cfg.clst_beat_log_test_path, strerror(errno));
        }
    }
    if (cfg.cha_row_log_path) {
        row_fp = fopen(cfg.cha_row_log_path, "w");
        if (!row_fp) {
            fprintf(stderr, "fopen(%s): %s\n",
                    cfg.cha_row_log_path, strerror(errno));
        }
    }

    printf("========== coh_runner cell=%s repeats=%d ==========\n",
           cell_name, cfg.repeats);
    printf("Buffer    : phys=0x%016" PRIxPTR " size=0x%zx (%zu lines) origin=%s",
           pa, sz, sz / COH_LINE_SIZE, coh_origin_str(cfg.origin));
    if (cfg.origin == COH_ORIGIN_HDM) printf(" hdm_node=%d", hdm_node);
    if (cfg.origin == COH_ORIGIN_HOST) {
        if (cfg.numa_node >= 0) printf(" numa_bind=%d", cfg.numa_node);
        else                    printf(" numa_bind=off");
    }
    printf("\n");
    if (cfg.no_clst_filter) printf("Filter    : disabled\n");
    else                    printf("Filter    : addr=0x%016" PRIxPTR " size=0x%zx\n", pa, sz);
    fflush(stdout);

    /* ---- start monitors (test phase) ---- */
    uint64_t filter_addr = cfg.no_clst_filter ? 0 : (uint64_t)pa;
    uint64_t filter_size = cfg.no_clst_filter ? 0 : (uint64_t)sz;
    clst_mon_cfg_t cm_cfg = {
        .bdf         = bdf,
        .filter_addr = filter_addr,
        .filter_size = filter_size,
        .beat_log    = beat_fp_test,
        .trace       = cfg.trace,
        .hdm_filter       = (cfg.hdm_filter_lines > 0),
        .hdm_filter_addr  = cfg.hdm_filter_addr,
        .hdm_filter_lines = cfg.hdm_filter_lines,
    };
    clst_mon_t *clst = clst_mon_start(&cm_cfg);
    if (!clst) {
        fprintf(stderr, "[coh_runner] clst_mon_start failed: %s\n",
                strerror(errno));
        coh_free(buf); tgen_close(&h);
        if (beat_fp_test) fclose(beat_fp_test);
        if (row_fp)  fclose(row_fp);
        return 1;
    }

    plat_cha_sampler_cfg_t ch_cfg = {
        .core_s0        = cfg.cha_core0,
        .core_s1        = cfg.cha_core1,
        .interval_ms    = cfg.cha_interval_ms,
        .row_log        = row_fp,
        .row_log_header = row_fp ? 1 : 0,
    };
    plat_cha_sampler_t *cha = plat_cha_sampler_start(&ch_cfg);
    if (!cha) {
        fprintf(stderr, "[coh_runner] plat_cha_sampler_start failed: %s\n",
                strerror(errno));
        clst_mon_stop(clst);
        coh_free(buf); tgen_close(&h);
        if (beat_fp_test) fclose(beat_fp_test);
        if (row_fp)  fclose(row_fp);
        return 1;
    }

    /* Trigger delay so monitors are running before any traffic flies. */
    if (cfg.trigger_delay_ms > 0) usleep((useconds_t)cfg.trigger_delay_ms * 1000);

    /* ---- repeats ---- */
    cohr_repeat_t *results = calloc((size_t)cfg.repeats, sizeof(*results));
    if (!results) {
        fprintf(stderr, "[coh_runner] calloc(repeats) failed\n");
        plat_cha_sampler_stop(cha); clst_mon_stop(clst);
        coh_free(buf); tgen_close(&h);
        if (beat_fp_test) fclose(beat_fp_test);
        if (row_fp)  fclose(row_fp);
        return 1;
    }

    uint64_t clst_prev = clst_mon_snoops(clst);
    int pass_count = 0;

    for (int r = 0; r < cfg.repeats; r++) {
        if (g_stop) break;
        int page_index = r;  /* each repeat hits a different cacheline */
        int rc = coh_run_cell(&h, &spec, buf, page_index, &results[r].cell);
        (void)rc;

        /* Per-repeat snoop delta from the CLST counter. */
        uint64_t now = clst_mon_snoops(clst);
        results[r].clst_h2d = now - clst_prev;
        clst_prev = now;

        if (results[r].cell.status == 0) pass_count++;

        print_repeat_result(stdout, cell_name, r, page_index,
                            &results[r].cell, results[r].clst_h2d);

        /* Settle even after the LAST repeat so any in-flight CLST beats
         * the FPGA hasn't surfaced yet land in the test-phase counters,
         * not the dealloc-phase ones. The FPGA's CLST FIFO has a few
         * hundred us of pipeline latency, so without this the snoop a
         * dev_op-then-host_op pair generates would otherwise slip into
         * the dealloc bucket. */
        if (cfg.repeat_gap_ms > 0)
            usleep((useconds_t)cfg.repeat_gap_ms * 1000);
    }

    /* ---- snapshot test-phase counters at the test/dealloc boundary ----
     *
     * Both monitors run across both phases — no stop/restart gap.
     * Test-phase counters are a snapshot of the running totals here;
     * dealloc-phase deltas are computed at the end of the dealloc
     * settle window as (after_total - test_snapshot). We take the
     * second snapshot before issuing plat_cha_sampler_stop / clst_mon_stop so
     * the per-phase split is exact. */
    int ns = plat_cha_sampler_nsockets(cha);
    int ne = plat_cha_sampler_nevents(cha);
    const char *ev_names[PLAT_CHA_SAMPLER_MAX_EVENTS] = {0};
    for (int e = 0; e < ne; e++) ev_names[e] = plat_cha_sampler_event_name(cha, e);
    uint64_t cha_totals[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS] = {{0}};
    plat_cha_sampler_snapshot(cha, cha_totals);

    uint64_t clst_total = clst_mon_snoops(clst);
    uint64_t per_ch[CLST_MON_NUM_CHANNELS] = {0};
    clst_mon_snoops_per_channel(clst, per_ch);

    /* ---- dealloc phase ----
     *
     * Swap the CLST beat log to the dealloc file (atomic store; the
     * poll thread picks up the new fp on its next iteration). The test
     * fp stays open until clst_mon_stop() returns so the poll thread
     * can never write to a closed fd. */
    FILE *beat_fp_dealloc = NULL;
    if (cfg.clst_beat_log_dealloc_path) {
        beat_fp_dealloc = fopen(cfg.clst_beat_log_dealloc_path, "w");
        if (!beat_fp_dealloc) {
            fprintf(stderr, "fopen(%s): %s\n",
                    cfg.clst_beat_log_dealloc_path, strerror(errno));
        }
    }
    clst_mon_set_beat_log(clst, beat_fp_dealloc);
    /* Tiny grace period so any in-flight beat that started before the
     * swap finishes printing into the OLD fp (rare in practice but free
     * to wait). 1ms is well below any host_op / coh_free latency. */
    usleep(1000);

    /* Dealloc phase, in order:
     *   1. CLFLUSH every touched line (with --dealloc-flush-gap-us
     *      between iterations so the FPGA/IP can't coalesce adjacent
     *      64 B SnpInvs into one 128 B sector snoop).
     *   2. Sleep --dealloc-settle-ms — let all in-flight CLST beats
     *      land before snapshotting.
     *   3. Readback every touched line. After step 1 every line is
     *      Invalid in all caches; this read necessarily goes to main
     *      memory (or HDM over CXL.mem) and verifies what the test
     *      ultimately left behind.
     *   4. Snapshot CLST + CHA counters (delta vs test-phase snapshot).
     *   5. coh_free — only now do we drop the mapping.
     */
    coh_buf_clflush_touched(buf, cfg.repeats, cfg.dealloc_flush_gap_us);
    if (cfg.dealloc_settle_ms > 0)
        usleep((useconds_t)cfg.dealloc_settle_ms * 1000);

    /* Mid-dealloc snapshot (pair (c) attribution): counts ONLY the cleanup
     * CLFLUSH burst, taken after the flush settle but BEFORE readback. The
     * delta vs the boundary snapshot is the flush-phase beat count; the delta
     * vs the post-readback snapshot below is the readback-phase count. On HDM
     * the readback loads are CXL.mem reads to the device-as-home and surface
     * as host-sourced beats too — invisible on host-attached memory. */
    uint64_t clst_total_midflush = clst_mon_snoops(clst);
    uint64_t per_ch_midflush[CLST_MON_NUM_CHANNELS] = {0};
    clst_mon_snoops_per_channel(clst, per_ch_midflush);

    /* Step 3: readback. Pull each touched line back from memory so we
     * can report what was actually persisted (useful for verifying
     * device writes landed and that the dealloc CLFLUSH didn't lose
     * dirty data). Latency is summed across all readback lines. */
    size_t   rb_max = buf ? coh_buf_size(buf) / COH_LINE_SIZE : 0;
    uint64_t *rb_values = rb_max ? calloc(rb_max, sizeof(uint64_t)) : NULL;
    uint64_t  rb_total_ns = 0;
    size_t    rb_n = coh_buf_readback_touched(buf, cfg.repeats,
                                              rb_values, &rb_total_ns);

    uint64_t clst_total_after = clst_mon_snoops(clst);
    uint64_t per_ch_after[CLST_MON_NUM_CHANNELS] = {0};
    clst_mon_snoops_per_channel(clst, per_ch_after);

    uint64_t clst_dealloc_total = clst_total_after - clst_total;
    uint64_t per_ch_dealloc[CLST_MON_NUM_CHANNELS] = {0};
    for (int i = 0; i < CLST_MON_NUM_CHANNELS; i++)
        per_ch_dealloc[i] = per_ch_after[i] - per_ch[i];

    /* Post-readback settle + final snapshot (pair (c) attribution). The
     * readback loads have the same CLST FIFO latency as any beat, so the
     * existing clst_total_after snapshot (taken immediately after readback)
     * misses the readback-phase reflections on HDM. This extra settle lets
     * them land. clst_dealloc_total above is left untouched so the matrix
     * metric semantics are unchanged; the flush/readback split below is
     * purely additive. */
    if (cfg.dealloc_settle_ms > 0)
        usleep((useconds_t)cfg.dealloc_settle_ms * 1000);
    uint64_t clst_total_final = clst_mon_snoops(clst);
    uint64_t per_ch_final[CLST_MON_NUM_CHANNELS] = {0};
    clst_mon_snoops_per_channel(clst, per_ch_final);

    uint64_t clst_dealloc_flush = clst_total_midflush - clst_total;
    uint64_t clst_dealloc_rb    = clst_total_final   - clst_total_midflush;
    uint64_t per_ch_dealloc_flush[CLST_MON_NUM_CHANNELS] = {0};
    uint64_t per_ch_dealloc_rb[CLST_MON_NUM_CHANNELS]    = {0};
    for (int i = 0; i < CLST_MON_NUM_CHANNELS; i++) {
        per_ch_dealloc_flush[i] = per_ch_midflush[i] - per_ch[i];
        per_ch_dealloc_rb[i]    = per_ch_final[i]    - per_ch_midflush[i];
    }

    /* CHA second snapshot — the difference against the test-phase
     * snapshot tells us how many SnpInv the CHA actually sent during
     * the dealloc CLFLUSH burst. If clst_h2d_dealloc_total falls short
     * of repeats, comparing against this number pinpoints whether the
     * loss is host/CHA-side (SNOOPS_SENT.ALL also short) or FPGA/IP-
     * side (CHA sent N, IP surfaced fewer). */
    uint64_t cha_totals_after[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS] = {{0}};
    plat_cha_sampler_snapshot(cha, cha_totals_after);
    uint64_t cha_dealloc[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS] = {{0}};
    for (int s = 0; s < ns; s++)
        for (int e = 0; e < ne; e++)
            cha_dealloc[s][e] = cha_totals_after[s][e] - cha_totals[s][e];

    plat_cha_sampler_stop(cha); cha = NULL;
    /* Dump the merged event trace before clst_mon_stop frees the buffer.
     * The poll thread is still live here, so dump snapshots under buf_lock. */
    if (cfg.unified_trace_log_path) {
        if (clst_mon_dump_trace(clst, cfg.unified_trace_log_path) != 0)
            fprintf(stderr, "[coh_runner] unified trace dump to %s failed: %s\n",
                    cfg.unified_trace_log_path, strerror(errno));
    }
    clst_mon_stop(clst); clst = NULL;
    if (beat_fp_test)    { fclose(beat_fp_test);    beat_fp_test    = NULL; }
    if (beat_fp_dealloc) { fclose(beat_fp_dealloc); beat_fp_dealloc = NULL; }

    /* Step 5: drop the mapping. After every snapshot is captured. */
    coh_free(buf); buf = NULL;

    /* ---- CHA totals (test phase) -------------------------------- *
     * Format:                                                        *
     *   CHA socket=<s> SNOOPS_SENT.ALL=<n> DIR_LOOKUP.SNP=<n> ...    *
     * One line per socket; python parser splits on space.            */
    for (int s = 0; s < ns; s++) {
        printf("CHA socket=%d", s);
        for (int e = 0; e < ne; e++) {
            printf(" %s=%lu", ev_names[e], (unsigned long)cha_totals[s][e]);
        }
        printf("\n");
    }

    /* ---- CHA deltas (dealloc phase) ----------------------------- */
    for (int s = 0; s < ns; s++) {
        printf("CHA_DEALLOC socket=%d", s);
        for (int e = 0; e < ne; e++) {
            printf(" %s=%lu", ev_names[e], (unsigned long)cha_dealloc[s][e]);
        }
        printf("\n");
    }

    /* ---- CLST totals (test phase) ------------------------------- */
    static const char *ch_names[CLST_MON_NUM_CHANNELS] = {
        "axistd0", "axistd1", "axisth0", "axisth1"
    };
    printf("CLST h2d_total=%lu", (unsigned long)clst_total);
    for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++) {
        printf(" %s=%lu", ch_names[ch], (unsigned long)per_ch[ch]);
    }
    printf("\n");

    /* ---- CLST totals (dealloc phase) ---------------------------- */
    printf("CLST_DEALLOC h2d_total=%lu", (unsigned long)clst_dealloc_total);
    for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++) {
        printf(" %s=%lu", ch_names[ch], (unsigned long)per_ch_dealloc[ch]);
    }
    printf("\n");

    /* ---- CLST dealloc split: flush-burst vs readback (pair (c)) ---- */
    printf("CLST_DEALLOC_FLUSH h2d_total=%lu", (unsigned long)clst_dealloc_flush);
    for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++)
        printf(" %s=%lu", ch_names[ch], (unsigned long)per_ch_dealloc_flush[ch]);
    printf("\n");
    printf("CLST_DEALLOC_RB h2d_total=%lu", (unsigned long)clst_dealloc_rb);
    for (int ch = 0; ch < CLST_MON_NUM_CHANNELS; ch++)
        printf(" %s=%lu", ch_names[ch], (unsigned long)per_ch_dealloc_rb[ch]);
    printf("\n");

    /* ---- Dealloc-phase readback ----
     * Format: DEALLOC_READBACK cell=<n> lines=N total_ns=N values=v0,v1,...
     * (no spaces inside values=, comma-separated, hex). */
    printf("DEALLOC_READBACK cell=%s lines=%zu total_ns=%lu values=",
           cell_name, rb_n, (unsigned long)rb_total_ns);
    for (size_t i = 0; i < rb_n; i++) {
        printf("%s0x%016lx", i == 0 ? "" : ",",
               (unsigned long)(rb_values ? rb_values[i] : 0));
    }
    printf("\n");
    free(rb_values);

    int fail_count = cfg.repeats - pass_count;
    printf("SUMMARY cell=%s repeats=%d pass=%d fail=%d "
           "clst_h2d_total=%lu clst_h2d_dealloc_total=%lu\n",
           cell_name, cfg.repeats, pass_count, fail_count,
           (unsigned long)clst_total,
           (unsigned long)clst_dealloc_total);

    free(results);
    tgen_close(&h);
    if (row_fp)  fclose(row_fp);
    return fail_count == 0 ? 0 : 2;
}
