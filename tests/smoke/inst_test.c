/*
 * tests/smoke/inst_test.c — the L2 measurement window, known-answer test.
 *
 * Needs ROOT (per-cpu MSR). Needs NO FPGA and NO BAR.
 *
 * The window's whole claim is that NET = WORK − IDLE isolates the measured
 * op's own counter cost from everything ambient. So the test measures a
 * quantity whose answer is known BY CONSTRUCTION:
 *
 *   WORK  = K clflush+load pairs on ONE line from a pinned core: every load
 *           is a forced DRAM demand read, so the line's HOME CHA takes ~1 IA
 *           TOR insert per load plus ~1 per clflush. Expected ≈ 1..4 per op
 *           ON THAT ONE CHA.
 *   IDLE  = a pause-spin of the same iteration count: ~0 inserts there.
 *   NULL  = a second spin window, netted against the idle baseline: ≈ 0.
 *
 * ONE LINE, ONE CHA — not a socket sum. The first version of this test
 * summed all ~34 CHAs of the socket and read 3.3/op on one run and 8.8/op on
 * the next: whatever else the machine is doing lands somewhere in that sum,
 * and no idle subtraction rescues a non-stationary ambient
 * ("summing ~34 CHAs is where the noise lives"); the test
 * now follows the repo's own methodology and reads the single CHA the PA
 * hashes to, found as the argmax of the WORK-IDLE net.
 *
 * Gates (wide on purpose — this is a plumbing test, not a calibration):
 *   home-CHA work net / K   in [0.7, 6.0]   the ops landed on one CHA
 *   home-CHA |null net| / K <= 0.30         the subtraction cancels ambient
 *   work clockticks (socket) > 0            the shutter was actually open
 *
 * Prefetchers are disabled on the op core so the clflush+load pair stays
 * exactly two requests.
 */
#include <immintrin.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "coherence/instruments.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"

#define OP_CPU    4
#define OP_SOCK   0
#define NODE      0
#define K         16384ll        /* ops per window: ~2 ms of DRAM reads */

static int g_fails = 0;
#define FAILF(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); g_fails++; } while (0)

static int64_t sock_sum(const plat_cha_delta_t *d, int sock, int slot)
{
    int64_t t = 0;
    for (int c = 0; c < PLAT_CHA_MAX; c++) t += d->d[sock][c][slot];
    return t;
}

int main(void)
{
    host_timer_calibrate();
    if (!plat_cpu_pin_and_ramp(OP_CPU)) { FAILF("pin cpu %d failed", OP_CPU); printf("FAIL\n"); return 1; }
    long long pf = plat_cpu_prefetch_disable(OP_CPU);

    char *buf = numa_alloc_onnode(4096, NODE);
    if (!buf) { FAILF("numa_alloc_onnode failed"); printf("FAIL\n"); return 1; }
    madvise(buf, 4096, MADV_NOHUGEPAGE);
    memset(buf, 0x5A, 4096);
    mlock(buf, 4096);
    volatile uint64_t *w = (volatile uint64_t *)buf;   /* THE one line */

    static const plat_cha_evt_t EVTS[] = {
        { "tor_ia", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
        { "clk",    CHA_EV_CLOCKTICKS,  0, 0 },
    };
    inst_t *in = inst_open(EVTS, 2, 2);
    if (!in) { FAILF("inst_open failed (root? msr?)"); printf("FAIL\n"); return 1; }

    host_op_result_t r;
    plat_cha_delta_t net;

    /* Window order is load-bearing (the first version of this test learned it
     * on hardware): a spin window measured RIGHT AFTER the work window
     * inherits the machine's post-work drain — writebacks, evictions, the
     * kernel's own tail — and netted -0.83 inserts/op against a pre-work
     * spin. So: IDLE first on a quiet machine, then WORK, then a 100 ms
     * drain, then the NULL spin. The repo's own rule ("interleave your
     * arms") exists for exactly this. */

    /* IDLE: the matched spin, on the quiet machine */
    inst_begin(in);
    for (long long i = 0; i < K; i++) _mm_pause();
    inst_end(in);
    inst_mark_idle(in);
    plat_cha_delta_t idle_raw; inst_last(in, &idle_raw);

    /* WORK: K forced DRAM reads of the one line */
    inst_begin(in);
    for (long long i = 0; i < K; i++) {
        _mm_clflush((const void *)w);
        _mm_mfence();
        host_load_cacheable(w, &r);
    }
    inst_end(in);
    plat_cha_delta_t work_raw; inst_last(in, &work_raw);

    usleep(100000);   /* drain the work window's tail before the null spin */

    /* NULL: another spin, netted against the idle baseline via inst_net */
    inst_begin(in);
    for (long long i = 0; i < K; i++) _mm_pause();
    inst_end(in);
    if (inst_net(in, &net) != 0) FAILF("inst_net with a marked idle returned -1");

    /* The line's HOME CHA = argmax of the WORK-IDLE net on slot 0. */
    int home = 0; int64_t best = 0;
    for (int c = 0; c < PLAT_CHA_MAX; c++) {
        int64_t d = work_raw.d[OP_SOCK][c][0] - idle_raw.d[OP_SOCK][c][0];
        if (d > best) { best = d; home = c; }
    }
    double work_per_op = (double)best / (double)K;
    double null_per_op = (double)net.d[OP_SOCK][home][0] / (double)K;
    int64_t work_clk   = sock_sum(&work_raw, OP_SOCK, 1);

    printf("inst: home_cha=%d  work tor_ia/op=%.3f (gate 0.7..6.0)  "
           "null/op=%+.3f (gate |x|<=0.30)  work clk=%lld\n",
           home, work_per_op, null_per_op, (long long)work_clk);

    if (!(work_per_op >= 0.7 && work_per_op <= 6.0))
        FAILF("home-CHA WORK net expected ~1..4 TOR IA inserts per forced "
              "DRAM read, got %.3f/op — the window did not capture the ops",
              work_per_op);
    if (!(null_per_op <= 0.30 && null_per_op >= -0.30))
        FAILF("home-CHA NULL net expected ~0 (spin - spin), got %+.3f/op — "
              "the WORK-IDLE subtraction is not cancelling ambient",
              null_per_op);
    if (work_clk <= 0)
        FAILF("WORK window counted 0 clockticks — the shutter never opened");

    /* a fresh window with no idle baseline must refuse to net */
    inst_t *in2 = inst_open(EVTS, 2, 1);
    if (in2) {
        plat_cha_delta_t d2;
        if (inst_net(in2, &d2) != -1)
            FAILF("inst_net without a marked idle baseline must return -1");
        inst_close(in2);
    }

    inst_close(in);
    if (pf >= 0) plat_cpu_prefetch_restore(OP_CPU, pf);
    plat_cpu_freq_restore_all();
    munlock(buf, 4096); numa_free(buf, 4096);
    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}
