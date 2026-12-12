/**
 * File:   tests/unit/bw_coldwin_test.c
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * The windowed cold loop behind bw_run --cold-counter-phase, as logic -- the
 * "阶段顺序与累计逻辑的无硬件检查" of doc/specs/2026-09-11-cold-read-window-ds.zh.md
 * §8. No root, no PMU, no FPGA.
 *
 * 1. PHASE NAMES round-trip, and anything else is refused.
 * 2. THE BOUNDARY TABLE. Every counted phase enables once and disables once
 *    per round, enable first, and its window covers exactly its own
 *    segment(s): read = segment 2 alone, cycle = all four. A table that opened
 *    `read` at boundary 1 would count the settle as read, and nothing
 *    downstream could tell.
 * 3. A zero-length tail is not_sampled.
 * 4. THE FOLD. Clean windows sum; the worst running/enabled is kept; a failed
 *    read, a backwards value or a never-live window is counted as BAD and is
 *    not folded in as a zero.
 * 5. THE M2M ENCODINGS pack to the config the uncore_m2m PMU expects. The
 *    combined umask's high byte goes to config[39:32]; truncating it would
 *    turn DIRECTORY_UPDATE.ANY into an event with no HIT/MISS qualifier.
 * 6. PLACEMENT refuses a conductor on a worker's core, a worker on the wrong
 *    package, and two SMT siblings (sysfs only).
 * 7. A REAL bw_host_stream() windowed cold run on a 1 MiB heap buffer,
 *    driven through recording hooks: the five boundaries of every round in
 *    order, one record per round, an IDLE replay with the same count and the
 *    same boundaries, every READ segment completing the whole buffer, both
 *    tails at least as long as asked, the rate's denominator equal to the READ
 *    segments, the warm-up outside bytes_done -- and the historical loop
 *    unchanged when none of the new fields is set. Self-skips without AVX2 /
 *    CLFLUSHOPT.
 */
#include <cpuid.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freqpin.h"
#include "traffic_generator.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_coldwin.h"
#include "bandwidth/bw_host.h"

static int fails;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fails++;                                                          \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                     \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

/* ---- 1 ------------------------------------------------------------------ */
static void test_phase_names(void)
{
    for (int p = 0; p < BW_CW_NPHASE; p++) {
        const char *n = bw_cw_phase_name(p);
        CHECK(n != NULL, "phase %d has no name", p);
        if (n) CHECK(bw_cw_phase_parse(n) == p, "%s does not round-trip", n);
    }
    CHECK(bw_cw_phase_parse("Read") == -1, "the parse is not case-sensitive");
    CHECK(bw_cw_phase_parse("wall") == -1, "an unknown phase was accepted");
    CHECK(bw_cw_phase_parse("") == -1, "an empty phase was accepted");
    CHECK(bw_cw_phase_parse(NULL) == -1, "NULL was accepted");
    CHECK(bw_cw_phase_name(-1) == NULL && bw_cw_phase_name(BW_CW_NPHASE) == NULL,
          "out-of-range phase has a name");
    /* The phase numbering IS the segment numbering; the boundary table below
     * relies on it. */
    CHECK((int)BW_CW_FLUSH == (int)BW_COLD_SEG_FLUSH &&
          (int)BW_CW_FLUSH_TAIL == (int)BW_COLD_SEG_FLUSH_TAIL &&
          (int)BW_CW_READ == (int)BW_COLD_SEG_READ &&
          (int)BW_CW_READ_TAIL == (int)BW_COLD_SEG_READ_TAIL,
          "phase and segment numbering diverged");
}

/* ---- 2 ------------------------------------------------------------------ */
static void test_boundary_table(void)
{
    /* bit s = the window covers segment s */
    static const unsigned want[BW_CW_NPHASE] = { 0x1, 0x2, 0x4, 0x8, 0xf, 0x0 };
    for (int p = 0; p < BW_CW_NPHASE; p++) {
        int en = -1, dis = -1, nen = 0, ndis = 0;
        for (int k = 0; k < BW_COLD_NBOUND; k++) {
            int a = bw_cw_edge_action(p, k);
            CHECK(a >= -1 && a <= 1, "phase %d boundary %d: action %d", p, k, a);
            if (a > 0) { en = k;  nen++; }
            if (a < 0) { dis = k; ndis++; }
        }
        if (p == BW_CW_NONE) {
            CHECK(nen == 0 && ndis == 0, "`none` touches the counters");
            continue;
        }
        CHECK(nen == 1 && ndis == 1, "phase %s: %d enables / %d disables per "
              "round", bw_cw_phase_name(p), nen, ndis);
        CHECK(en < dis, "phase %s: disable at %d is not after enable at %d",
              bw_cw_phase_name(p), dis, en);
        unsigned cov = 0;
        for (int s = 0; s < BW_COLD_NSEG; s++)
            if (en <= s && s < dis) cov |= 1u << s;
        CHECK(cov == want[p], "phase %s covers segments 0x%x, want 0x%x",
              bw_cw_phase_name(p), cov, want[p]);
    }
    CHECK(bw_cw_edge_action(BW_CW_READ, -1) == 0 &&
          bw_cw_edge_action(BW_CW_READ, BW_COLD_NBOUND) == 0,
          "an out-of-range boundary acts");
    CHECK(bw_cw_edge_action(99, 2) == 0, "an unknown phase acts");
}

/* ---- 3 ------------------------------------------------------------------ */
static void test_empty(void)
{
    CHECK(bw_cw_phase_empty(BW_CW_FLUSH_TAIL, 0, 200) == 1, "flush_tail at settle 0");
    CHECK(bw_cw_phase_empty(BW_CW_FLUSH_TAIL, 200, 0) == 0, "flush_tail at settle 200");
    CHECK(bw_cw_phase_empty(BW_CW_READ_TAIL, 200, 0) == 1, "read_tail at drain 0");
    CHECK(bw_cw_phase_empty(BW_CW_READ_TAIL, 0, 200) == 0, "read_tail at drain 200");
    const int never[] = { BW_CW_FLUSH, BW_CW_READ, BW_CW_CYCLE, BW_CW_NONE };
    for (unsigned i = 0; i < sizeof never / sizeof never[0]; i++)
        CHECK(bw_cw_phase_empty(never[i], 0, 0) == 0, "%s reported empty",
              bw_cw_phase_name(never[i]));
}

/* ---- 4 ------------------------------------------------------------------ */
static void st_set(plat_imc_status_t *s, int b, int e, uint64_t raw,
                   uint64_t en, uint64_t run, int ok)
{
    s->raw[b][e] = raw;
    s->enabled_ns[b][e] = en;
    s->running_ns[b][e] = run;
    s->read_ok[b][e] = (uint8_t)ok;
}

static void test_fold(void)
{
    static plat_imc_status_t s0, s1, s2, s3;
    bw_cw_acc_t a;
    bw_cw_acc_init(&a);
    CHECK(a.min_frac == 1.0 && a.windows == 0 && a.raw == 0, "init");

    st_set(&s0, 3, 1, 1000, 5000, 5000, 1);
    st_set(&s1, 3, 1, 1250, 7000, 7000, 1);          /* +250, 2000 ns clean  */
    CHECK(bw_cw_acc_add(&a, &s0, &s1, 3, 1, 0) == 1, "clean window refused");
    st_set(&s2, 3, 1, 1300, 9000, 8990, 1);          /* +50, ran 1990 / 2000 */
    CHECK(bw_cw_acc_add(&a, &s1, &s2, 3, 1, 0) == 1, "clean window refused");
    CHECK(a.raw == 300 && a.enabled_ns == 4000 && a.running_ns == 3990 &&
          a.windows == 2 && a.bad_windows == 0,
          "sum raw=%llu en=%llu run=%llu win=%llu",
          (unsigned long long)a.raw, (unsigned long long)a.enabled_ns,
          (unsigned long long)a.running_ns, (unsigned long long)a.windows);
    /* ioctl switch: window_ns 0 means "the window IS the enabled delta" */
    CHECK(a.window_ns == 4000, "ioctl window %llu, want the enabled 4000",
          (unsigned long long)a.window_ns);
    CHECK(a.min_frac > 0.99499 && a.min_frac < 0.99501, "min_frac %.6f", a.min_frac);

    st_set(&s3, 3, 1, 9999, 9500, 9500, 0);          /* read failed          */
    CHECK(bw_cw_acc_add(&a, &s2, &s3, 3, 1, 0) == 0 && a.bad_windows == 1 &&
          a.raw == 300 && a.windows == 2, "a failed read was folded");
    st_set(&s3, 3, 1, 1200, 9500, 9500, 1);          /* raw went backwards   */
    CHECK(bw_cw_acc_add(&a, &s2, &s3, 3, 1, 0) == 0 && a.bad_windows == 2,
          "a backwards value was folded");
    st_set(&s3, 3, 1, 1300, 9000, 8990, 1);          /* never live: en +0    */
    CHECK(bw_cw_acc_add(&a, &s2, &s3, 3, 1, 0) == 0 && a.bad_windows == 3,
          "a never-live window was folded as a zero");
    CHECK(bw_cw_acc_add(&a, &s2, &s3, PLAT_IMC_MAX_BOX, 0, 0) == 0 &&
          bw_cw_acc_add(&a, &s2, &s3, 0, PLAT_IMC_SLOTS, 0) == 0,
          "an out-of-range slot was folded");

    /* Freeze switch: the perf events stay enabled for the whole round, so
     * enabled_ns spans the round and the COUNTED window is the conductor's.
     * The fold must keep them apart. */
    bw_cw_acc_t f;
    bw_cw_acc_init(&f);
    st_set(&s0, 2, 0, 500, 1000000, 1000000, 1);
    st_set(&s1, 2, 0, 900, 21000000, 21000000, 1);   /* 20 ms round          */
    CHECK(bw_cw_acc_add(&f, &s0, &s1, 2, 0, 8500000) == 1 &&
          f.window_ns == 8500000 && f.enabled_ns == 20000000 && f.raw == 400,
          "freeze fold: window %llu (want 8500000), enabled %llu (want 20000000)",
          (unsigned long long)f.window_ns, (unsigned long long)f.enabled_ns);

    /* Rotated off the box for the whole window: clean, but frac 0, which the
     * G1 threshold must then see. */
    bw_cw_acc_t z;
    bw_cw_acc_init(&z);
    st_set(&s0, 0, 0, 10, 100, 100, 1);
    st_set(&s1, 0, 0, 10, 600, 100, 1);
    CHECK(bw_cw_acc_add(&z, &s0, &s1, 0, 0, 0) == 1 && z.min_frac == 0.0,
          "a fully multiplexed window: folded=%llu min_frac=%.3f",
          (unsigned long long)z.windows, z.min_frac);

    /* The switch names. */
    CHECK(bw_cw_switch_parse("freeze") == BW_CW_SW_FREEZE &&
          bw_cw_switch_parse("ioctl") == BW_CW_SW_IOCTL &&
          bw_cw_switch_parse("msr") == -1 && bw_cw_switch_parse(NULL) == -1,
          "switch parse");
    CHECK(bw_cw_switch_name(BW_CW_SW_FREEZE) &&
          !strcmp(bw_cw_switch_name(BW_CW_SW_FREEZE), "freeze") &&
          bw_cw_switch_name(BW_CW_NSW) == NULL, "switch names");
    CHECK(BW_CW_SW_FREEZE == 0, "freeze must be the zero (default) switch");
}

/* ---- 5 ------------------------------------------------------------------ */
static void test_encodings(void)
{
    const plat_imc_evt_t up = { "DIRECTORY_UPDATE.ANY", PLAT_M2M_EV_DIR_UPDATE,
                                PLAT_M2M_UM_DIR_UPDATE_ANY };
    const plat_imc_evt_t lk = { "DIRECTORY_LOOKUP.ANY", PLAT_M2M_EV_DIR_LOOKUP,
                                PLAT_M2M_UM_DIR_LOOKUP_ANY };
    const plat_imc_evt_t wr = { "IMC_WRITES.ALL", PLAT_M2M_EV_IMC_WRITES,
                                PLAT_M2M_UM_IMC_WRITES_ALL };
    CHECK(plat_imc_pack_config(&up) == 0x0000000300007f21ULL,
          "DIRECTORY_UPDATE.ANY packs to 0x%llx",
          (unsigned long long)plat_imc_pack_config(&up));
    CHECK(plat_imc_pack_config(&lk) == 0x0000000000000120ULL,
          "DIRECTORY_LOOKUP.ANY packs to 0x%llx",
          (unsigned long long)plat_imc_pack_config(&lk));
    CHECK(plat_imc_pack_config(&wr) == 0x0000001800001025ULL,
          "IMC_WRITES.ALL packs to 0x%llx",
          (unsigned long long)plat_imc_pack_config(&wr));

    /* The table bw_cw_open() programs: one CAS pair, one four-event dir set. */
    CHECK(bw_cw_nevt(BW_CW_PMU_IMC) == 2 && bw_cw_nevt(BW_CW_PMU_M2M) == 4,
          "event counts %d / %d", bw_cw_nevt(BW_CW_PMU_IMC),
          bw_cw_nevt(BW_CW_PMU_M2M));
    static const char *const want[2][4] = {
        { "CAS_COUNT.RD", "CAS_COUNT.WR", NULL, NULL },
        { "DIRECTORY_LOOKUP.ANY", "DIRECTORY_UPDATE.ANY", "IMC_READS.ALL",
          "IMC_WRITES.ALL" },
    };
    for (int p = 0; p < BW_CW_NPMU; p++)
        for (int e = 0; e < 4; e++) {
            const char *n = bw_cw_event_name(p, e);
            if (!want[p][e]) CHECK(n == NULL, "pmu %d slot %d named %s", p, e, n);
            else CHECK(n && !strcmp(n, want[p][e]), "pmu %d slot %d is %s, want %s",
                       p, e, n ? n : "(null)", want[p][e]);
        }
}

/* ---- 6 ------------------------------------------------------------------ */
static void test_placement(void)
{
    int pkg = -1, core = -1, cp = -1;
    char why[256];
    if (bw_cw_cpu_topo(0, &pkg, &core) != 0) {
        printf("  SKIP placement: no sysfs topology\n");
        return;
    }
    int one[1] = { 0 };
    CHECK(bw_cw_check_placement(one, 1, pkg, 0, &cp, why, sizeof why) == -1,
          "a conductor on the worker's own cpu was accepted");
    CHECK(bw_cw_check_placement(one, 1, pkg + 1, 0, &cp, why, sizeof why) == -1,
          "a worker on the wrong package was accepted");

    int sib = -1, other = -1;
    for (int c = 1; c < 1024 && (sib < 0 || other < 0); c++) {
        int p2, c2;
        if (bw_cw_cpu_topo(c, &p2, &c2) != 0) continue;
        if (p2 == pkg && c2 == core) { if (sib < 0) sib = c; }
        else if (other < 0) other = c;
    }
    if (sib > 0) {
        int two[2] = { 0, sib };
        CHECK(bw_cw_check_placement(two, 2, pkg, other > 0 ? other : 0, &cp,
                                    why, sizeof why) == -1,
              "SMT siblings %d and %d were accepted as two workers", 0, sib);
        CHECK(bw_cw_check_placement(one, 1, pkg, sib, &cp, why, sizeof why) == -1,
              "a conductor on the worker's SMT sibling %d was accepted", sib);
    }
    if (other > 0) {
        CHECK(bw_cw_check_placement(one, 1, pkg, other, &cp, why, sizeof why) == 0,
              "a clean placement was refused: %s", why);
    }
}

/* ---- 7 ------------------------------------------------------------------ */
typedef struct {
    int      nh, caph;
    int     *hk, *hidle;
    uint64_t *hr;
    bw_cold_round_t *rec;
    int      nr, capr;
} rlog_t;

static void on_edge(void *v, int k, int idle, uint64_t r)
{
    rlog_t *x = v;
    if (x->nh < x->caph) {
        x->hk[x->nh] = k; x->hidle[x->nh] = idle; x->hr[x->nh] = r;
    }
    x->nh++;
}

static void on_round(void *v, const bw_cold_round_t *r)
{
    rlog_t *x = v;
    if (x->nr < x->capr) x->rec[x->nr] = *r;
    x->nr++;
}

static int cpu_can_stream(void)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!__builtin_cpu_supports("avx2")) return 0;
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) return 0;
    return (b >> 23) & 1u;                              /* CLFLUSHOPT */
}

static void test_stream(void)
{
    if (!cpu_can_stream()) {
        printf("  SKIP stream: no AVX2 / CLFLUSHOPT\n");
        return;
    }
    const size_t bytes = (size_t)1 << 20;
    char *mem = aligned_alloc(4096, bytes);
    if (!mem) { CHECK(0, "out of memory"); return; }
    memset(mem, 0x5a, bytes);
    bw_chunk_t ch = { .virt = mem, .phys = 0, .bytes = bytes };
    bw_buf_t buf;
    memset(&buf, 0, sizeof buf);
    buf.base = mem; buf.bytes = bytes; buf.map_bytes = bytes;
    buf.hp_bytes = 4096; buf.node = -1; buf.nchunks = 1; buf.chunks = &ch;
    buf.max_chunk_bytes = bytes;

    cpu_set_t s;
    CPU_ZERO(&s);
    int cpus[2], nt = 0;
    if (sched_getaffinity(0, sizeof s, &s) == 0)
        for (int c = 0; c < CPU_SETSIZE && nt < 2; c++)
            if (CPU_ISSET(c, &s)) cpus[nt++] = c;
    if (nt == 0) { printf("  SKIP stream: no cpu in the affinity mask\n"); free(mem); return; }

    rlog_t L;
    memset(&L, 0, sizeof L);
    L.caph = 400000; L.capr = 80000;
    L.hk = calloc((size_t)L.caph, sizeof *L.hk);
    L.hidle = calloc((size_t)L.caph, sizeof *L.hidle);
    L.hr = calloc((size_t)L.caph, sizeof *L.hr);
    L.rec = calloc((size_t)L.capr, sizeof *L.rec);
    if (!L.hk || !L.hidle || !L.hr || !L.rec) { CHECK(0, "out of memory"); goto out; }

    const int settle = 40, drain = 60;
    bw_host_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.nthreads = nt; cfg.cpus = cpus; cfg.duration_ms = 30; cfg.cold_pass = 1;
    cfg.cold_settle_us = settle; cfg.cold_read_drain_us = drain;
    cfg.cold_warmup_ms = 10; cfg.cold_idle_replay = 1;
    cfg.cold_edge = on_edge; cfg.cold_round = on_round; cfg.cold_ctx = &L;

    bw_host_res_t r;
    int rc = bw_host_stream(&buf, &cfg, &r);
    CHECK(rc == 0, "windowed stream rc=%d", rc);
    if (rc != 0) goto out;
    const uint64_t R = r.rounds;
    printf("  stream: %d thread(s), %llu WORK + %llu IDLE rounds, %llu warm-up\n",
           nt, (unsigned long long)R, (unsigned long long)r.idle_rounds,
           (unsigned long long)r.cold_warmup_rounds);
    CHECK(r.cold_windowed == 1, "the windowed loop did not run");
    CHECK(R >= 1, "no WORK round");
    CHECK(r.idle_rounds == R, "IDLE replay ran %llu rounds for %llu WORK",
          (unsigned long long)r.idle_rounds, (unsigned long long)R);
    CHECK(r.cold_warmup_rounds >= 1, "no warm-up round");
    CHECK(L.nr == (int)(2 * R), "%d round records for 2 x %llu rounds", L.nr,
          (unsigned long long)R);
    CHECK(L.nh == (int)(10 * R), "%d hook calls for 2 x 5 x %llu", L.nh,
          (unsigned long long)R);
    CHECK(r.cold_blocks_per_round == bytes / 4096, "blocks/round %llu",
          (unsigned long long)r.cold_blocks_per_round);
    CHECK(r.cold_short_rounds == 0, "%llu short READ rounds",
          (unsigned long long)r.cold_short_rounds);
    CHECK(r.bytes_done == R * bytes, "bytes_done %llu != %llu rounds x %zu "
          "(the warm-up leaked in?)", (unsigned long long)r.bytes_done,
          (unsigned long long)R, bytes);
    CHECK(r.meas_wall_seconds > 0.0 && r.meas_wall_seconds < r.wall_seconds,
          "meas_wall %.6f is not inside wall %.6f", r.meas_wall_seconds,
          r.wall_seconds);

    double sum_read = 0.0;
    int bad = 0;
    for (int i = 0; i < L.nr && i < L.capr && !bad; i++) {
        const bw_cold_round_t *q = &L.rec[i];
        const int want_idle = (uint64_t)i >= R;
        const uint64_t want_r = want_idle ? (uint64_t)i - R : (uint64_t)i;
        if (q->idle != want_idle || q->round != want_r) {
            CHECK(0, "record %d is (idle=%d, round=%llu), want (%d, %llu)", i,
                  q->idle, (unsigned long long)q->round, want_idle,
                  (unsigned long long)want_r);
            bad = 1;
        }
        for (int k = 0; k < BW_COLD_NSEG && !bad; k++) {
            if (q->seg_t0[k] > q->seg_t1[k] ||
                (k + 1 < BW_COLD_NSEG && q->seg_t1[k] > q->seg_t0[k + 1])) {
                CHECK(0, "record %d: segment %d out of order", i, k);
                bad = 1;
            }
        }
        if (q->seg_t1[1] - q->seg_t0[1] < settle * 1e-6 * 0.999 ||
            q->seg_t1[3] - q->seg_t0[3] < drain * 1e-6 * 0.999) {
            CHECK(0, "record %d: a tail is shorter than asked (%.1f / %.1f us)",
                  i, (q->seg_t1[1] - q->seg_t0[1]) * 1e6,
                  (q->seg_t1[3] - q->seg_t0[3]) * 1e6);
            bad = 1;
        }
        if (!want_idle) {
            if (q->read_blocks != r.cold_blocks_per_round) {
                CHECK(0, "WORK record %d read %llu blocks", i,
                      (unsigned long long)q->read_blocks);
                bad = 1;
            }
            sum_read += q->seg_t1[2] - q->seg_t0[2];
        } else if (q->read_blocks != 0) {
            CHECK(0, "IDLE record %d claims %llu blocks", i,
                  (unsigned long long)q->read_blocks);
            bad = 1;
        }
    }
    double d = sum_read - r.seconds;
    if (d < 0) d = -d;
    CHECK(d < 1e-9 * (double)(R + 1), "rate denominator %.9f != READ segments "
          "%.9f", r.seconds, sum_read);

    for (int j = 0; j < L.nh && j < L.caph; j++) {
        const uint64_t ri = (uint64_t)j / 5u;
        const int want_idle = ri >= R;
        const uint64_t want_r = want_idle ? ri - R : ri;
        if (L.hk[j] != j % 5 || L.hidle[j] != want_idle || L.hr[j] != want_r) {
            CHECK(0, "hook call %d is (k=%d idle=%d r=%llu), want (%d, %d, %llu)",
                  j, L.hk[j], L.hidle[j], (unsigned long long)L.hr[j], j % 5,
                  want_idle, (unsigned long long)want_r);
            break;
        }
    }
    CHECK(r.idle_seg_s[BW_COLD_SEG_FLUSH] >= r.cold_seg_s[BW_COLD_SEG_FLUSH] * 0.999 &&
          r.idle_seg_s[BW_COLD_SEG_READ]  >= r.cold_seg_s[BW_COLD_SEG_READ] * 0.999,
          "IDLE segments shorter than WORK (flush %.6f vs %.6f, read %.6f vs %.6f)",
          r.idle_seg_s[0], r.cold_seg_s[0], r.idle_seg_s[2], r.cold_seg_s[2]);

    /* A windowed field without cold_pass is refused, not ignored. */
    bw_host_cfg_t nocold = cfg;
    nocold.cold_pass = 0;
    CHECK(bw_host_stream(&buf, &nocold, &r) != 0,
          "windowed fields without cold_pass were accepted");

    /* The historical loop: none of the new fields set. */
    bw_host_cfg_t old;
    memset(&old, 0, sizeof old);
    old.nthreads = nt; old.cpus = cpus; old.duration_ms = 10; old.cold_pass = 1;
    rc = bw_host_stream(&buf, &old, &r);
    CHECK(rc == 0 && r.cold_windowed == 0 && r.idle_rounds == 0 && r.rounds >= 1 &&
          r.bytes_done == r.rounds * bytes,
          "historical loop: rc=%d windowed=%d idle=%llu rounds=%llu bytes=%llu",
          rc, r.cold_windowed, (unsigned long long)r.idle_rounds,
          (unsigned long long)r.rounds, (unsigned long long)r.bytes_done);
out:
    free(L.hk); free(L.hidle); free(L.hr); free(L.rec);
    free(mem);
}

/* ---- 8: paired rounds (ds §4 B2) ---------------------------------------- */
static void test_kind_of(void)
{
    CHECK(bw_cw_kind_of(0, 0, 0) == BW_CW_KIND_WORK &&
          bw_cw_kind_of(0, 7, 0) == BW_CW_KIND_WORK &&
          bw_cw_kind_of(1, 7, 0) == BW_CW_KIND_IDLE,
          "unpaired: every round is WORK / IDLE");
    CHECK(bw_cw_kind_of(0, 0, 1) == BW_CW_KIND_WORK &&
          bw_cw_kind_of(0, 1, 1) == BW_CW_KIND_WORK_ALT &&
          bw_cw_kind_of(1, 2, 1) == BW_CW_KIND_IDLE &&
          bw_cw_kind_of(1, 3, 1) == BW_CW_KIND_IDLE_ALT,
          "paired: odd rounds must fold into the _ALT kinds");
}

/* One process, two boundary values: every odd round -- WORK and IDLE alike --
 * must ask for, and get, the alternative settle; the drain is not alternated
 * here and must stay put. This is the parity bw_coldwin splits by. */
static void test_stream_paired(void)
{
    if (!cpu_can_stream()) {
        printf("  SKIP paired stream: no AVX2 / CLFLUSHOPT\n");
        return;
    }
    const size_t bytes = (size_t)1 << 20;
    char *mem = aligned_alloc(4096, bytes);
    if (!mem) { CHECK(0, "out of memory"); return; }
    memset(mem, 0x5a, bytes);
    bw_chunk_t ch = { .virt = mem, .phys = 0, .bytes = bytes };
    bw_buf_t buf;
    memset(&buf, 0, sizeof buf);
    buf.base = mem; buf.bytes = bytes; buf.map_bytes = bytes;
    buf.hp_bytes = 4096; buf.node = -1; buf.nchunks = 1; buf.chunks = &ch;
    buf.max_chunk_bytes = bytes;
    cpu_set_t s;
    CPU_ZERO(&s);
    int cpus[1], nt = 0;
    if (sched_getaffinity(0, sizeof s, &s) == 0)
        for (int c = 0; c < CPU_SETSIZE && nt < 1; c++)
            if (CPU_ISSET(c, &s)) cpus[nt++] = c;
    if (nt == 0) { free(mem); return; }

    rlog_t L;
    memset(&L, 0, sizeof L);
    L.caph = 400000; L.capr = 80000;
    L.hk = calloc((size_t)L.caph, sizeof *L.hk);
    L.hidle = calloc((size_t)L.caph, sizeof *L.hidle);
    L.hr = calloc((size_t)L.caph, sizeof *L.hr);
    L.rec = calloc((size_t)L.capr, sizeof *L.rec);
    if (!L.hk || !L.hidle || !L.hr || !L.rec) { CHECK(0, "out of memory"); goto out; }

    const int base_s = 40, alt_s = 120, drain = 30;
    bw_host_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.nthreads = nt; cfg.cpus = cpus; cfg.duration_ms = 20; cfg.cold_pass = 1;
    cfg.cold_settle_us = base_s; cfg.cold_read_drain_us = drain;
    cfg.cold_alt_on = 1; cfg.cold_alt_settle_us = alt_s; cfg.cold_alt_drain_us = drain;
    cfg.cold_idle_replay = 1;
    cfg.cold_edge = on_edge; cfg.cold_round = on_round; cfg.cold_ctx = &L;
    bw_host_res_t r;
    int rc = bw_host_stream(&buf, &cfg, &r);
    CHECK(rc == 0 && r.cold_windowed == 1 && r.rounds >= 2,
          "paired stream: rc=%d windowed=%d rounds=%llu", rc, r.cold_windowed,
          (unsigned long long)r.rounds);
    int bad = 0;
    for (int i = 0; i < L.nr && i < L.capr && !bad; i++) {
        const bw_cold_round_t *q = &L.rec[i];
        const int want_s = (q->round & 1u) ? alt_s : base_s;
        const double tail = q->seg_t1[BW_COLD_SEG_FLUSH_TAIL] - q->seg_t0[BW_COLD_SEG_FLUSH_TAIL];
        if (q->settle_us != want_s || q->drain_us != drain || tail < want_s * 1e-6 * 0.999) {
            CHECK(0, "record %d (idle=%d round=%llu): settle %d / drain %d / tail "
                  "%.1f us, want settle %d drain %d", i, q->idle,
                  (unsigned long long)q->round, q->settle_us, q->drain_us,
                  tail * 1e6, want_s, drain);
            bad = 1;
        }
    }
    CHECK(L.nr == (int)(2 * r.rounds), "paired: %d records for %llu rounds",
          L.nr, (unsigned long long)r.rounds);
out:
    free(L.hk); free(L.hidle); free(L.hr); free(L.rec);
    free(mem);
}

int main(void)
{
    /* bw_pin_and_ramp() tries a cpufreq pin; as root it succeeds, and this
     * restores it. Without root it fails with a warning and pins nothing. */
    atexit(freqpin_restore_all);
    printf("bw_coldwin_test\n");
    test_phase_names();
    test_boundary_table();
    test_empty();
    test_fold();
    test_encodings();
    test_placement();
    test_kind_of();
    test_stream();
    test_stream_paired();
    if (fails) { printf("bw_coldwin_test: %d FAIL\n", fails); return 1; }
    printf("bw_coldwin_test: PASS\n");
    return 0;
}
