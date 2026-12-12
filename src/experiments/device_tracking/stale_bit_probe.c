/**
 * File: src/experiments/device_tracking/stale_bit_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   T1 of doc/opened_issues/s_r_insights.md — the stale-bit probe.
 *
 *   Question: when the device LOSES its Shared copy of a host-DRAM line
 *   (capacity eviction inside the IP's device cache), does the host's
 *   tracking entry (in-memory directory per T4) get cleared, or does a
 *   later reader still pay the full device-snoop round trip (~454 ns)?
 *
 *   Note (IP UG §2.2.2.2, via coh_test.h): the IP's device-cache evictions
 *   do NOT emit D2H traffic — eviction is silent. So if the latency stays
 *   high after eviction, the host bit is provably stale. The CLST monitor
 *   (filtered to the test page) corroborates: an evict-phase beat on X
 *   would mean the device DID notify after all.
 *
 *   Per test t (line X = line t of the test page, home = --node DRAM):
 *     1. memset+CLFLUSH(X)               -- X Invalid everywhere, clean DRAM
 *     2. device RD_SHARED(X), timed      -- device S, host bit set;
 *                                           miss-latency reference for 5.
 *     3. EVICT: device RD_SHARED over    -- capacity-evict X from the
 *        --scratch-lines fresh scratch      device cache. Silent per IP UG.
 *        lines (other pages, outside
 *        the CLST filter)
 *     4. S1 host load(X), TSC-timed      -- THE MEASUREMENT.
 *           ~454 ns  => snoop still fired => bit stale (H2 confirmed)
 *           ~150-180 => bit was cleared   => tracking is precise
 *     5. device RD_SHARED probe(X),      -- residency truth: ratio vs step-2
 *        timed                              < 0.5 => X survived (eviction
 *                                           didn't happen; raise N), else
 *                                           X was really evicted.
 *        (Step 4's host read does not invalidate a device S copy, so the
 *        probe is still a valid residency oracle after it.)
 *
 *   The CLST beat log gets "# MARK test=T phase=P" lines between phases;
 *   the end-of-run summary counts beats per (test, phase). scratch-lines=0
 *   is the no-eviction control (expect ~454 + probe HIT).
 *
 *   --- Arm C of doc/opened_issues/todolist.md T3 -------------------------
 *   The same sequence answers a second question — WHERE the evicted line's
 *   DATA went — if the seed leaves the device holding something other than
 *   S, and if step 4's latency is read against an in-run ruler instead of a
 *   table. Two additions:
 *
 *     --seed-hint shared|owned|dirty   S / E / M victim, i.e. the victim
 *                                      opcode is CleanEvictNoData /
 *                                      CleanEvict / DirtyEvict
 *     --rs-cpu C                       step 4 alternates LS core (even
 *                                      tests) and RS core (odd tests), so
 *                                      one run says WHICH socket's LLC the
 *                                      line landed in
 *
 *   Step 4 also times two reference loads on the very same core, right
 *   after the measurement: a flushed line (DRAM, line 62) and a
 *   load+CLDEMOTE line (clean LLC, line 61). Those two numbers ARE the
 *   ruler — no comparison against an external latency table is needed, and a
 *   downclocked core moves the ruler with the measurement.
 *
 *   Reserved lines of the test page: 60 = fresh device-miss reference,
 *   61 = LLC ruler, 62 = DRAM ruler, 63 = TLB warm. Hence --ntest <= 60.
 *
 *   Usage:
 *     sudo bin/stale_bit_probe [BDF] [--ntest T] [--scratch-lines N]
 *          [--node 0] [--s1-cpu 40] [--rs-cpu 4] [--ctl-cpu 1]
 *          [--seed-hint shared|owned|dirty] [--clst-log P] [--csv P]
 */

#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "device/avmm.h"
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "util.h"

#define DEFAULT_BDF   "0000:bd:00.1"
#define PAGE_SIZE     4096u
#define LINE_SIZE     64u
#define SETTLE_US     200000
#define TRIGGER_US    300000
#define HIT_RATIO     0.5

/* Reserved lines of the test page — never a test line (--ntest <= 60). */
#define LINE_MISSREF  60u   /* fresh device-miss reference, same hint       */
#define LINE_LLCREF   61u   /* load+CLDEMOTE -> clean LLC ruler point       */
#define LINE_DRAMREF  62u   /* CLFLUSHed -> DRAM ruler point                */
#define LINE_TLBWARM  63u   /* DTLB warm-up (pre-existing)                  */

/* What the device is left holding after the seed, i.e. which victim opcode
 * the capacity eviction in step 3 has to use. */
typedef enum { SEED_SHARED = 0, SEED_OWNED, SEED_DIRTY } seed_e;
static const char *seed_name(seed_e s)
{
    return s == SEED_SHARED ? "shared" : s == SEED_OWNED ? "owned" : "dirty";
}
/* The read hint that probes for residency without changing the state the
 * seed established: S and E are probed with their own hint (a hit is served
 * inside the DCOH), M is probed with RD_OWNED (also an internal hit on M,
 * and unlike RD_SHARED it does not force a demotion). */
static uint8_t seed_probe_hint(seed_e s)
{
    return s == SEED_SHARED ? TGEN_HINT_RD_SHARED : TGEN_HINT_RD_OWNED;
}

static void ensure_parent_dir(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) return;
    *slash = '\0';
    mkdir(tmp, 0755);
}

/* Flush pending CLST beats to the log, then drop a phase marker so the
 * post-run pass can attribute beats. Call only after a settle sleep. */
static void clst_mark(clst_mon_t *mon, FILE *fp, int test, const char *phase)
{
    if (!fp) return;
    clst_mon_set_beat_log(mon, fp);    /* flushes captured-so-far, same fp */
    fprintf(fp, "# MARK test=%d phase=%s\n", test, phase);
    fflush(fp);
}

/* Post-run: count non-marker lines per (test, phase) and print. */
static void summarize_clst(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1024], phase[64] = "pre";
    int test = -1, count = 0;
    printf("[clst] beats per phase (filtered to the test page):\n");
    while (fgets(line, sizeof(line), f)) {
        int t; char p[64];
        if (sscanf(line, "# MARK test=%d phase=%63s", &t, p) == 2) {
            if (count)
                printf("  test %d phase %-9s: %d beat(s)\n", test, phase, count);
            test = t; snprintf(phase, sizeof(phase), "%s", p); count = 0;
        } else if (line[0] != '#' && line[0] != '\n') {
            count++;
        }
    }
    if (count) printf("  test %d phase %-9s: %d beat(s)\n", test, phase, count);
    fclose(f);
}

int main(int argc, char **argv)
{
    const char *bdf = DEFAULT_BDF;
    const char *clst_log = "log/stale_bit_probe.clst";
    const char *csv_path = NULL;
    int ntest = 8, node = 0, s1_cpu = 40, ctl_cpu = 1, no_seed = 0;
    int rs_cpu = -1;                   /* >=0: alternate LS/RS per test     */
    seed_e seed_hint = SEED_SHARED;
    /* T3 q3: does the IP's own victim selection put the line in the same
     * place as an explicit EXT_FLUSH_LINE? `flush` replaces the scratch walk
     * with one flush of X, leaving everything else — including the ruler —
     * identical, so the two numbers are directly comparable. */
    int evict_flush = 0;
    long scratch_lines = 32768;        /* 2 MiB worth of device reads */
    /* T2 mode: replace the device-scratch eviction with HOST cache-pressure
     * (stream-read a big buffer from --thrash-cpu). If an inclusive on-die
     * structure on that socket tracks the device, its eviction must
     * back-invalidate the device's copy of X -> host-sourced S->I CLST beat
     * + RESIDENT->EVICTED flip + fast S1 read. A DRAM-resident directory or
     * a dedicated device-sized bridge table is immune. */
    long thrash_mb = 0;
    int  thrash_cpu = 40, thrash_node = 1, thrash_pass = 2;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--ntest")         && i+1 < argc) ntest = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scratch-lines") && i+1 < argc) scratch_lines = atol(argv[++i]);
        else if (!strcmp(argv[i], "--node")          && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--s1-cpu")        && i+1 < argc) s1_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rs-cpu")        && i+1 < argc) rs_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--evict-mode")    && i+1 < argc) {
            const char *v = argv[++i];
            if      (!strcmp(v, "capacity")) evict_flush = 0;
            else if (!strcmp(v, "flush"))    evict_flush = 1;
            else { fprintf(stderr, "--evict-mode capacity|flush\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--seed-hint")     && i+1 < argc) {
            const char *v = argv[++i];
            if      (!strcmp(v, "shared")) seed_hint = SEED_SHARED;
            else if (!strcmp(v, "owned"))  seed_hint = SEED_OWNED;
            else if (!strcmp(v, "dirty"))  seed_hint = SEED_DIRTY;
            else { fprintf(stderr, "--seed-hint shared|owned|dirty\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--ctl-cpu")       && i+1 < argc) ctl_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--clst-log")      && i+1 < argc) clst_log = argv[++i];
        else if (!strcmp(argv[i], "--csv")           && i+1 < argc) csv_path = argv[++i];
        else if (!strcmp(argv[i], "--no-seed")) no_seed = 1;   /* fast-anchor calibration */
        else if (!strcmp(argv[i], "--host-thrash-mb") && i+1 < argc) thrash_mb = atol(argv[++i]);
        else if (!strcmp(argv[i], "--thrash-cpu")     && i+1 < argc) thrash_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--thrash-node")    && i+1 < argc) thrash_node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--thrash-pass")    && i+1 < argc) thrash_pass = atoi(argv[++i]);
        else if (argv[i][0] != '-') bdf = argv[i];
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 2; }
    }
    if (ntest < 1 || ntest > 60) { fprintf(stderr, "--ntest 1..60 (line 63 "
                                   "is the TLB-warm line)\n"); return 2; }

    /* Control thread: BAR MMIO and CLST bookkeeping only, never timed and
     * never a holder -> pin without a ramp. The one timed core (s1_cpu) is
     * ramped inside the loop, at step 4. */
    if (plat_cpu_pin(ctl_cpu) != 0)
        fprintf(stderr, "[warn] pin ctl cpu %d failed\n", ctl_cpu);
    host_timer_calibrate();

    if (check_pcie_command(bdf) != 0) return 1;
    tgen_handle_t h;
    if (tgen_open(&h, bdf) != 0) { fprintf(stderr, "tgen_open failed\n"); return 1; }

    /* Test page: HOST origin on the home node under test. */
    coh_buf_t *buf = coh_alloc(COH_ORIGIN_HOST, -1, PAGE_SIZE, node, &h);
    if (!buf) { fprintf(stderr, "coh_alloc failed\n"); return 1; }
    uint64_t pa_base = (uint64_t)coh_buf_phys(buf);
    char    *va_base = (char *)coh_buf_virt(buf);

    /* T2 thrash buffer (host-side cache pressure on --thrash-node). */
    char *thrash = NULL;
    size_t thrash_bytes = (size_t)thrash_mb * 1024 * 1024;
    if (thrash_mb > 0) {
        scratch_lines = 0;             /* thrash replaces the device scratch */
        thrash = numa_alloc_onnode(thrash_bytes, thrash_node);
        if (!thrash) { fprintf(stderr, "thrash alloc failed\n"); return 1; }
        memset(thrash, 0x3C, thrash_bytes);
    }

    /* Scratch pages for the capacity eviction (must be OUTSIDE the CLST
     * filter = the test page). Fresh per run; the device reads each line
     * exactly once per test, walking forward so lines are never reused. */
    long scratch_total = scratch_lines * ntest;
    long scratch_pages = (scratch_total + 63) / 64;
    uint64_t *spa = NULL;
    plat_buf_t sbuf;
    memset(&sbuf, 0, sizeof(sbuf));
    char *scratch = NULL;
    if (scratch_pages > 0) {
        /* 4 KiB pages, stated explicitly: the device cache is physically
         * indexed, so the page size decides which DCOH sets this eviction
         * walk lands in. (The old code reached the same layout through
         * MADV_NOHUGEPAGE; plat_buf_alloc makes it a named argument and
         * refuses to fall back.) */
        if (plat_buf_alloc(&sbuf, (size_t)scratch_pages * PAGE_SIZE, node,
                           PLAT_PAGE_4K) != 0) {
            fprintf(stderr, "scratch alloc failed\n"); return 1;
        }
        scratch = (char *)sbuf.base;
        spa = malloc((size_t)scratch_pages * sizeof(uint64_t));
        for (long p = 0; p < scratch_pages; p++) {
            spa[p] = plat_virt_to_phys(scratch + (size_t)p * PAGE_SIZE);
            if (!spa[p]) { fprintf(stderr, "scratch v2p failed\n"); return 1; }
        }
        for (size_t off = 0; off < (size_t)scratch_pages * PAGE_SIZE; off += LINE_SIZE)
            _mm_clflush(scratch + off);
        _mm_mfence();
    }

    printf("[stale_bit] bdf=%s node=%d ntest=%d scratch_lines=%ld "
           "test_pa=0x%016lx s1_cpu=%d rs_cpu=%d seed=%s\n",
           bdf, node, ntest, scratch_lines, pa_base, s1_cpu, rs_cpu,
           seed_name(seed_hint));

    ensure_parent_dir(clst_log);
    FILE *cfp = fopen(clst_log, "w");
    FILE *csv = NULL;
    if (csv_path) { ensure_parent_dir(csv_path); csv = fopen(csv_path, "w"); }
    if (csv)
        fprintf(csv, "test,seed_hint,scratch_lines,seed_cyc,evict_beats,"
                     "read_cpu,s1_read_ns,ref_llc_ns,ref_dram_ns,floor_ns,"
                     "probe_cyc,miss_ref_cyc,probe_ratio,probe_ratio_ref,"
                     "resident\n");

    clst_mon_cfg_t mcfg = {
        .bdf = bdf, .filter_addr = pa_base, .filter_size = PAGE_SIZE,
        .filter_noise = 1, .beat_log = cfp,
    };
    clst_mon_t *mon = clst_mon_start(&mcfg);
    if (!mon) { fprintf(stderr, "clst_mon_start failed\n"); return 1; }
    usleep(TRIGGER_US);

    long scratch_next = 0;             /* next unread scratch page */
    tgen_status_t st;

    for (int t = 0; t < ntest; t++) {
        uint64_t pa_x = pa_base + (uint64_t)t * LINE_SIZE;
        volatile uint64_t *va_x = (volatile uint64_t *)(va_base + (size_t)t * LINE_SIZE);

        /* 1. clean start */
        *(volatile uint64_t *)va_x;    /* fault in, then flush */
        _mm_clflush((void *)va_x);
        _mm_mfence();
        usleep(SETTLE_US);
        clst_mark(mon, cfp, t, "seed");

        /* 2. device seed(X), timed: miss reference + sets the bit.
         * --no-seed skips this -> the S1 read becomes the instrument's
         * "device never involved" fast anchor (pure remote DRAM).
         * The hint decides the victim opcode step 3 will have to use:
         *   shared -> device S -> CleanEvictNoData
         *   owned  -> device E -> CleanEvict
         *   dirty  -> device M -> DirtyEvict   (write, then fenced) */
        uint32_t seed_cyc = 0;
        if (!no_seed) {
            if (seed_hint == SEED_DIRTY)
                tgen_run_write_fence_timed(&h, pa_x, 0xD1D1D1D1D1D1D1D1ull,
                                           TGEN_HINT_WR_OWNED, 0, &st, &seed_cyc);
            else
                tgen_run_read_timed(&h, pa_x,
                                    seed_hint == SEED_OWNED ? TGEN_HINT_RD_OWNED
                                                            : TGEN_HINT_RD_SHARED,
                                    0, &st, &seed_cyc);
            if (st != TGEN_STATUS_SUCCESS) {
                fprintf(stderr, "[test %d] seed %s failed: %s\n",
                        t, seed_name(seed_hint), tgen_status_str(st));
                break;
            }
        }
        usleep(SETTLE_US);
        clst_mark(mon, cfp, t, "evict");
        long evict_off = cfp ? ftell(cfp) : 0;

        /* 3b. T2: host cache-pressure on the thrash socket */
        if (thrash) {
            /* Pure background cache pressure: nothing here is timed and this
             * core never holds X, so plat_cpu_pin (no ramp) is the right
             * call. */
            if (plat_cpu_pin(thrash_cpu) != 0)
                fprintf(stderr, "[warn] pin thrash cpu %d failed\n", thrash_cpu);
            volatile uint64_t sum = 0;
            for (int pass = 0; pass < thrash_pass; pass++)
                for (size_t off = 0; off < thrash_bytes; off += LINE_SIZE)
                    sum += *(volatile uint64_t *)(thrash + off);
            (void)sum;
            plat_cpu_pin(ctl_cpu);
        }

        /* 3. eviction. `flush` = one explicit EXT_FLUSH_LINE on X (the IP's
         * targeted retire path); `capacity` = let the IP pick the victim by
         * filling the cache with fresh scratch lines. */
        long fired = 0;
        if (evict_flush) {
            uint32_t fcyc = 0;
            if (tgen_ext_flush_line_timed(&h, pa_x, 0, &st, &fcyc) != 0 ||
                st != TGEN_STATUS_SUCCESS)
                fprintf(stderr, "[test %d] EXT_FLUSH_LINE failed: %s\n",
                        t, tgen_status_str(st));
            else
                fired = 1;
        }
        while (!evict_flush && fired < scratch_lines && scratch_next < scratch_pages) {
            long want = scratch_lines - fired;
            uint32_t n = want >= 64 ? 64 : (uint32_t)want;
            tgen_config_t cfg = {
                .address = spa[scratch_next], .times = n, .stride = LINE_SIZE,
                .cache_hint = TGEN_HINT_RD_SHARED, .is_write = 0, .target_hdm = 0,
            };
            uint32_t cyc;
            if (tgen_run_timed(&h, &cfg, &st, &cyc) != 0 ||
                st != TGEN_STATUS_SUCCESS) {
                fprintf(stderr, "[test %d] scratch read failed at page %ld\n",
                        t, scratch_next);
                break;
            }
            fired += n;
            scratch_next++;
        }
        usleep(SETTLE_US);
        clst_mark(mon, cfp, t, "hostread");
        /* Evict-phase beats were flushed to the log by the mark above;
         * count them through a separate read handle. */
        long evict_beats = -1;
        FILE *rf = cfp ? fopen(clst_log, "r") : NULL;
        if (rf) {
            fseek(rf, evict_off, SEEK_SET);
            char ln[1024];
            evict_beats = 0;
            while (fgets(ln, sizeof(ln), rf))
                if (ln[0] != '#' && ln[0] != '\n') evict_beats++;
            fclose(rf);
        }

        /* 4. THE MEASUREMENT: S1 host load of X.
         * This is THE timed core, so pin and ramp in one call. The returned
         * bracket floor is the validity check for the number below: <= 26 ns
         * is turbo-class, 44+ ns means the core was downclocked and s1_ns is
         * partly P-state, not protocol. */
        /* With --rs-cpu the measured core alternates: even tests read from
         * the device's own socket (LS), odd tests from across UPI (RS). One
         * run then says WHICH socket's LLC the evicted line landed in — a
         * single-core run cannot tell "LLC" from "the near socket's LLC". */
        int read_cpu = (rs_cpu >= 0 && (t & 1)) ? rs_cpu : s1_cpu;
        uint64_t floor_ticks = plat_cpu_pin_and_ramp(read_cpu);
        if (floor_ticks == 0)
            fprintf(stderr, "[warn] pin read cpu %d failed\n", read_cpu);
        else if (host_tsc_to_ns(floor_ticks) > PLAT_CPU_TURBO_FLOOR_NS)
            fprintf(stderr, "[warn] test %d: cpu %d floor %lu ns > %llu ns "
                    "— core downclocked, distrust s1_read\n",
                    t, read_cpu, (unsigned long)host_tsc_to_ns(floor_ticks),
                    (unsigned long long)PLAT_CPU_TURBO_FLOOR_NS);
        /* Warm the DTLB entry for the test page on this core via line 63
         * (reserved — never a test line), so the timed load below doesn't
         * pay a remote page walk on top of the coherence latency. */
        host_op_result_t r;
        volatile uint64_t *va_llcref =
            (volatile uint64_t *)(va_base + LINE_LLCREF  * LINE_SIZE);
        volatile uint64_t *va_dramref =
            (volatile uint64_t *)(va_base + LINE_DRAMREF * LINE_SIZE);
        host_load_cacheable((volatile uint64_t *)(va_base + LINE_TLBWARM * LINE_SIZE), &r);
        /* Both ruler lines are prepared BEFORE the measurement so that the
         * measured load is not preceded by a CLFLUSH storm on its own page. */
        host_load_cacheable(va_llcref, &r);
        _mm_mfence();
        __asm__ __volatile__("cldemote (%0)" :: "r"(va_llcref) : "memory");
        _mm_clflush((void *)va_dramref);
        _mm_mfence();

        host_load_cacheable(va_x, &r);
        uint64_t s1_ns = host_tsc_to_ns(r.latency_ticks);

        /* The in-run ruler, same core, same page, microseconds later. */
        host_load_cacheable(va_dramref, &r);
        uint64_t ref_dram_ns = host_tsc_to_ns(r.latency_ticks);
        host_load_cacheable(va_llcref, &r);
        uint64_t ref_llc_ns  = host_tsc_to_ns(r.latency_ticks);
        uint64_t floor_ns    = host_tsc_to_ns(floor_ticks);
        plat_cpu_pin(ctl_cpu);
        usleep(SETTLE_US);
        clst_mark(mon, cfp, t, "probe");

        /* 5. residency truth: device re-read of X, plus a guaranteed-miss
         * reference on a never-seeded line of the same page, measured at the
         * same point in the run and with the same hint. The seed-based ratio
         * is kept (it is what s_r_insights T1 was read against) but a write
         * seed has no comparable read reference, so the verdict uses the
         * fresh one whenever it is available. */
        uint8_t  phint = seed_probe_hint(seed_hint);
        uint32_t probe_cyc = 0, miss_ref_cyc = 0;
        tgen_run_read_timed(&h, pa_x, phint, 0, &st, &probe_cyc);
        _mm_clflush((void *)(va_base + LINE_MISSREF * LINE_SIZE));
        _mm_mfence();
        tgen_run_read_timed(&h, pa_base + LINE_MISSREF * LINE_SIZE, phint,
                            0, &st, &miss_ref_cyc);
        double ratio     = seed_cyc ? (double)probe_cyc / (double)seed_cyc : 1.0;
        double ratio_ref = miss_ref_cyc ? (double)probe_cyc / (double)miss_ref_cyc : 1.0;
        int resident = (miss_ref_cyc ? ratio_ref : ratio) < HIT_RATIO;
        usleep(SETTLE_US);

        printf("[test %2d] seed=%s/%u cyc  evict_fired=%ld evict_beats=%ld  "
               "cpu%d read=%lu ns [llc %lu / dram %lu / floor %lu]  "
               "probe=%u cyc ratio=%.2f ref=%.2f -> %s\n",
               t, seed_name(seed_hint), seed_cyc, fired, evict_beats,
               read_cpu, (unsigned long)s1_ns, (unsigned long)ref_llc_ns,
               (unsigned long)ref_dram_ns, (unsigned long)floor_ns,
               probe_cyc, ratio, ratio_ref, resident ? "RESIDENT" : "EVICTED");
        if (csv)
            fprintf(csv, "%d,%s,%ld,%u,%ld,%d,%lu,%lu,%lu,%lu,%u,%u,%.3f,%.3f,%d\n",
                    t, seed_name(seed_hint), scratch_lines, seed_cyc, evict_beats,
                    read_cpu, (unsigned long)s1_ns, (unsigned long)ref_llc_ns,
                    (unsigned long)ref_dram_ns, (unsigned long)floor_ns,
                    probe_cyc, miss_ref_cyc, ratio, ratio_ref, resident);
    }

    usleep(SETTLE_US);
    clst_mon_stop(mon);
    if (cfp) fclose(cfp);
    if (csv) fclose(csv);
    coh_free(buf);
    plat_buf_free(&sbuf);
    tgen_close(&h);
    summarize_clst(clst_log);

    printf("\nReading guide: EVICTED + S1_read ~454 ns => stale bit (H2 "
           "confirmed); EVICTED + ~150-180 ns => bit cleared; RESIDENT => "
           "eviction failed, raise --scratch-lines.\n");
    return 0;
}
