/**
 * File: src/experiments/dram_bwlat/db_dev.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Implementation of db_dev.h -- the serialized device `RdCurr` probe.
 *
 *   Everything that talks to the FPGA goes through the L1 driver
 *   (include/device/traffic_generator.h). No BAR offset, no MMIO helper and no
 *   BSTAT index arithmetic is written here: an off-by-one in a channel bank
 *   does not fail, it reads a real counter of a different channel and lies.
 */


#include "db_dev.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device/hdm_discover.h"
#include "platform/plat_samples.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

/* One PLD cycle at TGEN_PLD_CLK_HZ, in picoseconds. Samples are kept in ps so
 * the 2.5 ns cycle granularity survives the median exactly; the published
 * fields are ns. */
#define DB_DEV_PS_PER_CYCLE 2500ull

/* The re-read burst the no-allocation oracle uses when a caller passes k = 0. */
#define DB_DEV_ORACLE_K     32

static void say(char *why, size_t nwhy, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void say(char *why, size_t nwhy, const char *fmt, ...)
{
    if (!why || nwhy == 0) return;
    va_list ap;
    __builtin_va_start(ap, fmt);
    vsnprintf(why, nwhy, fmt, ap);
    __builtin_va_end(ap);
}

/* ------------------------------------------------------------- HDM range -- */

/*
 * The HDM node's physical extent, from the kernel's memory-block enumeration.
 *
 * /sys/devices/system/node/node<H>/memory<N> is a symlink per hotplug block,
 * and block N covers [N*block_size, (N+1)*block_size). Taking the min and max
 * over the node's blocks gives a range that is CONSERVATIVE in the right
 * direction: any PA the device HDM could answer for is inside it.
 *
 * This is deliberately not "trust home_node != hdm_node". The node check is
 * about where a buffer was ALLOCATED; this one is about the address the host
 * is a moment away from putting in TGEN_ADDRESS_REG with target_hdm = 0.
 * Misdriving that bit wedges the DCOH MSHR and costs a power cycle, so the
 * check that stands between us and it should read the address itself.
 */
static int hdm_range(uint64_t *lo, uint64_t *hi)
{
    *lo = 0;
    *hi = 0;

    int node = -1;
    if (hdm_discover(&node) != 0 || node < 0) return -1;

    uint64_t bs = 0;
    FILE *f = fopen("/sys/devices/system/memory/block_size_bytes", "r");
    if (!f) return -1;
    if (fscanf(f, "%" SCNx64, &bs) != 1) { fclose(f); return -1; }
    fclose(f);
    if (bs == 0) return -1;

    char dir[128];
    snprintf(dir, sizeof(dir), "/sys/devices/system/node/node%d", node);
    DIR *d = opendir(dir);
    if (!d) return -1;

    uint64_t mn = UINT64_MAX, mx = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "memory", 6) != 0) continue;
        char *end = NULL;
        unsigned long idx = strtoul(e->d_name + 6, &end, 10);
        if (!end || *end || end == e->d_name + 6) continue;  /* memory_failure */
        uint64_t a = (uint64_t)idx * bs;
        if (a < mn) mn = a;
        if (a + bs > mx) mx = a + bs;
    }
    closedir(d);
    if (mn == UINT64_MAX) return -1;

    *lo = mn;
    *hi = mx;
    return 0;
}

/* --------------------------------------------------------------- open/close */

int db_dev_open(db_dev_t *d, const char *bdf, char *why, size_t nwhy)
{
    if (why && nwhy) why[0] = '\0';
    if (!d || !bdf) { say(why, nwhy, "db_dev_open: null handle or bdf"); return -1; }
    memset(d, 0, sizeof(*d));

    if (hdm_range(&d->hdm_lo, &d->hdm_hi) != 0 || d->hdm_hi <= d->hdm_lo) {
        /* Without the range there is no check, and without the check the next
         * mistake costs a power cycle. Refuse rather than run unguarded. */
        say(why, nwhy, "could not resolve the HDM node's physical range "
                       "(hdm_discover + /sys/devices/system/node/nodeN/memory*)");
        return -1;
    }

    if (tgen_open(&d->tg, bdf) != 0) {
        say(why, nwhy, "tgen_open(%s) failed -- is the BAR enabled? "
                       "sudo setpci -s %s COMMAND=0x006", bdf, bdf);
        return -1;
    }
    d->open = 1;

    /* Leave the engine in a known state before anyone measures with it: a
     * sticky mode, rate cap, walker family or pressure limit left by another
     * process would ride into our first task with no error anywhere. */
    tgen_set_mode(&d->tg, 0);
    tgen_set_rate_mops(&d->tg, 0.0);
    tgen_walk_disarm(&d->tg);
    tgen_pressure_disarm(&d->tg);
    if (tgen_reset(&d->tg) != 0 || tgen_check_ready(&d->tg) != 0) {
        say(why, nwhy, "the traffic generator did not come ready after a soft "
                       "reset (try bin/tgen_test --reset-only)");
        db_dev_close(d);
        return -1;
    }
    return 0;
}

void db_dev_close(db_dev_t *d)
{
    if (!d || !d->open) return;
    tgen_set_mode(&d->tg, 0);
    tgen_set_rate_mops(&d->tg, 0.0);
    tgen_walk_disarm(&d->tg);
    tgen_pressure_disarm(&d->tg);
    tgen_reset(&d->tg);
    tgen_close(&d->tg);
    d->open = 0;
}

int db_dev_prepare(db_dev_t *d, char *why, size_t nwhy)
{
    if (why && nwhy) why[0] = '\0';
    if (!d || !d->open) { say(why, nwhy, "db_dev_prepare: device not open"); return -1; }

    if (tgen_reset(&d->tg) != 0 || tgen_check_ready(&d->tg) != 0) {
        say(why, nwhy, "device not ready before the window");
        return -1;
    }
    if (tgen_set_mode(&d->tg, TGEN_MODE_SERIALIZE) != 0) {
        say(why, nwhy, "could not set TGEN_MODE_SERIALIZE");
        return -1;
    }
    /* ARM LAST. tgen_reset() folds into the BSTAT disarm strobe, so arming
     * before the reset leaves an all-zero snapshot that reads as "the port
     * never fired". */
    if (tgen_bstat_arm(&d->tg) != 0) {
        say(why, nwhy, "tgen_bstat_arm failed");
        tgen_set_mode(&d->tg, 0);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------- run --- */

/* One serialized RdCurr at @pa. Returns the FPGA cycle count, or 0 with
 * *bad incremented when the task did not succeed. */
static uint32_t one_read(db_dev_t *d, uint64_t pa, int *bad, int *ovfl)
{
    tgen_config_t c;
    memset(&c, 0, sizeof(c));
    c.address    = pa;
    c.times      = 1;
    c.stride     = 64;
    c.cache_hint = TGEN_HINT_RD_NC;   /* RdCurr: allocates nothing in the DCOH */
    c.is_write   = 0;
    c.target_hdm = 0;                 /* host-attached DRAM only (ds §9)       */
    c.d2h_bypass = 0;                 /* never Device Bias here                */
    c.mops       = 0.0;               /* serialization is its own throttle     */
    /* skip_reset keeps the armed BSTAT window alive across the whole walk;
     * db_dev_prepare() did the one reset this window gets. */
    c.skip_reset = 1;

    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t      cyc = 0;
    int rc = tgen_run_timed(&d->tg, &c, &st, &cyc);
    if (rc != 0 || st != TGEN_STATUS_SUCCESS) { (*bad)++; return 0; }
    /* A 32-bit PLD counter saturates at ~10.7 s; a single-beat read that got
     * anywhere near that is a wedge, not a slow read. */
    if (cyc == 0xffffffffu) { (*ovfl)++; return 0; }
    return cyc;
}

/* Refuse an HDM or misaligned PA BEFORE the first register write. Factored out
 * of db_dev_run() when the write path arrived, because the write path needs the
 * SAME refusal and a second copy of it is the copy that eventually drifts:
 * driving an HDM PA with target_hdm = 0 wedges the DCOH MSHR and only a power
 * cycle recovers it (CLAUDE.md). Returns 0, or -1 with @why filled. */
static int pa_list_ok(const db_dev_t *d, const uint64_t *pa, long n,
                      char *why, size_t nwhy)
{
    for (long i = 0; i < n; i++) {
        if (pa[i] >= d->hdm_lo && pa[i] < d->hdm_hi) {
            snprintf(why, nwhy,
                     "PA 0x%llx is inside the HDM range [0x%llx,0x%llx) and "
                     "this probe only drives host DRAM",
                     (unsigned long long)pa[i], (unsigned long long)d->hdm_lo,
                     (unsigned long long)d->hdm_hi);
            return -1;
        }
        if ((pa[i] & 63ull) != 0) {
            snprintf(why, nwhy, "PA 0x%llx is not 64 B aligned",
                     (unsigned long long)pa[i]);
            return -1;
        }
    }
    return 0;
}

/*
 * One serialized full-line WOWrInvF at @pa, followed by a Write-Barrier.
 *
 * Returns the FPGA cycle count for the PAIR -- that is the completion boundary
 * this probe claims (db_dev.h). A failed barrier is counted separately from a
 * failed write, because "the write went out but never drained" and "the write
 * never went out" are different failures and only the second one is a dead
 * link. Both return 0, which the caller drops from the sample set.
 */
static uint32_t one_write(db_dev_t *d, uint64_t pa, uint64_t pat,
                          int *bad, int *ovfl, uint64_t *barrier_bad)
{
    tgen_config_t w;
    memset(&w, 0, sizeof(w));
    w.address    = pa;
    w.pattern    = pat;              /* replicated x8 to fill the 512-bit beat */
    w.pattern_delta = 0;
    w.times      = 1;
    w.stride     = 64;
    /* Write task, hint 4'b0000, FULL line -> WOWrInvF. Non-allocating: the
     * DCOH keeps nothing, which is what the no-allocation oracle re-checks. */
    w.cache_hint = TGEN_HINT_WR_NC;
    w.is_write   = 1;
    w.target_hdm = 0;                /* host-attached DRAM only (ds §9)        */
    w.d2h_bypass = 0;                /* never Device Bias here                 */
    w.mops       = 0.0;
    w.skip_reset = 1;                /* keep the armed BSTAT window alive      */

    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t      c1 = 0;
    int rc = tgen_run_timed(&d->tg, &w, &st, &c1);
    if (rc != 0 || st != TGEN_STATUS_SUCCESS) { (*bad)++; return 0; }

    /* The barrier stalls the AW pipeline until the write ahead of it actually
     * completes. TGEN_PATTERN / wstrb / wdata are ignored for an ext-op. */
    tgen_config_t b;
    memset(&b, 0, sizeof(b));
    b.address    = pa;
    b.times      = 1;
    b.stride     = 0;
    b.cache_hint = TGEN_HINT_EXT_BARRIER;
    b.is_write   = 1;
    b.target_hdm = 0;
    b.d2h_bypass = 0;
    b.skip_reset = 1;

    tgen_status_t s2 = TGEN_STATUS_INVALID;
    uint32_t      c2 = 0;
    rc = tgen_run_timed(&d->tg, &b, &s2, &c2);
    if (rc != 0 || s2 != TGEN_STATUS_SUCCESS) { (*barrier_bad)++; return 0; }

    const uint64_t tot = (uint64_t)c1 + (uint64_t)c2;
    if (c1 == 0xffffffffu || c2 == 0xffffffffu || tot > 0xfffffffeull) {
        (*ovfl)++;
        return 0;
    }
    return (uint32_t)tot;
}

int db_dev_run_write(db_dev_t *d, const uint64_t *pa, long n, uint64_t pat_base,
                     const char *label, db_dev_res_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!d || !d->open || !pa || n <= 0) return -1;
    if (pa_list_ok(d, pa, n, out->why, sizeof(out->why)) != 0) return -1;

    uint64_t *ps = calloc((size_t)n, sizeof(*ps));
    if (!ps) return -1;

    const uint64_t t0 = host_tsc_begin();
    long got = 0;
    for (long i = 0; i < n; i++) {
        /* A FRESH PATTERN PER SAMPLE. A constant payload cannot tell a write
         * that landed from a line that already happened to hold it, so the
         * cold readback outside the window would prove nothing. */
        uint32_t cyc = one_write(d, pa[i], pat_base + (uint64_t)i,
                                 &out->status_bad, &out->cycles_ovfl,
                                 &out->barrier_bad);
        out->issued++;
        if (cyc == 0) continue;
        ps[got++] = (uint64_t)cyc * DB_DEV_PS_PER_CYCLE;
    }
    out->elapsed_ns = host_tsc_to_ns(host_tsc_end(t0));
    out->n = got;

    if (label) plat_samples_label("%s", label);
    if (got > 0) {
        const double q[5] = { 0.25, 0.50, 0.75, 0.95, 0.99 };
        double v[5] = { 0, 0, 0, 0, 0 };
        plat_dist_q_u64(ps, (size_t)got, q, v, 5);
        out->p25 = v[0] / 1000.0;
        out->p50 = v[1] / 1000.0;
        out->p75 = v[2] / 1000.0;
        out->p95 = v[3] / 1000.0;
        out->p99 = v[4] / 1000.0;
        plat_dist_t dd;
        plat_dist_u64(ps, (size_t)got, &dd);
        out->mean = dd.mean / 1000.0;
    }
    free(ps);

    /* The FPGA's own account. For a write window the AW/W/B triple is the
     * channel witness the read path gets from AR alone; bstat_ar_fire stays
     * the READ channel and is left at whatever the port did (0 for a pure
     * write walk), so a caller must never gate a write window on it. */
    tgen_bstat_t b;
    memset(&b, 0, sizeof(b));
    if (tgen_bstat_snapshot(&d->tg, &b, 10u) == 0) {
        out->bstat_ar_fire   = tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        out->bstat_aw_fire   = tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE);
        out->bstat_w_fire    = tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_W,  TGEN_BSTAT_FIRE);
        out->bstat_b_fire    = tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_B,  TGEN_BSTAT_FIRE);
        out->bstat_aw_stall  = tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_STALL);
        out->bstat_w_stall   = tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_W,  TGEN_BSTAT_STALL);
        out->bstat_ops_done  = b.c[TGEN_BSTAT_BAT_OPS_DONE];
        out->identities_ok   =
            (tgen_bstat_check_identities(&b, out->why, sizeof(out->why)) == 0);
        if (b.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW]) out->identities_ok = 0;
    } else {
        snprintf(out->why, sizeof(out->why), "tgen_bstat_snapshot timed out");
    }

    tgen_set_mode(&d->tg, 0);
    return 0;
}

int db_dev_run(db_dev_t *d, const uint64_t *pa, long n, const char *label,
               db_dev_res_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!d || !d->open || !pa || n <= 0) return -1;

    /* Refuse BEFORE the first register write: an HDM PA driven with
     * target_hdm = 0 is the one mistake on this rig a reset cannot undo. */
    if (pa_list_ok(d, pa, n, out->why, sizeof(out->why)) != 0) return -1;

    uint64_t *ps = calloc((size_t)n, sizeof(*ps));
    if (!ps) return -1;

    const uint64_t t0 = host_tsc_begin();
    long got = 0;
    for (long i = 0; i < n; i++) {
        uint32_t cyc = one_read(d, pa[i], &out->status_bad, &out->cycles_ovfl);
        out->issued++;
        if (cyc == 0) continue;
        ps[got++] = (uint64_t)cyc * DB_DEV_PS_PER_CYCLE;
    }
    out->elapsed_ns = host_tsc_to_ns(host_tsc_end(t0));
    out->n = got;

    if (label) plat_samples_label("%s", label);
    if (got > 0) {
        const double q[5] = { 0.25, 0.50, 0.75, 0.95, 0.99 };
        double v[5] = { 0, 0, 0, 0, 0 };
        plat_dist_q_u64(ps, (size_t)got, q, v, 5);
        out->p25 = v[0] / 1000.0;
        out->p50 = v[1] / 1000.0;
        out->p75 = v[2] / 1000.0;
        out->p95 = v[3] / 1000.0;
        out->p99 = v[4] / 1000.0;
        plat_dist_t dd;
        plat_dist_u64(ps, (size_t)got, &dd);
        out->mean = dd.mean / 1000.0;
    }
    free(ps);

    /* The FPGA's own account of the same window. It is a WITNESS, not the
     * measurement: the per-task cycle counts above are what the latency is. */
    tgen_bstat_t b;
    memset(&b, 0, sizeof(b));
    if (tgen_bstat_snapshot(&d->tg, &b, 10u) == 0) {
        out->bstat_ar_fire  = tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_AR,
                                            TGEN_BSTAT_FIRE);
        out->bstat_ops_done = b.c[TGEN_BSTAT_BAT_OPS_DONE];
        out->identities_ok  =
            (tgen_bstat_check_identities(&b, out->why, sizeof(out->why)) == 0);
        if (b.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW]) out->identities_ok = 0;
    } else {
        snprintf(out->why, sizeof(out->why), "tgen_bstat_snapshot timed out");
    }

    tgen_set_mode(&d->tg, 0);
    return 0;
}

/* ---------------------------------------------------------------- oracle --- */

int db_dev_dcoh_probe(db_dev_t *d, const uint64_t *pa, long n, long k,
                      double cold_p50_ns, double ratio,
                      double *hit_frac, uint64_t *ops)
{
    if (hit_frac) *hit_frac = 0.0;
    if (ops) *ops = 0;
    if (!d || !d->open || !pa || n <= 0) return -1;
    if (!(cold_p50_ns > 0.0) || !(ratio > 0.0)) return -1;
    if (k <= 0) k = DB_DEV_ORACLE_K;
    if (k > n)  k = n;

    /* No prepare() here: this must NOT re-arm BSTAT (the caller has already
     * read the window's snapshot) and must NOT flush anything. The whole point
     * is to read the same lines again in whatever state the window left them.
     * A reset IS needed because db_dev_run() dropped the mode back to 0. */
    if (tgen_reset(&d->tg) != 0 || tgen_check_ready(&d->tg) != 0) return -1;
    if (tgen_set_mode(&d->tg, TGEN_MODE_SERIALIZE) != 0) return -1;

    const double floor_ns = ratio * cold_p50_ns;
    long hits = 0, done = 0;
    int  bad = 0, ovfl = 0;
    /* Sample the END of the walk: those lines were read most recently, so if
     * anything is resident it is these. */
    for (long i = n - k; i < n; i++) {
        uint32_t cyc = one_read(d, pa[i], &bad, &ovfl);
        if (cyc == 0) continue;
        done++;
        const double ns = (double)cyc * (double)DB_DEV_PS_PER_CYCLE / 1000.0;
        if (ns < floor_ns) hits++;
    }
    tgen_set_mode(&d->tg, 0);

    if (ops) *ops = (uint64_t)done;
    if (hit_frac) *hit_frac = done > 0 ? (double)hits / (double)done : 1.0;
    /* done == 0 reports a hit fraction of 1.0 on purpose: an oracle that could
     * not run must fail G_DEVICE, not pass it. */
    return 0;
}

int db_dev_flush_host_cache(db_dev_t *d)
{
    if (!d || !d->open) return -1;
    tgen_status_t st = TGEN_STATUS_INVALID;
    if (tgen_ext_flush_host(&d->tg, &st) != 0) return -1;
    return st == TGEN_STATUS_SUCCESS ? 0 : -1;
}
