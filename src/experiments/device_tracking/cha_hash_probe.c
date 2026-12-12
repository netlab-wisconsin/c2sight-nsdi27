/**
 * File: src/experiments/device_tracking/cha_hash_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Is the PA->CHA hash the same for device-originated (CXL.cache D2H)
 *   requests as for host-core requests? Equivalently: does the SF entry that
 *   tracks a device-held line live in the same CHA slice a host core would
 *   use for that PA?
 *
 *   Method: each CHA is its own PMON unit (MSR base 0x2000, stride 0x10), so
 *   instead of summing a socket (what cha_mon does) we read every CHA's
 *   counters individually. Run K identical accesses to one line; exactly one
 *   CHA per socket should show delta ~= K. That index is cha[PA] for that
 *   requester. Three measurements per line:
 *
 *     M1 (host hash, both sockets): pinned-core load+CLFLUSH loop, K iters.
 *        TOR_INSERTS.IA / REQUESTS.READS light the looping core's
 *        local-socket CHA. Run once from an S0 core and once from an S1
 *        core — each socket applies its own hash to every PA.
 *     M2 (device request path): tgen RD_NC (RdCurr) burst to the same PA.
 *        RdCurr never allocates in the DCOH, so every beat crosses the link
 *        and reaches the home CHA -> REQUESTS.READS lights it.
 *     M3 (SF-entry location, the decisive one): rounds of
 *        CLFLUSH -> device RD_SHARED (device takes S, SF entry allocated)
 *        -> host store (RFO -> SF hit -> SnpInv to device). The CHA that
 *        SENDS the snoop (SNOOPS_SENT) is the CHA holding the tracking
 *        entry. A control arm runs the identical rounds WITHOUT the device
 *        read (store hits an Invalid line -> no device snoop); the
 *        test-minus-control SNP_SENT difference isolates the device snoop.
 *
 *   Noise control — the freeze shutter: a single store emits ONE snoop, far
 *   below ambient SNOOPS_SENT. So the global PMON freeze (MSR 0x2ff0) is
 *   used as a shutter: counters stay FROZEN at all times except inside a
 *   ~10 us window around the operation under test (unfreeze -> op -> mfence
 *   -> freeze). Snapshots then read frozen counters at leisure. Setup work
 *   (CLFLUSH, tgen MMIO, sched_setaffinity, CLST polling) happens with the
 *   shutter closed and contributes nothing.
 *
 *   CLST h2d sanity (line 0 only): a few uncounted rounds with the CLST
 *   monitor running confirm the M3 store-snoops really reach the device
 *   (expect h2d ~= rounds). The monitor is stopped before any counted work
 *   (its MMIO polling is a noise source).
 *
 *   Known-answer test (no FPGA needed): --mode host with nlines >= 2 must
 *   light one distinct hot CHA per line, REQ_RD delta ~= K, runner-up << K.
 *   If two lines light the SAME CHA every time, the per-CHA readout is
 *   broken (counting socket-wide), not the hash.
 *
 *   Usage:
 *     sudo bin/cha_hash_probe [BDF] [--mode host|dev|sf|all] [--nlines 8]
 *          [--node 0] [--cpu-s0 1] [--cpu-s1 auto] [--k 20000] [--kdev 2000]
 *          [--rounds 100] [--csv P] [--clst-log P]
 *
 *   Unlike cha_mon, this tool UNFREEZES the global PMON freeze on exit, so
 *   it does not break later perf-uncore runs.
 */

#include <errno.h>
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "device/avmm.h"
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "util.h"

#define DEFAULT_BDF "0000:bd:00.1"
#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define MAX_SOCKETS 2
#define NUM_SLOTS   4
#define CLST_SANITY_ROUNDS 5

/* Counter slots. TOR_INSERTS.IA / SNOOPS_SENT.ALL / DIR_LOOKUP.SNP encodings
 * are the ones src/cha_mon.c cross-checked against `perf stat -vv`;
 * REQUESTS.READS uses plain umask bits (no ext), ref #639667 Table 2-99.
 * Carried over VERBATIM into the plat_cha_evt_t table — .umask_ext is the
 * already-shifted [63:32] field, which is exactly what the old `ext` column
 * held (TOR_INSERTS.IA needs its request filter up there or it counts
 * nothing). */
static const plat_cha_evt_t EVTS[NUM_SLOTS] = {
    { "TOR_IA",   CHA_EV_TOR_INSERTS, 0x01, 0x00c001ff00000000ULL },
    { "REQ_RD",   CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS,       0 },
    { "SNP_SENT", CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "DIR_LKP",  CHA_EV_DIR_LOOKUP,  0x01,                            0 },
};
enum { SLOT_TOR_IA = 0, SLOT_REQ_RD, SLOT_SNP_SENT, SLOT_DIR_LKP };

/* Programming, snapshotting and differencing all go through plat_pmon_cha —
 * which is where the 48-bit mask + negative clamp now live (this file's old
 * delta_set() subtracted raw 64-bit read-backs, and a single glitched read
 * above bit 47 poisoned a whole per-CHA figure). */
static plat_cha_t *g_cha = NULL;

/* ------ freeze shutter -------------------------------------------- *
 *
 * DELIBERATE LOCAL EXCEPTION to R4. plat_cha_shutter() freezes EVERY open
 * socket through fds that plat_cha_open() placed on the first cpu of each
 * package. This probe needs neither of those things:
 *
 *   - It must freeze ONE socket at a time (m3_round's @shutter_sock). The M3
 *     signal is a single snoop per round; freezing the other socket too would
 *     add its counting window to the noise budget for free.
 *   - The freeze write must execute ON THE CPU THE STORE RUNS ON. A write to
 *     /dev/cpu/N/msr from a different cpu goes through smp_call_function, and
 *     that IPI's shared cachelines ping-pong once per round — which is enough
 *     to swamp a 1-snoop/round signal. That is why --cpu-s0/--cpu-s1 name the
 *     msr cpus, and why the fds below are opened on THOSE cpus rather than on
 *     first-cpu-of-package.
 *
 * So this file keeps its own pair of MSR fds for the shutter only. Everything
 * else (program / snap / delta) is plat_pmon_cha. MSR 0x2ff0 and the CHA boxes
 * are package-scoped, so the two fd sets address the same hardware. */
static int g_shutter_fd[MAX_SOCKETS] = { -1, -1 };
static int g_msr_cpu[MAX_SOCKETS] = { -1, -1 };
static int g_nsock = 0;

/* plat_pmon_cha exposes the COUNT of active CHAs (plat_cha_nactive) but not
 * the per-slice map that hot_cha()/dump_csv() need to skip absent slices. Re-
 * derive it with the same control read-back plat_cha_program() uses: an absent
 * or disabled slice reads its slot-0 control back as 0. Without this, an
 * inactive CHA's zero would win the argmax over a residual (test-minus-control)
 * column whose real entries are all negative. */
static int g_cha_active[MAX_SOCKETS][PLAT_CHA_MAX];

static void scan_active_chas(void)
{
    for (int s = 0; s < g_nsock; s++)
        for (int i = 0; i < PLAT_CHA_MAX; i++) {
            uint32_t base = CHA_PMON_MSR_ADDR_BASE
                          + (uint32_t)i * CHA_PMON_MSR_STRIDE;
            g_cha_active[s][i] =
                (read_msr(g_shutter_fd[s], base + CHA_CTRL_OFFSET) != 0);
        }
}

/* Plain writes (the documented clear is `wrmsr 0x2ff0 0`); RMW would add a
 * read to the window for no benefit — the register holds only the FRZ bit. */
static void shutter_open(void)
{
    for (int s = 0; s < g_nsock; s++)
        write_msr(g_shutter_fd[s], PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
}

static void shutter_close(void)
{
    for (int s = 0; s < g_nsock; s++)
        write_msr(g_shutter_fd[s], PMON_GBL_CTL_FRZ_ALL_ADDR,
                  PMON_GBL_CTL_FRZ_ALL_MASK);
}

/* ------ per-CHA readout -------------------------------------------- */

/* out = t - c. Kept local (not plat_cha_delta) because this is a difference of
 * two already-differenced windows: the test-minus-control residual is MEANT to
 * go negative, so it must not be clamped. */
static void delta_sub(plat_cha_delta_t *out, const plat_cha_delta_t *t,
                      const plat_cha_delta_t *c)
{
    for (int k = 0; k < MAX_SOCKETS; k++)
        for (int i = 0; i < PLAT_CHA_MAX; i++)
            for (int e = 0; e < NUM_SLOTS; e++)
                out->d[k][i][e] = t->d[k][i][e] - c->d[k][i][e];
}

typedef struct { int cha; int64_t d; int cha2; int64_t d2; } hot_t;

static hot_t hot_cha(const plat_cha_delta_t *d, int sock, int slot)
{
    hot_t h = { -1, 0, -1, 0 };
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        if (!g_cha_active[sock][i]) continue;
        int64_t v = plat_cha_at(d, sock, i, slot);
        if (h.cha < 0 || v > h.d) { h.cha2 = h.cha; h.d2 = h.d; h.cha = i; h.d = v; }
        else if (h.cha2 < 0 || v > h.d2) { h.cha2 = i; h.d2 = v; }
    }
    return h;
}

static void report(const char *meas, const plat_cha_delta_t *d)
{
    for (int k = 0; k < g_nsock; k++) {
        printf("    %-7s S%d:", meas, k);
        for (int e = 0; e < NUM_SLOTS; e++) {
            hot_t h = hot_cha(d, k, e);
            printf("  %s cha%02d d=%-7ld(2nd cha%02d d=%ld)",
                   EVTS[e].name, h.cha, (long)h.d, h.cha2, (long)h.d2);
        }
        printf("\n");
    }
}

static void dump_csv(FILE *csv, const char *meas, int line, uint64_t pa,
                     const plat_cha_delta_t *d)
{
    if (!csv) return;
    for (int k = 0; k < g_nsock; k++)
        for (int i = 0; i < PLAT_CHA_MAX; i++) {
            if (!g_cha_active[k][i]) continue;
            fprintf(csv, "%s,%d,0x%lx,%d,%d,%ld,%ld,%ld,%ld\n",
                    meas, line, (unsigned long)pa, k, i,
                    (long)plat_cha_at(d, k, i, SLOT_TOR_IA),
                    (long)plat_cha_at(d, k, i, SLOT_REQ_RD),
                    (long)plat_cha_at(d, k, i, SLOT_SNP_SENT),
                    (long)plat_cha_at(d, k, i, SLOT_DIR_LKP));
        }
}

/* ------ measurement bodies ---------------------------------------- */

static void m1_host_loop(volatile uint64_t *va, int k)
{
    for (int i = 0; i < k; i++) {
        (void)*va;
        _mm_clflush((void *)va);
        _mm_mfence();
    }
}

/* One M3 round. The device takes a line S, then the host stores to @va.
 * Test arm: the device reads THE line under test -> the store's RFO hits
 * the SF entry -> SnpInv. Control arm: the device reads @pa_dummy (another
 * line in the same page) -> the store hits an Invalid line, no device
 * snoop, but every other per-round side effect (tgen MMIO, CLFLUSH) is
 * identical. Only the store sits inside the shutter window.
 *
 * @shutter_sock >= 0 freezes/unfreezes ONLY that socket, and the caller
 * must be pinned to the cpu backing that socket's msr fd: a local
 * /dev/cpu/N/msr write needs no IPI, and the repeated syscall path runs on
 * warm core-private kernel lines -> near-zero coherence noise per round.
 * (Cross-socket freeze writes IPI between cpus every round; the shared
 * smp_call cachelines ping-pong and swamp the 1-snoop/round signal.)
 * @shutter_sock < 0 opens both sockets (used by the uncounted CLST
 * sanity rounds, where counters do not matter). */
static int m3_round(tgen_handle_t *h, volatile uint64_t *va, uint64_t pa,
                    int armed, uint64_t pa_dummy, int shutter_sock,
                    uint64_t val)
{
    tgen_status_t st;
    _mm_clflush((void *)va);
    _mm_mfence();
    if (tgen_rd_shared(h, armed ? pa : pa_dummy, 0, &st) != 0 ||
        st != TGEN_STATUS_SUCCESS) {
        fprintf(stderr, "RD_SHARED failed: %s\n", tgen_status_str(st));
        return -1;
    }
    usleep(200);
    if (shutter_sock >= 0)
        write_msr(g_shutter_fd[shutter_sock], PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
    else
        shutter_open();
    *va = val;
    _mm_mfence();
    if (shutter_sock >= 0)
        write_msr(g_shutter_fd[shutter_sock], PMON_GBL_CTL_FRZ_ALL_ADDR,
                  PMON_GBL_CTL_FRZ_ALL_MASK);
    else
        shutter_close();
    return 0;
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

int main(int argc, char **argv)
{
    const char *bdf = DEFAULT_BDF;
    const char *mode = "all";
    const char *csv_path = NULL;
    const char *clst_log = "log/cha_hash_probe.clst";
    int nlines = 8, node = 0, cpu_s0 = 1, cpu_s1 = -1;
    int k = 20000, kdev = 2000, rounds = 100;
    const char *origin = "host";

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--mode")     && i+1 < argc) mode = argv[++i];
        else if (!strcmp(argv[i], "--nlines")   && i+1 < argc) nlines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node")     && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-s0")   && i+1 < argc) cpu_s0 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-s1")   && i+1 < argc) cpu_s1 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--k")        && i+1 < argc) k = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--kdev")     && i+1 < argc) kdev = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rounds")   && i+1 < argc) rounds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--csv")      && i+1 < argc) csv_path = argv[++i];
        else if (!strcmp(argv[i], "--clst-log") && i+1 < argc) clst_log = argv[++i];
        else if (!strcmp(argv[i], "--origin")   && i+1 < argc) origin = argv[++i];
        else if (argv[i][0] != '-') bdf = argv[i];
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 2; }
    }
    int do_host = !strcmp(mode, "all") || !strcmp(mode, "host");
    int do_dev  = !strcmp(mode, "all") || !strcmp(mode, "dev");
    int do_sf   = !strcmp(mode, "all") || !strcmp(mode, "sf");
    if (!do_host && !do_dev && !do_sf) {
        fprintf(stderr, "--mode must be host|dev|sf|all\n"); return 2;
    }
    int is_hdm = !strcmp(origin, "hdm");
    if (!is_hdm && strcmp(origin, "host")) {
        fprintf(stderr, "--origin must be host|hdm\n"); return 2;
    }
    /* target_hdm is MANDATORY for an HDM PA (a wrong a{r,w}user[5] wedges the
     * DCOH MSHR; only a power cycle recovers). It is derived from --origin and
     * never passed separately, so the two cannot disagree. */
    int target_hdm = is_hdm;
    if (is_hdm && node != 2) {
        fprintf(stderr, "--origin hdm needs --node 2 (the device HDM node on this rig)\n");
        return 2;
    }
    if (nlines < 1 || nlines > (int)(PAGE_SIZE / LINE_SIZE)) {
        fprintf(stderr, "--nlines 1..%u\n", PAGE_SIZE / LINE_SIZE); return 2;
    }
    int need_fpga = do_dev || do_sf;

    /* One shutter MSR fd per package, opened on the SAME cpus the measurement
     * loops pin to (cpu_s0/cpu_s1) — M3's per-socket shutter writes are
     * then local (no cross-cpu IPI inside the counting window). See the
     * "freeze shutter" comment above for why these are not plat_cha's fds. */
    if (cpu_s1 < 0) {
        int f1 = plat_cpu_first_of_pkg(1);
        if (f1 >= 0) cpu_s1 = f1 + 1;
    }
    int fd_cpus[MAX_SOCKETS] = { cpu_s0, cpu_s1 };
    for (int pkg = 0; pkg < MAX_SOCKETS; pkg++) {
        if (fd_cpus[pkg] < 0) break;
        if (plat_cpu_pkg(fd_cpus[pkg]) != pkg) {
            fprintf(stderr, "cpu %d is not on package %d\n", fd_cpus[pkg], pkg);
            return 2;
        }
        if (open_msr_fd(&g_shutter_fd[pkg], (uint32_t)fd_cpus[pkg]) != 0) {
            fprintf(stderr, "open msr cpu%d failed (sudo? modprobe msr?)\n",
                    fd_cpus[pkg]);
            return 1;
        }
        g_msr_cpu[pkg] = fd_cpus[pkg];
        g_nsock = pkg + 1;
    }
    if (g_nsock == 0) { fprintf(stderr, "no sockets found\n"); return 1; }
    int ctl_cpu = cpu_s0;

    /* plat_cha_program() freezes first, resets, writes the four controls and
     * returns with the shutter still CLOSED — the same contract the old
     * program_socket_chas() had. */
    g_cha = plat_cha_open(g_nsock);
    if (!g_cha) {
        fprintf(stderr, "plat_cha_open failed (sudo? modprobe msr?)\n");
        return 1;
    }
    if (plat_cha_program(g_cha, EVTS, NUM_SLOTS) < 0) {
        fprintf(stderr, "plat_cha_program failed\n");
        return 1;
    }
    scan_active_chas();
    for (int s = 0; s < g_nsock; s++)
        printf("[cha_hash] S%d msr_cpu=%d active_chas=%d\n",
               s, g_msr_cpu[s], plat_cha_nactive(g_cha, s));

    /* Control thread: tgen MMIO, CLST, snapshots. Never timed, never a holder
     * -> pin, no ramp. The two measurement cpus are ramped at their loops.
     * host_timer_calibrate() is what plat_cpu_ramp needs to know it reached
     * the top P-state. */
    host_timer_calibrate();
    if (plat_cpu_pin(ctl_cpu) != 0)
        fprintf(stderr, "[warn] pin ctl cpu %d failed\n", ctl_cpu);

    tgen_handle_t h;
    if (need_fpga) {
        if (check_pcie_command(bdf) != 0) return 1;
        if (tgen_open(&h, bdf) != 0) { fprintf(stderr, "tgen_open failed\n"); return 1; }
    }

    coh_buf_t *buf = coh_alloc(is_hdm ? COH_ORIGIN_HDM : COH_ORIGIN_HOST,
                               is_hdm ? node : -1, PAGE_SIZE, node,
                               need_fpga ? &h : NULL);
    if (!buf) { fprintf(stderr, "coh_alloc failed\n"); return 1; }
    uint64_t pa_base = (uint64_t)coh_buf_phys(buf);
    char    *va_base = (char *)coh_buf_virt(buf);

    printf("[cha_hash] bdf=%s mode=%s origin=%s target_hdm=%d node=%d nlines=%d "
           "k=%d kdev=%d rounds=%d cpu_s0=%d cpu_s1=%d pa_base=0x%016lx\n",
           bdf, mode, origin, target_hdm, node, nlines, k, kdev, rounds,
           cpu_s0, cpu_s1, (unsigned long)pa_base);

    FILE *csv = NULL;
    if (csv_path) {
        ensure_parent_dir(csv_path);
        csv = fopen(csv_path, "w");
        if (csv) fprintf(csv, "meas,line,pa,socket,cha,tor_ia,req_rd,snp_sent,dir_lkp\n");
    }

    /* host hash per line per socket, for the verdicts */
    int host_cha[MAX_SOCKETS][PAGE_SIZE / LINE_SIZE];
    memset(host_cha, -1, sizeof(host_cha));

    int mismatches = 0, verdicts = 0;
    plat_cha_snap_t a, b;
    tgen_status_t st;

    for (int t = 0; t < nlines; t++) {
        uint64_t pa_x = pa_base + (uint64_t)t * LINE_SIZE;
        volatile uint64_t *va_x =
            (volatile uint64_t *)(va_base + (size_t)t * LINE_SIZE);
        printf("[line %2d] pa=0x%016lx\n", t, (unsigned long)pa_x);

        /* ---- M1: host hash, once per socket ---- */
        if (do_host) {
            int loop_cpus[MAX_SOCKETS] = { cpu_s0, cpu_s1 };
            for (int s = 0; s < g_nsock; s++) {
                if (loop_cpus[s] < 0) continue;
                long long pf = plat_cpu_prefetch_disable(loop_cpus[s]);
                /* Pin AND ramp: the ramp runs before shutter_open(), so it is
                 * outside the counted window, and a full-clock core keeps the
                 * k-iteration window short — every extra microsecond of open
                 * shutter is ambient noise added to a per-CHA figure. */
                if (plat_cpu_pin_and_ramp(loop_cpus[s]) == 0)
                    fprintf(stderr, "[warn] pin cpu %d failed\n", loop_cpus[s]);
                (void)*va_x; _mm_clflush((void *)va_x); _mm_mfence();
                plat_cha_snap(g_cha, &a);
                shutter_open();
                m1_host_loop(va_x, k);
                shutter_close();
                plat_cha_snap(g_cha, &b);
                plat_cpu_pin(ctl_cpu);
                plat_cpu_prefetch_restore(loop_cpus[s], pf);

                plat_cha_delta_t d; plat_cha_delta(&a, &b, &d);
                char tag[16]; snprintf(tag, sizeof(tag), "m1_s%d", s);
                report(tag, &d);
                dump_csv(csv, tag, t, pa_x, &d);
                /* TOR_INSERTS.IA counts at the LOOPING core's local-socket
                 * CHA — the only event that exposes socket s's hash when
                 * the PA is homed on the other socket. (REQ_RD counts at
                 * the home socket only.) */
                host_cha[s][t] = hot_cha(&d, s, SLOT_TOR_IA).cha;
            }
        }

        /* ---- M2: device RdCurr burst ---- */
        if (do_dev) {
            _mm_clflush((void *)va_x); _mm_mfence();
            usleep(500);
            plat_cha_snap(g_cha, &a);
            shutter_open();
            /* one batched task: times=kdev, stride=0 keeps every beat on the
             * same line and the window tight */
            int rc = tgen_run_read(&h, pa_x, (uint32_t)kdev, 0,
                                   TGEN_HINT_RD_NC, target_hdm, &st);
            shutter_close();
            if (rc != 0 || st != TGEN_STATUS_SUCCESS) {
                fprintf(stderr, "[line %d] batched RD_NC failed rc=%d (%s); "
                        "falling back to %d single reads\n",
                        t, rc, tgen_status_str(st), kdev);
                plat_cha_snap(g_cha, &a);
                shutter_open();
                for (int i = 0; i < kdev; i++) {
                    if (tgen_rd_nc(&h, pa_x, target_hdm, &st) != 0 ||
                        st != TGEN_STATUS_SUCCESS) {
                        fprintf(stderr, "[line %d] RD_NC %d failed: %s\n",
                                t, i, tgen_status_str(st));
                        break;
                    }
                }
                shutter_close();
            }
            plat_cha_snap(g_cha, &b);

            plat_cha_delta_t d; plat_cha_delta(&a, &b, &d);
            report("m2_dev", &d);
            dump_csv(csv, "m2_dev", t, pa_x, &d);

            /* verdict: home-socket REQ_RD hot vs that socket's host hash */
            int home = (hot_cha(&d, 0, SLOT_REQ_RD).d >=
                        (g_nsock > 1 ? hot_cha(&d, 1, SLOT_REQ_RD).d : 0)) ? 0 : 1;
            hot_t hd = hot_cha(&d, home, SLOT_REQ_RD);
            if (hd.d < kdev / 2)
                printf("    [warn m2] weak signal: hot d=%ld < kdev/2=%d\n",
                       (long)hd.d, kdev / 2);
            if (host_cha[home][t] >= 0) {
                int match = (hd.cha == host_cha[home][t]);
                verdicts++; mismatches += !match;
                printf("    [verdict m2] home=S%d dev_cha=%02d host_cha=%02d -> %s\n",
                       home, hd.cha, host_cha[home][t],
                       match ? "MATCH" : "MISMATCH");
            }
        }

        /* ---- M3: SF snoop-shot, 2x2 cells (store socket x count socket).
         * Only the COUNT socket is shuttered. Diagonal cells are IPI-free
         * (msr fd cpu == store cpu); off-diagonal cells pay one IPI per
         * freeze write, identical in both arms, and the diff cancels it.
         * What each cell shows:
         *   count==home          : the home CHA's directory sends a device-
         *                          bound snoop EVERY round (sticky remote
         *                          bit) -> test-arm hot locates the
         *                          directory entry; diff ~ 0 is expected.
         *   count==device socket : S1's CHA forwards the snoop to the
         *                          device only when its SF tracks it ->
         *                          the test-ctl diff locates the SF entry.
         * Verdict picks the diff when it is significant (>= rounds/4),
         * else the test arm (>= rounds/2), else reports no snoop source. */
        if (do_sf) {
            for (int cs = 0; cs < g_nsock; cs++) {
                for (int ss = 0; ss < g_nsock; ss++) {
                    /* Pin AND ramp the storing core. The ramp happens before
                     * the first m3_round, i.e. before any shutter window; a
                     * downclocked core would stretch every one of the `rounds`
                     * windows and let more ambient traffic in. */
                    if (plat_cpu_pin_and_ramp(g_msr_cpu[ss]) == 0)
                        fprintf(stderr, "[warn] pin cpu %d failed\n",
                                g_msr_cpu[ss]);

                    plat_cha_delta_t dt, dc, dd;
                    int ok = 0;

                    /* dummy line: same page, far slot — the control arm's
                     * device read targets this so per-round work is
                     * identical */
                    uint64_t pa_dummy = pa_base
                        + (uint64_t)((t + 32) % (PAGE_SIZE / LINE_SIZE))
                          * LINE_SIZE;

                    /* warm the syscall/store path so first-touch kernel-
                     * line misses land outside the counted rounds */
                    m3_round(&h, va_x, pa_x, 1, pa_dummy, cs, 0xdead);

                    /* test arm: device holds THE line at the store */
                    plat_cha_snap(g_cha, &a);
                    for (int r = 0; r < rounds; r++) {
                        if (m3_round(&h, va_x, pa_x, 1, pa_dummy, cs,
                                     (uint64_t)r + 1) != 0) break;
                        ok++;
                    }
                    plat_cha_snap(g_cha, &b);
                    plat_cha_delta(&a, &b, &dt);

                    /* control arm: device holds the DUMMY line instead */
                    m3_round(&h, va_x, pa_x, 0, pa_dummy, cs, 0xdead);
                    plat_cha_snap(g_cha, &a);
                    for (int r = 0; r < rounds; r++)
                        if (m3_round(&h, va_x, pa_x, 0, pa_dummy, cs,
                                     (uint64_t)r + 1) != 0) break;
                    plat_cha_snap(g_cha, &b);
                    plat_cha_delta(&a, &b, &dc);

                    plat_cpu_pin(ctl_cpu);

                    delta_sub(&dd, &dt, &dc);
                    char tag[24];
                    snprintf(tag, sizeof(tag), "m3t_s%dc%d", ss, cs);
                    report(tag, &dt);
                    dump_csv(csv, tag, t, pa_x, &dt);
                    snprintf(tag, sizeof(tag), "m3c_s%dc%d", ss, cs);
                    report(tag, &dc);
                    dump_csv(csv, tag, t, pa_x, &dc);
                    snprintf(tag, sizeof(tag), "m3d_s%dc%d", ss, cs);
                    report(tag, &dd);
                    dump_csv(csv, tag, t, pa_x, &dd);

                    hot_t hd = hot_cha(&dd, cs, SLOT_SNP_SENT);
                    hot_t ht = hot_cha(&dt, cs, SLOT_SNP_SENT);
                    int cha = -1; const char *via = NULL;
                    if (hd.d >= rounds / 4)      { cha = hd.cha; via = "diff"; }
                    else if (ht.d >= rounds / 2) { cha = ht.cha; via = "test"; }
                    printf("    [m3 store=S%d count=S%d] rounds=%d "
                           "snp test cha%02d d=%ld | diff cha%02d d=%ld\n",
                           ss, cs, ok, ht.cha, (long)ht.d, hd.cha, (long)hd.d);
                    if (!via) {
                        printf("    [verdict m3_s%dc%d] no snoop source on "
                               "S%d (test max %ld, diff max %ld)\n",
                               ss, cs, cs, (long)ht.d, (long)hd.d);
                    } else if (host_cha[cs][t] >= 0) {
                        int match = (cha == host_cha[cs][t]);
                        verdicts++; mismatches += !match;
                        printf("    [verdict m3_s%dc%d] via=%s sf_cha=S%d/%02d "
                               "host_cha=S%d/%02d -> %s\n",
                               ss, cs, via, cs, cha, cs, host_cha[cs][t],
                               match ? "MATCH" : "MISMATCH");
                    }
                }
            }
        }

        /* ---- CLST h2d sanity, once per run (counters stay frozen) ---- */
        if (do_sf && t == 0) {
            ensure_parent_dir(clst_log);
            FILE *cfp = fopen(clst_log, "w");
            clst_mon_cfg_t mcfg = {
                .bdf = bdf, .filter_addr = pa_base, .filter_size = PAGE_SIZE,
                .filter_noise = 1, .beat_log = cfp,
            };
            clst_mon_t *mon = clst_mon_start(&mcfg);
            if (mon) {
                usleep(300000);
                uint64_t h2d0 = clst_mon_snoops(mon);
                for (int r = 0; r < CLST_SANITY_ROUNDS; r++)
                    m3_round(&h, va_x, pa_x, 1, pa_x, -1, (uint64_t)r + 1);
                usleep(300000);
                uint64_t h2d = clst_mon_snoops(mon) - h2d0;
                clst_mon_stop(mon);
                printf("    [clst sanity] %d armed stores -> h2d=%lu (expect ~%d)\n",
                       CLST_SANITY_ROUNDS, (unsigned long)h2d,
                       CLST_SANITY_ROUNDS);
            } else {
                fprintf(stderr, "[warn] clst_mon_start failed; skipping sanity\n");
            }
            if (cfp) fclose(cfp);
        }
    }

    if (csv) fclose(csv);
    coh_free(buf);
    if (need_fpga) tgen_close(&h);

    printf("\n========== SUMMARY ==========\n");
    if (do_host) {
        printf("host hash (TOR_INSERTS.IA hot CHA on the looping socket, per line):\n");
        for (int s = 0; s < g_nsock; s++) {
            printf("  S%d:", s);
            for (int t = 0; t < nlines; t++) printf(" %02d", host_cha[s][t]);
            printf("\n");
        }
    }
    if (verdicts)
        printf("device-vs-host hash verdicts: %d match / %d total\n",
               verdicts - mismatches, verdicts);

    /* Leave PMON unfrozen — do not recreate the cha_mon freeze gotcha. Both
     * paths matter: shutter_open() clears it through the local fds, and
     * plat_cha_close() clears it again through plat_cha's own fds before
     * closing them. MSR 0x2ff0 is package-scoped, so either alone suffices;
     * doing both keeps each fd set self-contained. */
    shutter_open();
    plat_cha_close(g_cha);
    for (int s = 0; s < g_nsock; s++)
        if (g_shutter_fd[s] >= 0) close(g_shutter_fd[s]);
    return 0;
}
