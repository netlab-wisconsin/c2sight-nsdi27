/**
 * File: src/experiments/dram_rw_bwlat/rw_phase0_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md
 *                (rev 2) §5.9, §2.2.
 *   Execution plan:
 *                doc/specs/2026-09-01-dram-bwlat-write-probe-extension-plan.zh.md
 *                §3, Task 1.
 *
 *   PHASE 0: WHAT CAN THIS RIG ACTUALLY WITNESS ABOUT THE FOUR PROBES?
 *
 *   The formal campaign refuses to name an opcode it did not observe, refuses
 *   to publish a queue number whose source class it did not identify, and
 *   refuses to call a CLFLUSH a writeback without evidence the line was dirty.
 *   This binary is where those three claims are either established or the
 *   campaign stops. It measures; it does not draw.
 *
 *   WHAT "OBSERVED OPCODE" CAN AND CANNOT MEAN HERE. The plan asks for a
 *   protocol capture of the D2H opcode. This rig has no such instrument, and
 *   finding that out is itself a Phase-0 result:
 *
 *     - The CLST monitor decodes COHERENCE STATE TRANSITIONS -- source, IP
 *       orig/final, host orig/final, address -- and carries no opcode field at
 *       all (src/device/clst_monitor_host.c). It is the DCOH's state-change
 *       port, so an operation that changes no state is invisible to it.
 *     - The TGEN trace frame (fpga_spec §7.2) reports, read back FROM THE
 *       HARDWARE, the `cache_hint` actually driven onto a{r,w}user[3:0], the
 *       direction, target_hdm, d2h_bypass and the address of every device op.
 *
 *   So the strongest available witness is the driven INTENT plus the vendor's
 *   documented intent -> opcode mapping (fpga_spec §4.7), corroborated by the
 *   coherence signature CLST does see. That is weaker than reading the opcode
 *   off the wire and it is labelled as such everywhere it is published:
 *   `probe_opcode_observed` records what the hardware says it drove, and
 *   `opcode_witness` records HOW that was established.
 *
 *   The signature is still discriminating. The three reachable full-line
 *   device writes differ in what they leave behind, and CLST sees exactly
 *   that:
 *
 *     WOWrInvF      hint 0000  non-allocating; DCOH keeps nothing
 *     RdOwnNoData   hint 0001  allocates the line in the DCOH as E/M
 *     ItoMWr        hint 0010  pushes the line into the HOST's LLC
 *
 *   A device write that drove hint 0000 and left the DCOH empty is
 *   `WOWrInvF` and is neither of the other two.
 */

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <immintrin.h>

#include "exp.h"
#include "device/clst_mon.h"
#include "device/traffic_generator.h"
#include "platform/plat_cli.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_preflight.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#include "../dram_bwlat/db_dev.h"
#include "rw_plan.h"
#include "rw_wprobe.h"

/* ---------------------------------------------------------------- options -- */

static const char *g_label = "rw_phase0";
static const char *g_bdf   = "0000:bd:00.1";
static const char *g_page_s = "2M";

static int  g_probe_cpu = 36;
static int  g_node      = 1;
static long long g_lines    = 256;
static long long g_dev_ops  = 64;
static long long g_wp_lines = 256;
static const char *g_fence_s = "sweep";

static const plat_opt_t OPTS[] = {
    { "label",      PLAT_OPT_STR, &g_label,     "run label" },
    { "bdf",        PLAT_OPT_STR, &g_bdf,       "CXL device BDF" },
    { "page",       PLAT_OPT_STR, &g_page_s,    "1G | 2M" },
    { "probe-cpu",  PLAT_OPT_INT, &g_probe_cpu, "host probe cpu" },
    { "node",       PLAT_OPT_INT, &g_node,      "NUMA node for the buffer" },
    { "lines",      PLAT_OPT_U64, &g_lines,     "buffer lines" },
    { "dev-ops",    PLAT_OPT_U64, &g_dev_ops,   "device ops per capture" },
    { "wprobe-lines", PLAT_OPT_U64, &g_wp_lines, "host write probe lines" },
    { "fence",      PLAT_OPT_STR, &g_fence_s,   "sfence|mfence|mfence+load|sweep" },
    { NULL, 0, NULL, NULL }
};

static plat_pre_cfg_t PRE = { .need_root = 1, .need_bar = 1, .bdf = "0000:bd:00.1" };

static exp_ctx_t *g_ctx;

/* ------------------------------------------------------------------ iMC -- */

/* CAS_RD / CAS_WR on every box of one socket, so a per-op media debt can be
 * measured without the CHA shutter -- Phase 0 asks a much simpler question
 * than a formal cell does, and a perf-only bracket keeps this binary from
 * needing the MSR freeze at all. */
static const plat_imc_evt_t IMC_CAS[2] = {
    { "cas_rd", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_RD },
    { "cas_wr", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_WR },
};

/* The queue events the formal passes rely on. Phase 0's job is to prove they
 * are PROGRAMMABLE AND ALIVE on this part before a campaign quotes them --
 * "the encoding is in the manual" and "the counter moves" are two claims, and
 * only the second one can be tested here. */
static const plat_imc_evt_t IMC_Q[4] = {
    { "rpq_occ0", PLAT_IMC_EV_RPQ_OCC_PCH0, PLAT_IMC_UM_RPQ_OCC },
    { "rpq_ins",  PLAT_IMC_EV_RPQ_INSERTS,  PLAT_IMC_UM_RPQ_INSERTS },
    { "wpq_occ0", PLAT_IMC_EV_WPQ_OCC_PCH0, PLAT_IMC_UM_WPQ_OCC },
    { "wpq_ins",  PLAT_IMC_EV_WPQ_INSERTS,  PLAT_IMC_UM_WPQ_INSERTS },
};

typedef struct {
    double rd, wr;
} cas_t;

static cas_t imc_delta(plat_imc_t *m, const plat_imc_snap_t *a,
                       const plat_imc_snap_t *b)
{
    plat_imc_delta_t d;
    plat_imc_delta(a, b, &d);
    cas_t c = { (double)plat_imc_sum(&d, 0), (double)plat_imc_sum(&d, 1) };
    (void)m;
    return c;
}

/* ------------------------------------------------------------- the trace -- */

/*
 * Count TGEN trace events matching (dir, hint) in the unified trace file the
 * CLST poll thread just dumped, and report the FIRST detail string seen.
 *
 * The trace's `detail` column is the decoder's own rendering of the frame
 * (fpga_spec §7.2), so this reads back what the hardware said it drove rather
 * than what this process believes it asked for -- which is the entire point of
 * doing it at all.
 */
typedef struct {
    long n_issue, n_complete;
    long n_hint0;               /* beats whose driven hint was 0x0           */
    long n_other_hint;          /* every other hint, e.g. the 0x3 barrier    */
    char first_detail[128];
} tgen_seen_t;

static void scan_trace(const char *path, const char *want_src, int want_dir,
                       tgen_seen_t *out)
{
    memset(out, 0, sizeof(*out));
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    if (!fgets(line, sizeof(line), f)) { fclose(f); return; }   /* header */
    while (fgets(line, sizeof(line), f)) {
        /* ts_cycles,ts_ns,source,sub,dir,addr,detail,seq,id */
        char *save = NULL;
        char *tok[9] = { 0 };
        int n = 0;
        for (char *t = strtok_r(line, ",\n", &save); t && n < 9;
             t = strtok_r(NULL, ",\n", &save))
            tok[n++] = t;
        if (n < 7 || !tok[2] || !tok[4] || !tok[6]) continue;
        if (strcmp(tok[2], want_src) != 0) continue;
        if (atoi(tok[4]) != want_dir) continue;
        /* sub 0 = issue, 1 = complete for the TGEN frame. */
        if (tok[3] && atoi(tok[3]) == 1) { out->n_complete++; continue; }
        out->n_issue++;
        /* WHICH HINT THE HARDWARE SAYS IT DROVE. This is the whole witness:
         * hint 0x0 on a full-line write is WOWrInvF (fpga_spec §4.7), and the
         * 0x3 beats interleaved with it are the Write-Barrier ext-ops that
         * make up the completion boundary. */
        if (strstr(tok[6], "hint=0x0")) out->n_hint0++;
        else                            out->n_other_hint++;
        if (!out->first_detail[0] && strstr(tok[6], "hint=0x0"))
            snprintf(out->first_detail, sizeof(out->first_detail), "%s", tok[6]);
    }
    fclose(f);
}

/* --------------------------------------------------------------- capture -- */

int main(int argc, char **argv)
{
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--bdf")) PRE.bdf = argv[i + 1];

    g_ctx = exp_init(argc, argv, "rw_phase0_probe",
                     "Phase 0 for the dram_rw_bwlat write-probe extension: "
                     "what opcode does the device really drive, what media "
                     "debt does each of the four probes owe, and are the "
                     "queue counters alive",
                     OPTS, &PRE);
    if (!g_ctx) return 1;

    const plat_page_t page = (!strcmp(g_page_s, "1G")) ? PLAT_PAGE_1G
                                                       : PLAT_PAGE_2M;

    plat_cpu_pin_and_ramp(g_probe_cpu);
    plat_cpu_prefetch_off(g_probe_cpu);

    /* ---- the buffer ---------------------------------------------------- */
    plat_buf_t buf;
    memset(&buf, 0, sizeof(buf));
    const size_t bytes = (size_t)g_lines * 64;
    if (plat_buf_alloc(&buf, bytes < (2u << 20) ? (2u << 20) : bytes,
                       g_node, page) != 0) {
        fprintf(stderr, "REFUSED: could not allocate %zu B on node %d\n",
                bytes, g_node);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    volatile uint64_t *base = (volatile uint64_t *)buf.base;
    const uint64_t pa0 = plat_virt_to_phys((const void *)base);
    if (!pa0) {
        fprintf(stderr, "REFUSED: pagemap gave no physical address\n");
        plat_buf_free(&buf);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    plat_report_kv(g_ctx->rep, "buffer_pa", "0x%" PRIx64, pa0);
    plat_report_kv_int(g_ctx->rep, "buffer_lines", (long long)g_lines);
    plat_report_kv(g_ctx->rep, "buffer_page", "%s", plat_page_name(page));
    plat_report_kv_int(g_ctx->rep, "numa_node", g_node);

    /* Touch every line so no page fault lands inside a measured window. */
    for (long i = 0; i < g_lines; i++) base[i * 8] = 0;
    _mm_mfence();

    /* ---- the device ----------------------------------------------------- */
    db_dev_t dev;
    char why[256] = "";
    if (db_dev_open(&dev, g_bdf, why, sizeof(why)) != 0) {
        fprintf(stderr, "REFUSED: %s\n", why);
        plat_buf_free(&buf);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    plat_report_kv(g_ctx->rep, "hdm_pa_range", "0x%" PRIx64 "-0x%" PRIx64,
                   dev.hdm_lo, dev.hdm_hi);

    uint64_t *pa = calloc((size_t)g_dev_ops, sizeof(*pa));
    if (!pa) { db_dev_close(&dev); plat_buf_free(&buf); return 1; }
    for (long i = 0; i < g_dev_ops; i++)
        pa[i] = plat_virt_to_phys((const void *)&base[i * 8]);

    /* ---- iMC handles ---------------------------------------------------- */
    plat_imc_t *imc = plat_imc_open(g_node, IMC_CAS, 2);
    if (!imc) {
        fprintf(stderr, "WARNING: no iMC box opened on node %d; the "
                        "per-op CAS answers will be missing\n", g_node);
    } else {
        /* A handle that opened with ZERO boxes, or with every (box, event) fd
         * dead, reads back a perfectly plausible 0 -- which is exactly what a
         * quiet controller looks like. Say the box count out loud. */
        plat_report_say(g_ctx->rep,
            "iMC: %d box(es) on socket %d, %d event(s), %d dead (box,event) fd(s)\n",
            plat_imc_nbox(imc), plat_imc_socket(imc), plat_imc_nevt(imc),
            plat_imc_unavailable(imc));
        for (int b = 0; b < plat_imc_nbox(imc); b++)
            plat_report_say(g_ctx->rep, "  box %d -> uncore_imc_%d (cpu %d)\n",
                            b, plat_imc_box_id(imc, b), plat_imc_box_cpu(imc, b));
        plat_report_kv_int(g_ctx->rep, "imc_nbox", plat_imc_nbox(imc));
        plat_report_kv_int(g_ctx->rep, "imc_unavailable", plat_imc_unavailable(imc));
    }

    FILE *cap = plat_report_raw(g_ctx->rep, "clst_phase0.csv");
    if (cap)
        fprintf(cap, "probe,requested_opcode,driven_dir,driven_hint,"
                     "observed_detail,tgen_issue,tgen_complete,"
                     "cas_rd_per_op,cas_wr_per_op,"
                     "payload_ok,completion_ok,notes\n");

    /* ==================================================================== *
     * 1. THE DEVICE READ, and 2. THE DEVICE WRITE, each with the CLST +
     *    TGEN trace running so the driven hint is read back from hardware.
     * ==================================================================== */
    /* A THROWAWAY CAPTURE FIRST. MEASURED 2026-09-01: the FIRST
     * clst_mon_start() of a process returns an empty trace while every later
     * one is complete -- three runs, device_read (first) 0 events and
     * device_write (second) 128, and in the very first run both were 0 because
     * a stale TGEN task had failed before either. Whatever the cause (the
     * frames are buffered in hardware ring buffers, so it is an arming race
     * rather than lost data), the consequence is that the first probe measured
     * would silently have no opcode witness -- and G_PROBE_OPCODE would then
     * fail a perfectly good arm for an instrument artifact. Burn one. */
    {
        clst_mon_cfg_t wc;
        memset(&wc, 0, sizeof(wc));
        wc.bdf = g_bdf;
        wc.trace = 1;
        clst_mon_t *warm = clst_mon_start(&wc);
        if (warm) {
            db_dev_res_t wr;
            if (db_dev_prepare(&dev, NULL, 0) == 0)
                (void)db_dev_run(&dev, pa, 4, "phase0.warmup", &wr);
            char wpath[512];
            snprintf(wpath, sizeof(wpath), "%s/raw/tgen_trace_warmup.csv",
                     g_ctx->out_dir ? g_ctx->out_dir : ".");
            clst_mon_dump_trace(warm, wpath);
            clst_mon_stop(warm);
        }
    }

    struct { const char *name; int is_write; } DEVK[2] = {
        { "device_read", 0 }, { "device_write", 1 },
    };
    int dev_ok[2] = { 0, 0 };
    char dev_detail[2][128] = { { 0 }, { 0 } };
    const char *dev_witness[2] = { "none", "none" };
    double dev_cas[2][2] = { { NAN, NAN }, { NAN, NAN } };

    for (int k = 0; k < 2; k++) {
        char tpath[512];
        snprintf(tpath, sizeof(tpath), "%s/raw/tgen_trace_%s.csv",
                 g_ctx->out_dir ? g_ctx->out_dir : ".", DEVK[k].name);

        clst_mon_cfg_t cc;
        memset(&cc, 0, sizeof(cc));
        cc.bdf         = g_bdf;
        cc.filter_addr = pa0;
        cc.filter_size = (uint64_t)g_lines * 64;
        cc.trace       = 1;     /* mirror the TGEN + HDM frames in too       */
        clst_mon_t *cm = clst_mon_start(&cc);
        if (!cm)
            fprintf(stderr, "WARNING: CLST would not open for %s; the opcode "
                            "witness for that probe will be missing\n",
                    DEVK[k].name);

        plat_imc_snap_t a, b;
        if (imc) plat_imc_snap(imc, &a);

        if (db_dev_prepare(&dev, why, sizeof(why)) != 0) {
            fprintf(stderr, "REFUSED: device would not come ready: %s\n", why);
            if (cm) clst_mon_stop(cm);
            break;
        }

        db_dev_res_t r;
        int rc;
        const uint64_t pat = 0xC0FFEE0000ull + (uint64_t)k * 0x1000;
        if (DEVK[k].is_write)
            rc = db_dev_run_write(&dev, pa, g_dev_ops, pat, DEVK[k].name, &r);
        else
            rc = db_dev_run(&dev, pa, g_dev_ops, DEVK[k].name, &r);

        if (imc) plat_imc_snap(imc, &b);
        if (imc && r.n > 0) {
            const cas_t c = imc_delta(imc, &a, &b);
            dev_cas[k][0] = c.rd / (double)r.n;
            dev_cas[k][1] = c.wr / (double)r.n;
        }

        if (cm) {
            /* BEFORE the stop: clst_mon_stop() frees the trace buffer. */
            clst_mon_dump_trace(cm, tpath);
            clst_mon_stop(cm);
        }

        tgen_seen_t seen;
        scan_trace(tpath, "TGEN", DEVK[k].is_write, &seen);
        snprintf(dev_detail[k], sizeof(dev_detail[k]), "%s", seen.first_detail);
        /* MEASURED 2026-09-01, bitstream 0x0000_2026_0822_0529: the TGEN trace
         * frame emits for WRITE ops ONLY. Three runs, and a deliberate
         * throwaway capture first to rule out an arming race: every read
         * capture came back with an empty file while the write capture came
         * back with 128 issue + 128 complete beats and not one dir=0 row
         * anywhere in it. fpga_spec §7.2 says the frame covers "two beats per
         * device op"; on this bitstream that is true of writes and not of
         * reads. (It also says barrier ops are excluded, and they are not --
         * the 0x3 beats are right there beside the 0x0 ones.)
         *
         * The consequence is a REAL LIMIT, not a bug to route around: the
         * device READ probe has no hardware opcode witness on this rig, so its
         * `RdCurr` label rests on the driven CSR value plus the vendor map and
         * on the 2026-08-25 CHA TOR-opcode census, and it is labelled that way
         * rather than claimed as a capture. */
        dev_witness[k] = seen.n_hint0 > 0 ? "tgen_trace_hint" : "none";

        /* The payload readback, for the write arm only. */
        long bad = 0;
        if (DEVK[k].is_write) {
            for (long i = 0; i < g_dev_ops; i++) {
                volatile uint64_t *v = &base[i * 8];
                _mm_clflush((const void *)v);
                _mm_mfence();
                if (*v != pat + (uint64_t)i) bad++;
            }
        }

        const int complete_ok = DEVK[k].is_write
            ? (rc == 0 && r.barrier_bad == 0 && r.identities_ok && r.bstat_b_fire > 0)
            : (rc == 0 && r.identities_ok);
        dev_ok[k] = (rc == 0 && r.n > 0 && (!DEVK[k].is_write || bad == 0)
                     && complete_ok);

        plat_report_say(g_ctx->rep,
            "%-13s issued=%llu done=%ld status_bad=%d barrier_bad=%llu "
            "p50=%.0f ns\n"
            "              BSTAT ar=%llu aw=%llu w=%llu b=%llu  identities=%d\n"
            "              trace: issue=%ld complete=%ld hint0=%ld other=%ld"
            "  witness=%s\n              detail=%s\n"
            "              CAS/op rd=%.3f wr=%.3f   payload_bad=%ld\n",
            DEVK[k].name, (unsigned long long)r.issued, r.n, r.status_bad,
            (unsigned long long)r.barrier_bad, r.p50,
            (unsigned long long)r.bstat_ar_fire,
            (unsigned long long)r.bstat_aw_fire,
            (unsigned long long)r.bstat_w_fire,
            (unsigned long long)r.bstat_b_fire, r.identities_ok,
            seen.n_issue, seen.n_complete, seen.n_hint0, seen.n_other_hint,
            dev_witness[k], seen.first_detail,
            dev_cas[k][0], dev_cas[k][1], bad);

        if (cap)
            fprintf(cap, "%s,%s,%d,0x%x,%s,%ld,%ld,%.4f,%.4f,%d,%d,%s\n",
                    DEVK[k].name,
                    rw_probe_opcode(DEVK[k].is_write ? RW_DIR_WRITE : RW_DIR_READ,
                                    DB_PATH_INTERD),
                    DEVK[k].is_write,
                    DEVK[k].is_write ? TGEN_HINT_WR_NC : TGEN_HINT_RD_NC,
                    seen.first_detail[0] ? seen.first_detail : "(no TGEN frame)",
                    seen.n_issue, seen.n_complete,
                    dev_cas[k][0], dev_cas[k][1],
                    DEVK[k].is_write ? (bad == 0) : 1, complete_ok,
                    DEVK[k].is_write
                      ? "hint 0000 + full line -> WOWrInvF (fpga_spec 4.7)"
                      : "hint 0000 read -> RdCurr (fpga_spec 4.7)");

        (void)db_dev_flush_host_cache(&dev);
    }

    /* ==================================================================== *
     * 3. THE HOST READ and 4. THE HOST WRITE (CLFLUSH writeback).
     *    The question here is the MEDIA DEBT: a cold read owes one read CAS,
     *    a flush of a dirty line owes one WRITE CAS. Getting this wrong is
     *    what G_PROBE_MEDIA exists to catch, and its band is calibrated here.
     * ==================================================================== */
    double host_cas[2][2] = { { NAN, NAN }, { NAN, NAN } };
    int host_ok[2] = { 0, 0 };
    rw_wprobe_res_t wres;
    memset(&wres, 0, sizeof(wres));

    {
        /* -- host read: flush, then read every line cold. -- */
        plat_imc_snap_t a, b;
        for (long i = 0; i < g_lines; i++)
            _mm_clflush((const void *)&base[i * 8]);
        _mm_mfence();
        if (imc) plat_imc_snap(imc, &a);
        uint64_t acc = 0;
        for (long i = 0; i < g_lines; i++) acc += base[i * 8];
        _mm_mfence();
        if (imc) plat_imc_snap(imc, &b);
        if (imc) {
            const cas_t c = imc_delta(imc, &a, &b);
            host_cas[0][0] = c.rd / (double)g_lines;
            host_cas[0][1] = c.wr / (double)g_lines;
        }
        /* The accumulator exists only to keep the loads from being elided;
         * publish it so -O2 cannot drop the whole loop. */
        plat_report_kv(g_ctx->rep, "host_read_checksum", "0x%" PRIx64, acc);
        host_ok[0] = 1;
    }

    /*
     * THE COMPLETION BOUNDARY IS A MEASUREMENT, NOT AN ASSUMPTION (ds §2.2.3).
     * Sweep the candidate fences on the SAME construction and publish all
     * three, so the choice written into the spec and the caption is one
     * somebody can check. A fence that leaves p50 at the timer's floor did not
     * wait for anything -- CLFLUSH is posted, and ordering the core is not the
     * same as waiting for the memory system.
     */
    int fences[3] = { RW_FENCE_SFENCE, RW_FENCE_MFENCE, RW_FENCE_LOAD };
    int nf = 3, chosen = RW_FENCE_MFENCE;
    if (strcmp(g_fence_s, "sweep") != 0) {
        if (rw_fence_parse(g_fence_s, &fences[0]) != 0) {
            fprintf(stderr, "REFUSED: --fence %s\n", g_fence_s);
            nf = 0;
        } else { nf = 1; chosen = fences[0]; }
    }
    double fence_p50[3] = { NAN, NAN, NAN };
    double fence_cas[3][2];
    for (int i = 0; i < 3; i++) { fence_cas[i][0] = NAN; fence_cas[i][1] = NAN; }

    for (int fi = 0; fi < nf; fi++) {
        db_slice_t s;
        memset(&s, 0, sizeof(s));
        volatile uint64_t **lines = calloc((size_t)g_wp_lines, sizeof(*lines));
        if (!lines) break;
        long n = g_wp_lines <= g_lines ? g_wp_lines : g_lines;
        for (long i = 0; i < n; i++) lines[i] = &base[i * 8];
        s.lines = lines;
        s.n = n;

        rw_wprobe_cfg_t wc;
        rw_wprobe_cfg_default(&wc);
        wc.samples = n;
        wc.fence   = fences[fi];

        rw_wprobe_res_t wr;
        memset(&wr, 0, sizeof(wr));

        const uint64_t pat = 0xD1D1D10000ull + (uint64_t)fi * 0x10000;
        for (long i = 0; i < n; i++)
            _mm_clflush((const void *)lines[i]);
        _mm_mfence();

        rw_wprobe_seed(&s, pat);
        rw_wprobe_resident(&wc, &s, &wr);

        plat_imc_snap_t a, b;
        if (imc) plat_imc_snap(imc, &a);
        rw_wprobe_run(&wc, &s, "phase0.host_write", &wr);
        if (imc) plat_imc_snap(imc, &b);
        double crd = NAN, cwr = NAN;
        if (imc) {
            const cas_t c = imc_delta(imc, &a, &b);
            crd = c.rd / (double)n;
            cwr = c.wr / (double)n;
        }
        rw_wprobe_verify(&s, pat, &wr);

        fence_p50[fences[fi]]    = wr.p50;
        fence_cas[fences[fi]][0] = crd;
        fence_cas[fences[fi]][1] = cwr;

        plat_report_say(g_ctx->rep,
            "host_write fence=%-11s p50=%8.1f ns  p25=%8.1f p75=%8.1f  "
            "CAS/op rd=%.3f wr=%.3f  resident %ld/%ld  payload_bad=%ld\n",
            rw_fence_name(fences[fi]), wr.p50, wr.p25, wr.p75, crd, cwr,
            wr.resident_hits, wr.resident_checked, wr.verify_bad);

        if (fences[fi] == chosen || nf == 1) {
            wres = wr;
            host_cas[1][0] = crd;
            host_cas[1][1] = cwr;
            host_ok[1] = wr.state_ok && wr.data_ok;
        }
        free(lines);
    }

    plat_report_say(g_ctx->rep,
        "host_read     CAS/op rd=%.3f wr=%.3f\n"
        "host_write    CAS/op rd=%.3f wr=%.3f   p50=%.1f ns\n"
        "              resident %ld/%ld (state_ok=%d)  payload %ld bad of %ld "
        "(data_ok=%d)\n",
        host_cas[0][0], host_cas[0][1],
        host_cas[1][0], host_cas[1][1], wres.p50,
        wres.resident_hits, wres.resident_checked, wres.state_ok,
        wres.verify_bad, wres.verify_checked, wres.data_ok);

    if (cap) {
        fprintf(cap, "host_read,%s,0,,x86 load,,,%.4f,%.4f,1,1,"
                     "cold dependent load\n",
                rw_probe_opcode(RW_DIR_READ, DB_PATH_INTRAC),
                host_cas[0][0], host_cas[0][1]);
        fprintf(cap, "host_write,%s,1,,x86 CLFLUSH+SFENCE,,,%.4f,%.4f,%d,%d,"
                     "resident %ld/%ld before the timed flush\n",
                rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC),
                host_cas[1][0], host_cas[1][1],
                wres.data_ok, wres.state_ok,
                wres.resident_hits, wres.resident_checked);
        fflush(cap);
    }

    /* ==================================================================== *
     * 5. THE QUEUE COUNTERS: programmable, and do they MOVE?
     *    "The encoding is in the manual" and "the counter is alive on this
     *    part" are two different claims and only the second can be tested.
     * ==================================================================== */
    int q_alive[4] = { 0, 0, 0, 0 };
    {
        plat_imc_t *q = plat_imc_open(g_node, IMC_Q, 4);
        if (!q) {
            fprintf(stderr, "WARNING: the queue counters would not program on "
                            "node %d; every queue conclusion is blocked\n",
                    g_node);
        } else {
            plat_imc_snap_t a, b;
            plat_imc_snap(q, &a);
            /* Make BOTH directions move: read every line cold, then dirty
             * every line and flush it back. */
            for (long i = 0; i < g_lines; i++)
                _mm_clflush((const void *)&base[i * 8]);
            _mm_mfence();
            uint64_t acc = 0;
            for (long i = 0; i < g_lines; i++) acc += base[i * 8];
            for (long i = 0; i < g_lines; i++)
                for (int w = 0; w < 8; w++) base[i * 8 + w] = acc + (uint64_t)i;
            _mm_mfence();
            for (long i = 0; i < g_lines; i++)
                _mm_clflush((const void *)&base[i * 8]);
            _mm_mfence();
            plat_imc_snap(q, &b);

            plat_imc_delta_t d;
            plat_imc_delta(&a, &b, &d);
            for (int e = 0; e < 4; e++) {
                const int64_t v = plat_imc_sum(&d, e);
                q_alive[e] = (v > 0);
                plat_report_say(g_ctx->rep, "queue %-9s delta=%-14lld %s\n",
                                IMC_Q[e].name, (long long)v,
                                q_alive[e] ? "ALIVE" : "DEAD (reads 0)");
            }
            plat_report_kv_int(g_ctx->rep, "imc_queue_unavailable",
                               plat_imc_unavailable(q));
            plat_imc_close(q);
        }
    }

    /* ==================================================================== *
     * capabilities.json -- the go/no-go, in the form the formal run reads.
     * ==================================================================== */
    {
        FILE *f = plat_report_raw(g_ctx->rep, "capabilities.json");
        if (f) {
            const int dev_read_ok  = dev_ok[0];
            const int dev_write_ok = dev_ok[1];
            fprintf(f, "{\n");
            fprintf(f, "  \"run_id\": \"%s\",\n",
                    g_ctx->out_dir ? g_ctx->out_dir : "");
            fprintf(f, "  \"opcode_witness\": \"tgen_trace_hint+vendor_map\",\n");
            fprintf(f, "  \"tgen_trace_covers\": \"writes only on bitstream "
                       "0x0000202608220529; MEASURED 2026-09-01, every read "
                       "capture empty and no dir=0 beat in any write capture. "
                       "fpga_spec 7.2 claims two beats per device op and "
                       "claims barrier ops are excluded; on this bitstream the "
                       "first is true of writes only and the second is "
                       "false -- the 0x3 barrier beats are traced.\",\n");
            fprintf(f, "  \"opcode_witness_note\": \"This rig has no protocol "
                       "analyser. CLST decodes coherence STATE transitions and "
                       "carries no opcode field; the TGEN trace (fpga_spec 7.2) "
                       "reports the cache_hint actually driven on a{r,w}user[3:0], "
                       "read back from hardware. The opcode name is that driven "
                       "hint plus the vendor intent->opcode map (fpga_spec 4.7). "
                       "WEAKER than a wire capture, and labelled as such.\",\n");
            fprintf(f, "  \"wrcur_reachable\": false,\n");
            fprintf(f, "  \"wrcur_note\": \"WrCur is a CXL 3.0 D2H opcode; this "
                       "R-Tile IP is CXL 1.1/2.0 and exposes no hint that "
                       "reaches it (fpga_spec 4.7 lists it under 'not "
                       "reachable'). No capture can ever observe it. The "
                       "full-line non-allocating device write on this rig is "
                       "WOWrInvF.\",\n");
            fprintf(f, "  \"probes\": {\n");
            fprintf(f, "    \"host_read\":   {\"opcode\": \"%s\", \"ok\": %s, "
                       "\"cas_rd_per_op\": %.4f, \"cas_wr_per_op\": %.4f},\n",
                    rw_probe_opcode(RW_DIR_READ, DB_PATH_INTRAC),
                    host_ok[0] ? "true" : "false",
                    host_cas[0][0], host_cas[0][1]);
            fprintf(f, "    \"host_write\":  {\"opcode\": \"%s\", \"ok\": %s, "
                       "\"cas_rd_per_op\": %.4f, \"cas_wr_per_op\": %.4f, "
                       "\"resident\": %ld, \"resident_checked\": %ld, "
                       "\"payload_bad\": %ld, \"p50_ns\": %.2f},\n",
                    rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC),
                    host_ok[1] ? "true" : "false",
                    host_cas[1][0], host_cas[1][1],
                    wres.resident_hits, wres.resident_checked,
                    wres.verify_bad, wres.p50);
            fprintf(f, "    \"device_read\": {\"opcode\": \"%s\", \"ok\": %s, "
                       "\"witness\": \"%s\", \"driven\": \"%s\", "
                       "\"cas_rd_per_op\": %.4f, \"cas_wr_per_op\": %.4f},\n",
                    rw_probe_opcode(RW_DIR_READ, DB_PATH_INTERD),
                    dev_read_ok ? "true" : "false", dev_witness[0],
                    dev_detail[0][0] ? dev_detail[0] : "(no TGEN read frame on this bitstream)",
                    dev_cas[0][0], dev_cas[0][1]);
            fprintf(f, "    \"device_write\":{\"opcode\": \"%s\", \"ok\": %s, "
                       "\"witness\": \"%s\", \"driven\": \"%s\", "
                       "\"cas_rd_per_op\": %.4f, \"cas_wr_per_op\": %.4f}\n",
                    rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTERD),
                    dev_write_ok ? "true" : "false", dev_witness[1],
                    dev_detail[1], dev_cas[1][0], dev_cas[1][1]);
            fprintf(f, "  },\n");
            /* THE FENCE SWEEP, published in full. The completion boundary
             * this campaign claims is whichever of these actually waits for
             * something; a fence whose p50 sits at the timer floor ordered the
             * core and nothing else. */
            fprintf(f, "  \"host_write_fence_sweep\": {\n");
            for (int i = 0; i < 3; i++)
                fprintf(f, "    \"%s\": {\"p50_ns\": %.2f, "
                           "\"cas_rd_per_op\": %.4f, \"cas_wr_per_op\": %.4f}%s\n",
                        rw_fence_name(i), fence_p50[i],
                        fence_cas[i][0], fence_cas[i][1], i < 2 ? "," : "");
            fprintf(f, "  },\n");
            fprintf(f, "  \"host_write_fence_chosen\": \"%s\",\n",
                    rw_fence_name(chosen));
            fprintf(f, "  \"imc_queue_alive\": {\"rpq_occ0\": %s, "
                       "\"rpq_ins\": %s, \"wpq_occ0\": %s, \"wpq_ins\": %s},\n",
                    q_alive[0] ? "true" : "false", q_alive[1] ? "true" : "false",
                    q_alive[2] ? "true" : "false", q_alive[3] ? "true" : "false");
            const int go = host_ok[0] && host_ok[1] && dev_read_ok && dev_write_ok;
            fprintf(f, "  \"go\": %s\n}\n", go ? "true" : "false");
            fflush(f);
        }
    }

    plat_report_say(g_ctx->rep,
        "\nPHASE 0 VERDICT\n"
        "  host_read    %s\n  host_write   %s\n"
        "  device_read  %s\n  device_write %s\n"
        "  iMC queue counters: rpq_occ=%s rpq_ins=%s wpq_occ=%s wpq_ins=%s\n",
        host_ok[0] ? "ok" : "FAILED", host_ok[1] ? "ok" : "FAILED",
        dev_ok[0] ? "ok" : "FAILED", dev_ok[1] ? "ok" : "FAILED",
        q_alive[0] ? "alive" : "DEAD", q_alive[1] ? "alive" : "DEAD",
        q_alive[2] ? "alive" : "DEAD", q_alive[3] ? "alive" : "DEAD");

    free(pa);
    if (imc) plat_imc_close(imc);
    db_dev_close(&dev);
    plat_buf_free(&buf);
    return exp_finish(g_ctx) ? 1 : 0;
}
