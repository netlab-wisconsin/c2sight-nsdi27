/**
 * File: src/experiments/host_directory/hitme_dir_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   STEP 1 of the host-S read-home asymmetry mechanism probe
 *   (doc/closed_issues/host_s_read_home_asymmetry.md). The two production
 *   corners are both device-built and already differ:
 *       S0.S0_S.S1_R  (home S0)  ~119 ns  FAST
 *       S1.S1_S.S0_R  (home S1)  ~154 ns  SLOW
 *   Hypothesis: the FAST corner HitMe-HITS at its home (the device's
 *   construction RdShared left a warm remote-sharer directory entry), the SLOW
 *   corner HitMe-MISSES (device is local to S1 -> tracked in the SF, no
 *   remote-sharer HitMe entry; the S0 reader is the first remote access) ->
 *   the +28 ns is a HitMe-miss DRAM directory fetch.
 *
 *   Measurement: self-contained per-CHA PMON with a FREEZE SHUTTER (the
 *   cha_hash_probe technique). The global PMON freeze (MSR 0x2ff0) keeps the
 *   CHA counters frozen except a tight window around each round's read sweep,
 *   so background (which spikes ~100x above idle during the run and swamps a
 *   socket-wide perf count) contributes only the ~sweep-duration. Counters are
 *   read PER CHA and summed over the HOME socket; each demand read does one
 *   HitMe lookup at its home CHA, so sum/reads ~= 1 lookup/op.
 *
 *   Events (per CHA): hitme_lookup.read 0x5e/0x01, hitme_hit.ex_rds 0x5f/0x01,
 *   hitme_miss.read_or_inv 0x60/0x80, dir_lookup.no_snp 0x53/0x02.
 *
 *   Corner placement (both --corner device):
 *     FAST  S0.S0_S.S1_R : --node 0 --keeper-cpu 0  --read-cpu 32
 *     SLOW  S1.S1_S.S0_R : --node 1 --keeper-cpu 32 --read-cpu 0   (default)
 *
 *   Expect: FAST(home S0) hit/op~1 miss/op~0 ; SLOW(home S1) hit/op~0 miss/op~1.
 *
 *   Usage:
 *     sudo bin/hitme_dir_probe [BDF] [--node 1] [--keeper-cpu 32]
 *          [--read-cpu 0] [--pages 16] [--rounds 32] [--corner device]
 *   Unfreezes the global PMON freeze on exit (so later perf-uncore runs work).
 */

#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <numaif.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "util.h"

#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define MAX_SOCKETS PLAT_CHA_SOCKETS
#define NUM_SLOTS   PLAT_CHA_SLOTS

/* DATA-SOURCE discriminators. LLC_LOOKUP (0x34) needs a state bit (umask[8:15])
 * AND a request filter (umask_ext, ctl[47:32]); reuse T3's validated data-read
 * filter 0x1fc1. SF-state hit (um 0x0e) = the line is in a CORE's cache (keeper
 * L2, snoop-forward); LLC-state hit (um 0xf0) = the line is in the LLC data
 * array (read from LLC). REQ_RD / hitme_lkup are the HA-path indicators
 * (~0 here: the read is SF-resolved, validated against the cold baseline=1/op). */
/* DIRECTORY-activity pass: is the in-memory directory updated on every read,
 * and is it SYMMETRIC between the two corners (-> posted, not the +30 ns)?
 *   dir_update.ha  0x54/0x01 : home writes the directory (add remote sharer)
 *   req_wr_rem     0x50/0x08 : remote-memory write requests (the directory
 *                              sharer-add seen from the reader's socket)
 *   dir_lookup     0x53/0x03 : directory lookups (snp|no_snp)
 *   REQ_RD         0x50/0x03 : HA read requests (data path; ~0 = SF/LLC-resolved) */
/* LLC-STATE split: which coherence state is the line in at the home LLC when the
 * cross-socket read finds it? LLC_LOOKUP (0x34) data-read filter 0x1fc1, state
 * bit per slot. Does the device's LOCAL construction at S1 leave the line in a
 * slower-to-serve state (F/S) vs FAST's E/M? */
#define LLC_DRD_EXT 0x00001fc100000000ULL
/* Event table kept VERBATIM. Two landmines ride along and must not be
 * "corrected" here: (1) LLC_LOOKUP 0x34 counts NOTHING without the request
 * filter in ext umask[57:32] -- LLC_DRD_EXT is that filter, pre-shifted;
 * (2) the state-bit-to-name mapping below is the historical one and the LABELS
 * ARE SCRAMBLED on this part (0x80 is really F, and llc_f is a dead counter
 * because F folds into llc_s). The names reach stdout and downstream parsers,
 * so they stay as they are; keep the scrambled-label mapping above in mind
 * when reading them. */
static const plat_cha_evt_t SLOTS[NUM_SLOTS] = {
    { "LLC_M", 0x34, 0x80, LLC_DRD_EXT },
    { "LLC_E", 0x34, 0x40, LLC_DRD_EXT },
    { "LLC_S", 0x34, 0x20, LLC_DRD_EXT },
    { "LLC_F", 0x34, 0x10, LLC_DRD_EXT },
};
enum { SLOT_M = 0, SLOT_E, SLOT_S, SLOT_F };

/* ---- Pass 2: home-CHA TOR residency (event-5 warm/cold promotion surface) ----
 * A SECOND PMON pass over the SAME warm/cold seeding. The HITME pass above burns
 * all 4 CHA counters, and TOR_OCCUPANCY (0x36) is counter-0-only (SPR Table
 * 2-76), so the residency triple cannot share that pass -> its own pass.
 * Encodings are pmon_msr.h verbatim; occupancy MUST land on ctr0. Same slot
 * layout as PASS_J of src/lat_breakdown/tor_residency_probe.c. The ext field
 * here already carries the <<32 shift (this file's idiom: ctl |= SLOTS[e].ext),
 * so pre-shift the xtra by TOR_XTRA_SHIFT just like LLC_DRD_EXT above. */
#define UNCORE_RATIO_MSR 0x620u   /* UNCORE_RATIO_LIMIT: [6:0] = max ratio (x100 MHz) */
#define NUM_TOR_SLOTS    3
enum { TOR_OCC = 0, TOR_INS, TOR_CLK };
static const plat_cha_evt_t TOR_SLOTS[NUM_TOR_SLOTS] = {
    { "tor_occ", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
      ((uint64_t)TOR_XTRA_IA_MISS_DRD << TOR_XTRA_SHIFT) },   /* ctr0: occupancy */
    { "tor_ins", CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
      ((uint64_t)TOR_XTRA_IA_MISS_DRD << TOR_XTRA_SHIFT) },   /* ctr1: inserts   */
    { "tor_clk", CHA_EV_CLOCKTICKS,    0, 0 },                /* ctr2: uncore clk */
};

/* Per-CHA accumulator across rounds. plat_cha_delta() has already masked to
 * 48 bits and clamped, so a glitched read-back cannot poison the sum. */
typedef int64_t tot_t[MAX_SOCKETS][PLAT_CHA_MAX][NUM_SLOTS];

static plat_cha_t *g_cha = NULL;
static int g_msr_cpu[MAX_SOCKETS] = { -1, -1 };
static int g_nsock = 0;
static int g_ratio_fd = -1;      /* plain MSR fd on the home pkg, for 0x620 */

/* Fold one window's delta into @tot. */
static void accum(tot_t tot, const plat_cha_snap_t *a, const plat_cha_snap_t *b,
                  int nslots)
{
    plat_cha_delta_t d;
    plat_cha_delta(a, b, &d);
    for (int k = 0; k < g_nsock; k++)
        for (int i = 0; i < PLAT_CHA_MAX; i++)
            for (int e = 0; e < nslots; e++)
                tot[k][i][e] += plat_cha_at(&d, k, i, e);
}

/* persistent thrash buffer (evict corner only) */
static char *g_thrash = NULL; static size_t g_thrash_bytes = 0;
static volatile uint64_t g_sink = 0;
static char *ensure_thrash(int node, size_t bytes)
{
    if (g_thrash && g_thrash_bytes >= bytes) return g_thrash;
    char *b = numa_alloc_onnode(bytes, node);
    if (!b) return NULL;
    madvise(b, bytes, MADV_NOHUGEPAGE); memset(b, 0x3C, bytes); mlock(b, bytes);
    g_thrash = b; g_thrash_bytes = bytes; return b;
}

/* ---- Pass 2: re-seed the warm/cold workload, read home-CHA TOR residency ----
 * Re-runs the EXACT construct + read-sweep loop pass 1 uses for this corner, but
 * with the TOR residency triple programmed. Brackets only the read sweep with
 * the freeze shutter (same as pass 1), accumulates per-CHA deltas, then reports
 * the HOME CHA (hottest by filtered TOR inserts on the home socket):
 *   home_tor_occ / home_tor_ins / home_tor_clk and
 *   R_home_ns = (occ / ins) x (1 / uncore_GHz).
 * The uncore period is taken from MSR 0x620 (max ratio x 100 MHz) so it is exact
 * and DVFS-independent. Warm phase = --corner device (HitMe-hit at home); cold
 * phase = --corner evict/baseline (HitMe-miss -> DRAM dir fetch). Run both
 * corners to get the event-5 warm-vs-cold residency cut. */
static void pass2_tor(const char *corner, int use_dev, int is_base,
                      tgen_handle_t *h, char *buf, const uint64_t *pa,
                      unsigned pages, unsigned rounds, unsigned nlines,
                      int keeper_cpu, int cosharer_cpu, int read_cpu,
                      int home_pkg, unsigned thrash_mb)
{
    /* Occupancy MUST be slot 0 (TOR_OCCUPANCY is counter-0-only on SPR); slot 3
     * stays unprogrammed, which plat_cha_program writes as a hard 0. */
    plat_cha_program(g_cha, TOR_SLOTS, NUM_TOR_SLOTS);
    for (int s = 0; s < g_nsock; s++)
        printf("[hitme/tor] S%d active_chas=%d\n", s, plat_cha_nactive(g_cha, s));

    long long pf_orig = plat_cpu_prefetch_disable(read_cpu);
    unsigned step = (nlines * 5) / 8 | 1;
    size_t tb = (size_t)thrash_mb * 1024 * 1024;
    host_op_result_t r;

    tot_t tot; memset(tot, 0, sizeof(tot));
    plat_cha_snap_t a, b;

    for (unsigned rd = 0; rd < rounds; rd++) {
        char *rbuf = buf + (size_t)rd * pages * PAGE_SIZE;
        unsigned base = rd * pages; int fail = 0;

        /* ---- construct (shutter CLOSED / frozen), identical to pass 1 ---- */
        if (is_base) {
            for (unsigned L = 0; L < nlines; L++)
                _mm_clflush((void *)(rbuf + (size_t)L*LINE_SIZE));
            _mm_mfence();
            goto do_read;
        }
        if (plat_cpu_pin(keeper_cpu) != 0) fprintf(stderr, "[warn] pin keeper\n");
        for (unsigned L = 0; L < nlines; L++)
            host_load_cacheable((volatile uint64_t *)(rbuf + (size_t)L*LINE_SIZE), &r);
        _mm_mfence();
        if (use_dev) {
            for (unsigned p = 0; p < pages && !fail; p++) {
                tgen_status_t st;
                if (tgen_run_read(h, pa[base+p], PAGE_SIZE/LINE_SIZE, LINE_SIZE,
                                  TGEN_HINT_RD_SHARED, 0, &st) || st != TGEN_STATUS_SUCCESS) {
                    fprintf(stderr, "rdshared r%u p%u (%s)\n", rd, p, tgen_status_str(st)); fail = 1; }
            }
            for (unsigned L = 0; L < nlines && !fail; L++) {
                tgen_status_t st;
                uint64_t pl = pa[base + L/(PAGE_SIZE/LINE_SIZE)]
                            + (uint64_t)(L%(PAGE_SIZE/LINE_SIZE))*LINE_SIZE;
                if (tgen_ext_flush_line(h, pl, 0, &st) || st != TGEN_STATUS_SUCCESS) {
                    fprintf(stderr, "flush r%u L%u (%s)\n", rd, L, tgen_status_str(st)); fail = 1; }
            }
            _mm_mfence();
        } else {
            if (plat_cpu_pin(cosharer_cpu) != 0) fprintf(stderr, "[warn] pin cosharer\n");
            for (unsigned L = 0; L < nlines; L++)
                host_load_cacheable((volatile uint64_t *)(rbuf + (size_t)L*LINE_SIZE), &r);
            _mm_mfence();
            volatile uint64_t s = 0;
            for (size_t o = 0; o < tb; o += LINE_SIZE) s += *(volatile uint64_t *)(g_thrash + o);
            g_sink += s; _mm_mfence();
        }
        if (fail) break;

    do_read:
        if (plat_cpu_pin(read_cpu) != 0) fprintf(stderr, "[warn] pin reader\n");
        (void)plat_cpu_ramp();                 /* ramp reader clock (frozen, uncounted) */

        /* ---- read sweep (shutter OPEN, tight window) ---- */
        plat_cha_snap(g_cha, &a);
        plat_cha_shutter(g_cha, 0);
        for (unsigned i = 0; i < nlines; i++) {
            unsigned idx = (unsigned)(((uint64_t)i * step) % nlines);
            host_load_cacheable((volatile uint64_t *)(rbuf + (size_t)idx*LINE_SIZE), &r);
        }
        plat_cha_shutter(g_cha, 1);
        plat_cha_snap(g_cha, &b);
        accum(tot, &a, &b, NUM_TOR_SLOTS);
    }
    plat_cpu_prefetch_restore(read_cpu, pf_orig);

    /* uncore period from MSR 0x620 (configured MAX ratio x 100 MHz) on the home
     * socket. Exact only when the uncore is frequency-pinned (the bucket runs pin
     * it); if it can DVFS below the cap, read the running ratio from MSR 0x621
     * (UNCORE_PERF_STATUS [6:0]) or self-calibrate from home_tor_clk / wall. */
    uint64_t ratio = read_msr(g_ratio_fd, UNCORE_RATIO_MSR) & 0x7full;
    double uncore_ghz = (double)ratio * 0.1;
    double period_ns  = uncore_ghz > 0 ? 1.0 / uncore_ghz : 0.0;

    /* HOME CHA = hottest by filtered TOR inserts on the home socket. An
     * inactive slice contributes an exact 0, so it can never win. */
    int hot = -1; int64_t bv = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++)
        if (hot < 0 || tot[home_pkg][i][TOR_INS] > bv) { hot = i; bv = tot[home_pkg][i][TOR_INS]; }

    unsigned reads = nlines * rounds;
    printf("\n[hitme/tor] corner=%s  phase=%s  uncore=%.2f GHz (ratio %lu, MSR 0x620)\n",
           corner, use_dev ? "warm(device,HitMe-hit)" : "cold(HitMe-miss)",
           uncore_ghz, (unsigned long)ratio);
    if (hot < 0) { printf("  no active home CHA\n"); return; }
    uint64_t occ = (uint64_t)tot[home_pkg][hot][TOR_OCC];
    uint64_t ins = (uint64_t)tot[home_pkg][hot][TOR_INS];
    uint64_t clk = (uint64_t)tot[home_pkg][hot][TOR_CLK];
    double r_home_ns = (ins > 0 && period_ns > 0)
                       ? (double)occ / (double)ins * period_ns : 0.0;
    printf("  S%d (HOME) cha%02d: home_tor_occ=%lu home_tor_ins=%lu home_tor_clk=%lu\n",
           home_pkg, hot, (unsigned long)occ, (unsigned long)ins, (unsigned long)clk);
    printf("  R_home_ns = (occ/ins) x (1/uncore_GHz) = %.1f ns  (ins/op=%.3f)\n",
           r_home_ns, reads ? (double)ins / (double)reads : 0.0);
}

int main(int argc, char *argv[])
{
    const char *bdf = "0000:bd:00.1";
    const char *corner = "device";
    unsigned pages = 16, rounds = 32, thrash_mb = 64;
    int node = 1, keeper_cpu = 32, read_cpu = 0;

    for (int i = 1; i < argc; i++) {
        if      (argv[i][0] != '-' && i == 1) bdf = argv[i];
        else if (!strcmp(argv[i], "--corner")     && i+1 < argc) corner = argv[++i];
        else if (!strcmp(argv[i], "--node")       && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--keeper-cpu")  && i+1 < argc) keeper_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--read-cpu")    && i+1 < argc) read_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pages")       && i+1 < argc) pages = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rounds")      && i+1 < argc) rounds = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--thrash-mb")   && i+1 < argc) thrash_mb = (unsigned)atoi(argv[++i]);
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 1; }
    }
    int use_dev = !strcmp(corner, "device");
    int is_base = !strcmp(corner, "baseline");   /* Invalid lines, no construct: REQ_RD control */
    if (!use_dev && !is_base && strcmp(corner, "evict")) {
        fprintf(stderr, "--corner device|evict|baseline\n"); return 1; }
    if (rounds < 1) rounds = 1;
    if (node < 0 || node > 1) { fprintf(stderr, "--node must be 0 or 1 (home socket)\n"); return 1; }
    int home_pkg = node;
    int cosharer_cpu = read_cpu, cosharer_node = numa_node_of_cpu(read_cpu);

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return 1; }
    host_timer_calibrate();

    /* One CHA-PMON owner per process: plat_cha_open() takes the per-package MSR
     * fds (package-scoped register space, so any cpu OF THAT package works). */
    int fd_cpus[MAX_SOCKETS] = { plat_cpu_first_of_pkg(0), plat_cpu_first_of_pkg(1) };
    g_nsock = (fd_cpus[1] >= 0) ? 2 : 1;
    g_cha = plat_cha_open(g_nsock);
    if (!g_cha) {
        fprintf(stderr, "open msr cpu%d failed (sudo? modprobe msr?)\n", fd_cpus[0]);
        return 1;
    }
    for (int pkg = 0; pkg < g_nsock; pkg++) g_msr_cpu[pkg] = fd_cpus[pkg];
    if (g_nsock <= home_pkg) { fprintf(stderr, "home pkg %d not present\n", home_pkg); return 1; }
    /* A second, plain fd on the home package: pass 2 reads UNCORE_RATIO_LIMIT
     * (0x620), which is a power-control MSR and not part of the CHA PMON API. */
    if (open_msr_fd(&g_ratio_fd, (uint32_t)fd_cpus[home_pkg]) != 0) {
        fprintf(stderr, "open msr cpu%d failed (sudo? modprobe msr?)\n", fd_cpus[home_pkg]);
        return 1;
    }
    plat_cha_program(g_cha, SLOTS, NUM_SLOTS);
    for (int s = 0; s < g_nsock; s++)
        printf("[hitme] S%d msr_cpu=%d active_chas=%d\n", s, g_msr_cpu[s],
               plat_cha_nactive(g_cha, s));

    size_t bytes = (size_t)rounds * pages * PAGE_SIZE;
    unsigned nlines = pages * (PAGE_SIZE / LINE_SIZE);
    char *buf = numa_alloc_onnode(bytes, node);
    if (!buf) { fprintf(stderr, "numa_alloc_onnode failed\n"); return 1; }
    madvise(buf, bytes, MADV_NOHUGEPAGE); memset(buf, 0x77, bytes); mlock(buf, bytes);
    unsigned npages_total = rounds * pages;
    uint64_t *pa = malloc((size_t)npages_total * sizeof(uint64_t));
    for (unsigned p = 0; p < npages_total; p++) {
        pa[p] = virt_to_phys(buf + (size_t)p * PAGE_SIZE);
        if (!pa[p]) { fprintf(stderr, "virt_to_phys failed\n"); return 1; }
    }
    for (size_t off = 0; off < bytes; off += LINE_SIZE) _mm_clflush(buf + off);
    _mm_mfence();

    tgen_handle_t h; int tgen_open_ok = 0;
    if (use_dev) {
        if (check_pcie_command(bdf) != 0) return 1;
        if (tgen_open(&h, bdf) != 0) { fprintf(stderr, "tgen_open failed\n"); return 1; }
        tgen_open_ok = 1;
    } else if (!ensure_thrash(cosharer_node, (size_t)thrash_mb*1024*1024)) {
        fprintf(stderr, "thrash alloc failed\n"); return 1;
    }

    int got_node = -1;
    get_mempolicy(&got_node, NULL, 0, buf, MPOL_F_NODE | MPOL_F_ADDR);
    printf("[hitme] corner=%s home=S%d(node %d,got %d) keeper_cpu=%d read_cpu=%d "
           "pages=%u rounds=%u reads=%u\n", corner, home_pkg, node, got_node,
           keeper_cpu, read_cpu, pages, rounds, nlines * rounds);

    long long pf_orig = plat_cpu_prefetch_disable(read_cpu);
    uint64_t *ticks = malloc((size_t)nlines * rounds * sizeof(uint64_t));
    unsigned step = (nlines * 5) / 8 | 1, fired = 0;
    host_op_result_t r;
    size_t tb = (size_t)thrash_mb * 1024 * 1024;

    tot_t tot; memset(tot, 0, sizeof(tot));
    plat_cha_snap_t a, b;

    for (unsigned rd = 0; rd < rounds; rd++) {
        char *rbuf = buf + (size_t)rd * pages * PAGE_SIZE;
        unsigned base = rd * pages; int fail = 0;

        /* ---- construct (shutter CLOSED / frozen) ---- */
        if (is_base) {
            /* baseline: lines stay Invalid (clflush'd at start); reader reads
             * cold -> request MUST reach the home HA -> REQ_RD ~1/op control. */
            for (unsigned L = 0; L < nlines; L++)
                _mm_clflush((void *)(rbuf + (size_t)L*LINE_SIZE));
            _mm_mfence();
            goto do_read;
        }
        if (plat_cpu_pin(keeper_cpu) != 0) fprintf(stderr, "[warn] pin keeper\n");
        for (unsigned L = 0; L < nlines; L++)
            host_load_cacheable((volatile uint64_t *)(rbuf + (size_t)L*LINE_SIZE), &r);
        _mm_mfence();
        if (use_dev) {
            for (unsigned p = 0; p < pages && !fail; p++) {
                tgen_status_t st;
                if (tgen_run_read(&h, pa[base+p], PAGE_SIZE/LINE_SIZE, LINE_SIZE,
                                  TGEN_HINT_RD_SHARED, 0, &st) || st != TGEN_STATUS_SUCCESS) {
                    fprintf(stderr, "rdshared r%u p%u (%s)\n", rd, p, tgen_status_str(st)); fail = 1; }
            }
            for (unsigned L = 0; L < nlines && !fail; L++) {
                tgen_status_t st;
                uint64_t pl = pa[base + L/(PAGE_SIZE/LINE_SIZE)]
                            + (uint64_t)(L%(PAGE_SIZE/LINE_SIZE))*LINE_SIZE;
                if (tgen_ext_flush_line(&h, pl, 0, &st) || st != TGEN_STATUS_SUCCESS) {
                    fprintf(stderr, "flush r%u L%u (%s)\n", rd, L, tgen_status_str(st)); fail = 1; }
            }
            _mm_mfence();
        } else {
            if (plat_cpu_pin(cosharer_cpu) != 0) fprintf(stderr, "[warn] pin cosharer\n");
            for (unsigned L = 0; L < nlines; L++)
                host_load_cacheable((volatile uint64_t *)(rbuf + (size_t)L*LINE_SIZE), &r);
            _mm_mfence();
            volatile uint64_t s = 0;
            for (size_t o = 0; o < tb; o += LINE_SIZE) s += *(volatile uint64_t *)(g_thrash + o);
            g_sink += s; _mm_mfence();
        }
        if (fail) break;

    do_read:
        if (plat_cpu_pin(read_cpu) != 0) fprintf(stderr, "[warn] pin reader\n");
        (void)plat_cpu_ramp();                 /* ramp reader clock (frozen, uncounted) */

        /* ---- read sweep (shutter OPEN, tight window) ---- */
        plat_cha_snap(g_cha, &a);
        plat_cha_shutter(g_cha, 0);
        for (unsigned i = 0; i < nlines; i++) {
            unsigned idx = (unsigned)(((uint64_t)i * step) % nlines);
            host_load_cacheable((volatile uint64_t *)(rbuf + (size_t)idx*LINE_SIZE), &r);
            ticks[fired++] = r.latency_ticks;
        }
        plat_cha_shutter(g_cha, 1);
        plat_cha_snap(g_cha, &b);
        accum(tot, &a, &b, NUM_SLOTS);
    }
    plat_cpu_prefetch_restore(read_cpu, pf_orig);

    /* ---- report: sum over HOME-socket CHAs, per op ---- */
    plat_dist_t dist; plat_dist_u64(ticks, fired, &dist);
    uint64_t med = host_tsc_to_ns((uint64_t)dist.p50);
    uint64_t p25 = host_tsc_to_ns((uint64_t)dist.p25);
    uint64_t p75 = host_tsc_to_ns((uint64_t)dist.p75);

    printf("\n[hitme] corner=%s  reads=%u  median_ns=%lu [%lu,%lu]\n",
           corner, fired, (unsigned long)med, (unsigned long)p25, (unsigned long)p75);
    for (int k = 0; k < g_nsock; k++) {
        uint64_t sum[NUM_SLOTS] = {0};
        for (int i = 0; i < PLAT_CHA_MAX; i++)
            for (int e = 0; e < NUM_SLOTS; e++) sum[e] += (uint64_t)tot[k][i][e];
        printf("  S%d%s sum:", k, k == home_pkg ? " (HOME)" : "        ");
        for (int e = 0; e < NUM_SLOTS; e++)
            printf("  %s=%lu", SLOTS[e].name, (unsigned long)sum[e]);
        printf("\n  S%d%s /op:", k, k == home_pkg ? " (HOME)" : "        ");
        for (int e = 0; e < NUM_SLOTS; e++)
            printf("  %s=%.3f", SLOTS[e].name, fired ? (double)sum[e]/fired : 0.0);
        printf("\n");
    }
    printf("[hitme] expect FAST(home S0): hit~1 miss~0 ; SLOW(home S1): hit~0 miss~1\n");

    /* ---- Pass 2: home-CHA TOR residency over the same warm/cold seeding ----
     * Re-seeds + re-reads with the residency triple programmed (the HITME pass
     * above is left untouched). */
    pass2_tor(corner, use_dev, is_base, tgen_open_ok ? &h : NULL, buf, pa,
              pages, rounds, nlines, keeper_cpu, cosharer_cpu, read_cpu,
              home_pkg, thrash_mb);

    /* plat_cha_close() restores the uncore ratio AND re-opens the shutter: a
     * process that exits with the global freeze bit set silently zeroes every
     * uncore counter on the box for every later tool. */
    plat_cha_close(g_cha); g_cha = NULL;
    if (g_ratio_fd >= 0) close(g_ratio_fd);
    if (tgen_open_ok) tgen_close(&h);
    munlock(buf, bytes); numa_free(buf, bytes);
    if (g_thrash) { munlock(g_thrash, g_thrash_bytes); numa_free(g_thrash, g_thrash_bytes); }
    free(pa); free(ticks);
    return 0;
}
